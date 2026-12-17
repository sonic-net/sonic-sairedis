#include "SwitchVpp.h"
#include "SwitchVppUtils.h"
#include "EventPayloadVppEvent.h"

#include "meta/sai_serialize.h"
#include "meta/NotificationPortStateChange.h"

#include "swss/logger.h"
#include "swss/exec.h"
#include "swss/converter.h"

#include <arpa/inet.h>
#include <sys/ioctl.h>

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <linux/if_tun.h>

#include "vppxlate/SaiVppXlate.h"

#include <iostream>
#include <sstream>
#include <cstring>
#include <regex>
#include <fstream>
#include <algorithm>
#include <set>
#include <thread>

using namespace saivs;

int SwitchVpp::currentMaxInstance = 0;

// TODO to cpp
IpVrfInfo::IpVrfInfo(
    _In_ sai_object_id_t obj_id,
    _In_ uint32_t vrf_id,
    _In_ std::string &vrf_name,
    _In_ bool is_ipv6):
    m_obj_id(obj_id),
    m_vrf_id(vrf_id),
    m_vrf_name(vrf_name),
    m_is_ipv6(is_ipv6)
{
    SWSS_LOG_ENTER();
}

IpVrfInfo::~IpVrfInfo()
{
    SWSS_LOG_ENTER();
}

bool vpp_get_intf_all_ip_prefixes (
    const std::string& linux_ifname,
    std::vector<swss::IpPrefix>& ip_prefixes)
{
    SWSS_LOG_ENTER();

    std::stringstream cmd;
    std::string res;

    cmd << IP_CMD << " addr show dev " << linux_ifname << " scope global | awk '/inet/ {print $2}'";

    int ret = swss::exec(cmd.str(), res);
    if (ret)
    {
        SWSS_LOG_ERROR("Command '%s' failed with rc %d", cmd.str().c_str(), ret);
        return false;
    }
    std::vector<std::string> ipAddresses;
    std::istringstream iss(res);
    std::string line;
    while (std::getline(iss, line)) {
        swss::IpPrefix prefix(line);
        ip_prefixes.push_back(prefix);
    }
    return true;
}

bool vpp_get_intf_ip_address (
    const char *linux_ifname,
    sai_ip_prefix_t& ip_prefix,
    bool is_v6,
    std::string& res)
{
    SWSS_LOG_ENTER();

    std::stringstream cmd;

    swss::IpPrefix prefix = getIpPrefixFromSaiPrefix(ip_prefix);

    if (is_v6)
    {
        cmd << IP_CMD << " -6 " << " addr show dev " << linux_ifname << " to " << prefix.to_string() << " scope global | awk '/inet6 / {print $2}'";
    } else {
        cmd << IP_CMD << " addr show dev " << linux_ifname << " to " << prefix.to_string() << " scope global | awk '/inet / {print $2}'";
    }
    int ret = swss::exec(cmd.str(), res);
    if (ret)
    {
        SWSS_LOG_ERROR("Command '%s' failed with rc %d", cmd.str().c_str(), ret);
        return false;
    }

    if (res.length() != 0)
    {
        SWSS_LOG_NOTICE("%s address of %s is %s", (is_v6 ? "IPv6" : "IPv4"), linux_ifname, res.c_str());
        return true;
    } else {
        return false;
    }
}

bool vpp_get_intf_name_for_prefix (
    sai_ip_prefix_t& ip_prefix,
    bool is_v6,
    std::string& ifname)
{
    SWSS_LOG_ENTER();

    std::stringstream cmd;

    swss::IpPrefix prefix = getIpPrefixFromSaiPrefix(ip_prefix);

    if (is_v6)
    {
        cmd << IP_CMD << " -6 " << " addr show " << " to " << prefix.to_string();
        cmd << " scope global | grep -vw " << DUALTOR_TUNNEL_IF;
        cmd << " | awk -F':' '/[0-9]+: [a-zA-Z]+/ { printf \"%s\", $2 }' | cut -d' ' -f2 -z | sed 's/@[a-zA-Z].*//g'";
    } else {
        cmd << IP_CMD << " addr show " << " to " << prefix.to_string();
        cmd << " scope global | grep -vw " << DUALTOR_TUNNEL_IF;
        cmd << " | awk -F':' '/[0-9]+: [a-zA-Z]+/ { printf \"%s\", $2 }' | cut -d' ' -f2 -z | sed 's/@[a-zA-Z].*//g'";
    }
    int ret = swss::exec(cmd.str(), ifname);
    if (ret)
    {
        SWSS_LOG_ERROR("Command '%s' failed with rc %d", cmd.str().c_str(), ret);
        return false;
    }

    if (ifname.length() != 0)
    {
        SWSS_LOG_NOTICE("%s interface name with prefix %s is %s", (is_v6 ? "IPv6" : "IPv4"), prefix.to_string().c_str(), ifname.c_str());
        return true;
    } else {
        return false;
    }
}

// wrapper for vpp_get_intf_name_for_prefix
std::string get_intf_name_for_prefix (
    _In_ sai_route_entry_t& route_entry)
{
    SWSS_LOG_ENTER();

    bool is_v6 = false;
    is_v6 = (route_entry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV6) ? true : false;

    std::string full_if_name = "";
    bool found = vpp_get_intf_name_for_prefix(route_entry.destination, is_v6, full_if_name);
    if (found == false)
    {
        auto prefix_str = sai_serialize_ip_prefix(route_entry.destination);
        SWSS_LOG_INFO("host interface for prefix not found: %s", prefix_str.c_str());
    }
    return full_if_name;

}

// Function to convert an IPv4 address from unsigned integer to string representation
std::string SwitchVpp::convertIPToString (
        _In_ const sai_ip_addr_t &ipAddress)
{
    SWSS_LOG_ENTER();

    char ipStr[INET6_ADDRSTRLEN];

    if (inet_ntop(AF_INET, &(ipAddress.ip4), ipStr, INET_ADDRSTRLEN) != nullptr) {
        // IPv4 address
        return std::string(ipStr);
    } else if (inet_ntop(AF_INET6, &(ipAddress.ip6), ipStr, INET6_ADDRSTRLEN) != nullptr) {
        // IPv6 address
        return std::string(ipStr);
    }

    // Unsupported address family or conversion failure
    return "";
}

// Function to convert an IPv6 address from unsigned integer to string representation
std::string SwitchVpp::convertIPv6ToString (
        _In_ const sai_ip_addr_t &ipAddress,
        _In_ int ipFamily)
{
    SWSS_LOG_ENTER();

    if (ipFamily == AF_INET) {
        // IPv4 address
        char ipStr[INET_ADDRSTRLEN];
        struct sockaddr_in sa;
        sa.sin_family = AF_INET;
        memcpy(&sa.sin_addr, &(ipAddress.ip4), 4);

        if (inet_ntop(AF_INET, &(sa.sin_addr), ipStr, INET_ADDRSTRLEN) != nullptr)
        {
            return std::string(ipStr);
        }

    } else {
        // IPv6 address
        char ipStr[INET6_ADDRSTRLEN];
        struct sockaddr_in6 sa6;
        sa6.sin6_family = AF_INET6;
        memcpy(&sa6.sin6_addr, &(ipAddress.ip6), 16);

        if (inet_ntop(AF_INET6, &(sa6.sin6_addr), ipStr, INET6_ADDRSTRLEN) != nullptr)
        {
            return std::string(ipStr);
        }
    }

    // Conversion failure
    SWSS_LOG_ERROR("Failed to convert IPv6 address to string");
    return "";
}

std::string SwitchVpp::extractDestinationIP (
    const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_route_entry_t routeEntry;
    sai_deserialize_route_entry(serializedObjectId, routeEntry);

    std::string destIPAddress = "";
    if (routeEntry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
       destIPAddress = convertIPToString(routeEntry.destination.addr);
    } else if (routeEntry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV6)
    {
       destIPAddress = convertIPv6ToString(routeEntry.destination.addr, routeEntry.destination.addr_family);
    } else {
        SWSS_LOG_ERROR("Could not determine IP address family!  destIPStream:%s", destIPAddress.c_str());
    }
    return destIPAddress;
}

void create_route_prefix (
    sai_route_entry_t *route_entry,
    vpp_ip_route_t *ip_route)
{
    SWSS_LOG_ENTER();

    const sai_ip_prefix_t *ip_address = &route_entry->destination;

    switch (ip_address->addr_family) {
    case SAI_IP_ADDR_FAMILY_IPV4:
    {
        struct sockaddr_in *sin =  &ip_route->prefix_addr.addr.ip4;

        ip_route->prefix_addr.sa_family = AF_INET;
        sin->sin_addr.s_addr = ip_address->addr.ip4;
        ip_route->prefix_len = getPrefixLenFromAddrMask(reinterpret_cast<const uint8_t*>(&ip_address->mask.ip4), 4);

        break;
    }
    case SAI_IP_ADDR_FAMILY_IPV6:
    {
        struct sockaddr_in6 *sin6 =  &ip_route->prefix_addr.addr.ip6;

        ip_route->prefix_addr.sa_family = AF_INET6;
        memcpy(sin6->sin6_addr.s6_addr, ip_address->addr.ip6, sizeof(sin6->sin6_addr.s6_addr));
        ip_route->prefix_len = getPrefixLenFromAddrMask(ip_address->mask.ip6, 16);

        break;
    }
    }
}

int SwitchVpp::getNextLoopbackInstance ()
{
    SWSS_LOG_ENTER();

    int nextInstance = 0;

    if (!availableInstances.empty()) {
        nextInstance = *availableInstances.begin();
        availableInstances.erase(availableInstances.begin());
    } else {
        nextInstance = currentMaxInstance;
        ++currentMaxInstance;
    }

    SWSS_LOG_DEBUG("Next Loopback Instance:%u", nextInstance);

    return nextInstance;
}

void SwitchVpp::markLoopbackInstanceDeleted (int instance)
{
    SWSS_LOG_ENTER();

    availableInstances.insert(instance);
}

bool SwitchVpp::vpp_intf_get_prefix_entry (const std::string &intf_name, std::string &ip_prefix)
{
    SWSS_LOG_ENTER();

    auto it = m_intf_prefix_map.find(intf_name);

    if (it == m_intf_prefix_map.end())
    {
        SWSS_LOG_NOTICE("failed to ip prefix entry for hostif device: %s", intf_name.c_str());

        return false;
    }
    SWSS_LOG_NOTICE("Found ip prefix %s for hostif device: %s", it->second.c_str(), intf_name.c_str());

    ip_prefix = it->second;

    return true;
}

void SwitchVpp::vpp_intf_remove_prefix_entry (const std::string& intf_name)
{
    SWSS_LOG_ENTER();

    auto it = m_intf_prefix_map.find(intf_name);

    if (it == m_intf_prefix_map.end())
    {
        SWSS_LOG_ERROR("failed to ip prefix entry for hostif device: %s", intf_name.c_str());

        return;
    }
    SWSS_LOG_NOTICE("Removing ip prefix %s for hostif device: %s", it->second.c_str(), intf_name.c_str());

    m_intf_prefix_map.erase(it);
}

bool SwitchVpp::getPortHwifNameFromLane(
      _In_ sai_object_id_t port_id,
      _Out_ std::string& if_name)
{
    SWSS_LOG_ENTER();

    return getPortHwifNameFromLane(port_id, 0, nullptr, if_name);
}

bool SwitchVpp::getPortHwifNameFromLane(
      _In_ sai_object_id_t port_id,
      _In_ uint32_t attr_count,
      _In_ const sai_attribute_t *attr_list,
      _Out_ std::string& if_name)
{
    SWSS_LOG_ENTER();

    if (!m_portConfigMap)
    {
        SWSS_LOG_ERROR("port config map unavailable for port %s",
                sai_serialize_object_id(port_id).c_str());
        return false;
    }

    uint32_t lanes[8] = {};
    uint32_t lane_count = 0;
    const sai_attribute_t *lane_attr = nullptr;
    if (attr_list != nullptr)
    {
        lane_attr = sai_metadata_get_attr_by_id(
                SAI_PORT_ATTR_HW_LANE_LIST, attr_count, attr_list);
    }

    if (lane_attr != nullptr)
    {
        lane_count = lane_attr->value.u32list.count;
        if (lane_count > sizeof(lanes) / sizeof(lanes[0]))
        {
            SWSS_LOG_ERROR("too many lanes for port %s",
                    sai_serialize_object_id(port_id).c_str());
            return false;
        }
        if (lane_count != 0 && lane_attr->value.u32list.list == nullptr)
        {
            SWSS_LOG_ERROR("port %s has a null lane list",
                sai_serialize_object_id(port_id).c_str());
            return false;
        }
        if (lane_count != 0)
        {
            std::copy(lane_attr->value.u32list.list,
                lane_attr->value.u32list.list + lane_count, lanes);
        }
    }
    else
    {
        sai_attribute_t attr = {};
        attr.id = SAI_PORT_ATTR_HW_LANE_LIST;
        attr.value.u32list.count = sizeof(lanes) / sizeof(lanes[0]);
        attr.value.u32list.list = lanes;

        if (get(SAI_OBJECT_TYPE_PORT, port_id, 1, &attr) != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("lane list unavailable for port %s",
                    sai_serialize_object_id(port_id).c_str());
            return false;
        }
        lane_count = attr.value.u32list.count;
    }

    if (lane_count == 0 || lane_count > sizeof(lanes) / sizeof(lanes[0]))
    {
        SWSS_LOG_ERROR("lane list unavailable for port %s",
                sai_serialize_object_id(port_id).c_str());
        return false;
    }

    std::set<uint32_t> lane_set(lanes, lanes + lane_count);
    if (lane_set.size() != lane_count)
    {
        SWSS_LOG_ERROR("duplicate lanes in port %s lane list",
                sai_serialize_object_id(port_id).c_str());
        return false;
    }
    const std::string port_name =
            m_portConfigMap->getPortName(lane_set);
    if (port_name.empty())
    {
        SWSS_LOG_ERROR("lane set does not map to a port for %s",
                sai_serialize_object_id(port_id).c_str());
        return false;
    }

    const std::string mapped_hwifname = m_ifaceRegistry.resolveHwIfByOsIf(port_name);
    if (mapped_hwifname.empty())
    {
        SWSS_LOG_ERROR("port %s has no VPP mapping", port_name.c_str());
        return false;
    }

    if (vpp_get_swif_idx_by_name(mapped_hwifname.c_str()) == static_cast<uint32_t>(-1))
    {
        SWSS_LOG_ERROR("VPP interface %s is not present for port %s",
                mapped_hwifname.c_str(), port_name.c_str());
        return false;
    }

    if_name = mapped_hwifname;
    SWSS_LOG_INFO("resolved port %s lane set to %s/%s",
            sai_serialize_object_id(port_id).c_str(), port_name.c_str(),
            if_name.c_str());

    /*
     * The one place that holds all three parts of a physical port's identity at
     * once -- the oid, the SONiC name from the lane set, and the hwif name from
     * sonic_vpp_ifmap.ini -- and that has just confirmed the VPP interface
     * really exists. Registering here rather than in createPort() is deliberate:
     * create_ports() creates ports with no attributes at all and only later sets
     * SAI_PORT_ATTR_HW_LANE_LIST, so a port has no derivable name inside
     * createPort() and attempting it there would fail for every front panel
     * port.
     */
    if (!m_ifaceRegistry.findByOid(port_id))
    {
        m_ifaceRegistry.addPhysicalPort(mapped_hwifname, port_name, port_id);
    }

    return true;
}

bool SwitchVpp::vppGetHwIfNameForPort (
      _In_ sai_object_id_t object_id,
      _In_ uint32_t vlan_id,
    _Out_ std::string& ifname,
    _In_ uint32_t attr_count,
    _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    /*
     * Registry first. A port records its oid the moment it acquires an
     * identity, so once it is known this answers straight from the oid without
     * going through a name at all.
     */
    std::string hwifname = m_ifaceRegistry.resolveHwIfName(object_id, vlan_id);

    if (!hwifname.empty())
    {
        ifname = hwifname;

        return true;
    }

    /*
     * Not registered yet, which on this path is the normal case rather than an
     * error: it is the lane list that gives a port its name, and registering
     * it is a side effect of resolving it.
     */
    if (objectTypeQuery(object_id) != SAI_OBJECT_TYPE_PORT ||
            !getPortHwifNameFromLane(object_id, attr_count, attr_list, hwifname))
    {
        SWSS_LOG_ERROR("no interface record for port id %s",
                sai_serialize_object_id(object_id).c_str());

        return false;
    }

    SWSS_LOG_DEBUG("using lane-based VPP interface %s for port %s",
            hwifname.c_str(), sai_serialize_object_id(object_id).c_str());

    if (vlan_id) {
        ifname = hwifname + "." + std::to_string(vlan_id);
    } else {
        ifname = hwifname;
    }

    return true;
}

void SwitchVpp::resyncPortOperStatus()
{
    SWSS_LOG_ENTER();

    for (auto& kvp: m_hostif_info_map)
    {
        const std::string& tapname = kvp.first;
        auto& info = kvp.second;

        if (!info)
        {
            continue;
        }

        const char* dev = tapname.c_str();
        const std::string hwif = m_ifaceRegistry.resolveHwIfByOsIf(tapname);

        if (hwif.empty())
        {
            continue;
        }

        const char* hwif_name = hwif.c_str();

        bool link_up = false;

        if (interface_get_state(hwif_name, &link_up) != 0)
        {
            continue;
        }

        auto state = link_up ? SAI_PORT_OPER_STATUS_UP : SAI_PORT_OPER_STATUS_DOWN;

        // Compare with what SONiC was last told, which link events update too:
        // a stale event may have been applied since an earlier resync
        sai_attribute_t attr;
        attr.id = SAI_PORT_ATTR_OPER_STATUS;

        if (get(SAI_OBJECT_TYPE_PORT, info->m_portId, 1, &attr) == SAI_STATUS_SUCCESS &&
            static_cast<sai_port_oper_status_t>(attr.value.s32) == state)
        {
            continue;
        }

        send_port_oper_status_notification(info->m_portId, state, false);

        SWSS_LOG_NOTICE("resync oper-status %s(%s) %s",
                        hwif_name, dev,
                        link_up ? "UP" : "DOWN");
    }
}

void SwitchVpp::vppProcessEvents ()
{
    SWSS_LOG_ENTER();

    // The thread wakes as soon as VPP pushes an event (MAC learn/age/move,
    // link state, BFD); this only bounds the wait between liveness/reconnect
    // pings when nothing arrives.
    const int event_sync_interval_ms = 2000;
    vpp_event_info_t *evp;
    int ret = 0;

    // One-shot level oper-status resync at startup: recover the current link
    // state of any interface whose state was set before we subscribed to
    // interface events (edge-only delivery would otherwise miss it).
    m_operResyncDue.store(true, std::memory_order_relaxed);

    while(m_run_vpp_events_thread) {
        int ready = 0;

        if (ret < 0)
        {
            // The event socket failed in the last pass, and its reconnect may
            // have failed too: try again an interval later, not right away
            std::this_thread::sleep_for(std::chrono::milliseconds(event_sync_interval_ms));
        }
        else
        {
            ready = vpp_wait_for_events(event_sync_interval_ms);
        }

        // Read what VPP has sent. Only a quiet interval is checked with a ping,
        // which also reconnects the event socket if it is down.
        ret = ready > 0 ? vpp_drain_events() : vpp_sync_for_events();
        // Runs once per event batch now, so keep it at DEBUG; failures log below
        SWSS_LOG_DEBUG("Checking for any VS events status %d", ret);
        if (ret < 0)
        {
            // The failure triggers an event-socket reconnect inside
            // vpp_drain_events or vpp_sync_for_events. VPP only re-delivers
            // *future* edges after re-subscribe, so a successful reconnect also
            // queues a VPP_INTF_LINK_RESYNC event, behind the link events read
            // before the failure: syncOnPlatformEvent applies those first, then
            // re-reads the link state of every port (resyncPortOperStatus).
            SWSS_LOG_WARN("vpp event socket failed (%d); reconnect attempted", ret);
        }
        while ((evp = vpp_ev_dequeue())) {
            if (evp->type == VPP_INTF_LINK_STATUS && evp->data.intf_status.link_up) {
                /* Refresh cached link speed from VPP on link-up.
                 * The initial sw_interface_dump may have cached speed=0
                 * if the link was down at startup. */
                vpp_refresh_interface_speed(evp->data.intf_status.hwif_name);
            }
            /* Applying a link or BFD state change updates Meta and the switch
             * state, which this thread must not touch without m_apimutex: the
             * vslib event queue thread applies it under that lock
             * (syncOnPlatformEvent). */
            auto payload = std::make_shared<EventPayloadVppEvent>(m_switch_id, *evp);
            vpp_ev_free(evp);
            m_switchConfig->m_eventQueue->enqueue(std::make_shared<Event>(EVENT_TYPE_PLATFORM_EVENT, payload));
        }
        // No periodic resync here. resyncPortOperStatus() issues per-interface
        // SW_INTERFACE_DUMPs; doing that every cycle exhausted VPP's client clib
        // heap (os_panic in clib_mem_heap_realloc_aligned). Resync is instead
        // requested only at startup (serviceDeferredOperStatusResync()) and after
        // a reconnect (VPP_INTF_LINK_RESYNC), and runs under m_apimutex.
    }
}

void SwitchVpp::syncOnPlatformEvent(
        _In_ std::shared_ptr<EventPayloadPlatformEvent> payload)
{
    SWSS_LOG_ENTER();

    auto vppPayload = std::dynamic_pointer_cast<EventPayloadVppEvent>(payload);

    if (!vppPayload)
    {
        SWSS_LOG_ERROR("platform event is not a VPP event, ignored");
        return;
    }

    const vpp_event_info_t &ev = vppPayload->getEvent();

    if (ev.type == VPP_INTF_LINK_STATUS)
    {
        asyncIntfStateUpdate(ev.data.intf_status.hwif_name, ev.data.intf_status.link_up);
        SWSS_LOG_NOTICE("Received port link event for %s state %s",
                        ev.data.intf_status.hwif_name,
                        ev.data.intf_status.link_up ? "UP" : "DOWN");
    }
    else if (ev.type == VPP_BFD_STATE_CHANGE)
    {
        SWSS_LOG_NOTICE("Received bfd state change event, multihop:%d, "
                        "sw_idx:%d, state %d",
                        ev.data.bfd_notif.multihop,
                        ev.data.bfd_notif.sw_if_index,
                        ev.data.bfd_notif.state);
        vpp_bfd_state_notif_t bfd_notif = ev.data.bfd_notif;
        asyncBfdStateUpdate(&bfd_notif);
    }
    else if (ev.type == VPP_INTF_LINK_RESYNC)
    {
        // Link events were lost while the event socket was down. The ones read
        // before that were queued ahead of this request, so they are applied by
        // now and the resync gets the last word.
        SWSS_LOG_NOTICE("Received link state resync request after an event socket reconnect");
        resyncPortOperStatus();
    }
    else if (ev.type == VPP_BFD_RESYNC)
    {
        // Same for BFD events
        SWSS_LOG_NOTICE("Received BFD state resync request after an event socket reconnect");
        resyncBfdSessionState();
    }
}

void SwitchVpp::serviceDeferredOperStatusResync()
{
    SWSS_LOG_ENTER();

    // Runs under m_apimutex: on the command thread (from the create/set/remove
    // entry points), or on the vslib event queue thread, which applies link and
    // BFD state events (their notifications call set()).
    // It services the one-shot resync the event thread requests when it starts;
    // after a reconnect the request travels as a VPP_INTF_LINK_RESYNC event
    // instead, so that it follows the link events queued before it.
    // resyncPortOperStatus() issues VPP binary-API SW_INTERFACE_DUMPs, so it only
    // runs on these requests - never on a periodic timer - avoiding the VPP
    // client clib-heap exhaustion that a continuous poll caused.
    if (m_operResyncDue.exchange(false, std::memory_order_relaxed))
    {
        resyncPortOperStatus();
    }
}

sai_bfd_session_state_t SwitchVpp::saiBfdSessionState(
        _In_ vpp_api_bfd_state_e state)
{
    SWSS_LOG_ENTER();

    switch(state) {
    case VPP_API_BFD_STATE_ADMIN_DOWN:
        return SAI_BFD_SESSION_STATE_ADMIN_DOWN;
    case VPP_API_BFD_STATE_DOWN:
        return SAI_BFD_SESSION_STATE_DOWN;
    case VPP_API_BFD_STATE_INIT:
        return SAI_BFD_SESSION_STATE_INIT;
    case VPP_API_BFD_STATE_UP:
        return SAI_BFD_SESSION_STATE_UP;
    default:
        return SAI_BFD_SESSION_STATE_DOWN;
    }
}

sai_status_t SwitchVpp::asyncBfdStateUpdate(vpp_bfd_state_notif_t *bfd_notif)
{
    SWSS_LOG_ENTER();

    sai_bfd_session_state_t sai_state;
    vpp_bfd_info_t bfd_info;
    memset(&bfd_info, 0, sizeof(bfd_info));

    // Convert vpp state to sai state
    sai_state = saiBfdSessionState(bfd_notif->state);

    bfd_info.multihop = bfd_notif->multihop;
    vpp_ip_addr_t_to_sai_ip_address_t(bfd_notif->local_addr, bfd_info.local_addr);
    vpp_ip_addr_t_to_sai_ip_address_t(bfd_notif->peer_addr, bfd_info.peer_addr);

    BFD_MUTEX;

    // Find the BFD session
    auto it = m_bfd_info_map.find(bfd_info);

    // Check if the key was found
    if (it != m_bfd_info_map.end()) {
        sai_object_id_t bfd_oid = it->second;
        sai_object_type_t obj_type = objectTypeQuery(bfd_oid);
       SWSS_LOG_NOTICE("Found existing bfd object %s, type %s",
            sai_serialize_object_id(bfd_oid).c_str(),
            sai_serialize_object_type(obj_type).c_str());
        send_bfd_state_change_notification(bfd_oid, sai_state, false);
    } else {
        SWSS_LOG_NOTICE("Existing bfd object not found");
    }

    return SAI_STATUS_SUCCESS;
}

void SwitchVpp::resyncBfdSessionState()
{
    SWSS_LOG_ENTER();

    std::vector<vpp_bfd_state_notif_t> sessions;

    // Pending until the dump succeeds
    m_bfdResyncDue = true;

    if (vpp_bfd_session_dump([](const vpp_bfd_state_notif_t *s, void *ctx)
                             { static_cast<std::vector<vpp_bfd_state_notif_t> *>(ctx)->push_back(*s); }, &sessions) != 0)
    {
        SWSS_LOG_ERROR("BFD session dump failed, BFD state resync with VPP will be retried");
        return;
    }

    m_bfdResyncDue = false;

    size_t changed = 0;

    for (auto& session: sessions)
    {
        if (bfdSessionStateChanged(session))
        {
            asyncBfdStateUpdate(&session);
            changed++;
        }
    }

    SWSS_LOG_NOTICE("resynced the state of %zu BFD sessions with VPP: %zu changed",
                    sessions.size(), changed);
}

bool SwitchVpp::bfdSessionStateChanged(
        _In_ vpp_bfd_state_notif_t& session)
{
    SWSS_LOG_ENTER();

    vpp_bfd_info_t bfd_info;
    memset(&bfd_info, 0, sizeof(bfd_info));

    bfd_info.multihop = session.multihop;
    vpp_ip_addr_t_to_sai_ip_address_t(session.local_addr, bfd_info.local_addr);
    vpp_ip_addr_t_to_sai_ip_address_t(session.peer_addr, bfd_info.peer_addr);

    sai_object_id_t bfd_oid;

    {
        BFD_MUTEX;

        auto it = m_bfd_info_map.find(bfd_info);

        if (it == m_bfd_info_map.end())
        {
            return false;
        }

        bfd_oid = it->second;
    }

    // A session without a state change yet has no cached state: SONiC takes it to be DOWN
    sai_attribute_t attr;
    attr.id = SAI_BFD_SESSION_ATTR_STATE;

    auto known = SAI_BFD_SESSION_STATE_DOWN;

    if (get(SAI_OBJECT_TYPE_BFD_SESSION, bfd_oid, 1, &attr) == SAI_STATUS_SUCCESS)
    {
        known = static_cast<sai_bfd_session_state_t>(attr.value.s32);
    }

    return known != saiBfdSessionState(session.state);
}

sai_status_t SwitchVpp::vpp_dp_initialize()
{
    SWSS_LOG_ENTER();

    init_vpp_client();
    m_vpp_thread = std::make_shared<std::thread>(&SwitchVpp::vppProcessEvents, this);

    VppEventsThreadStarted = true;

    SWSS_LOG_NOTICE("VS DP initialized");

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::asyncIntfStateUpdate(const char *hwif_name, bool link_up)
{
    SWSS_LOG_ENTER();

    /*
     * Runs on the vslib event queue thread with m_apimutex held
     * (syncOnPlatformEvent()). The registry is internally synchronized, but a
     * record handed back by findBy*() would be read after that lock is dropped,
     * so ask for the oid as a value instead: the port type test and the oid
     * read both happen inside the registry lock.
     *
     * A null oid means the hwif is not a front panel port (BondEthernet, bvi, a
     * sub-interface) or has no oid yet. Only physical ports carry SAI port oper
     * status.
     */
    const sai_object_id_t port_oid = m_ifaceRegistry.resolvePhysicalPortOid(hwif_name);

    if (port_oid == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_INFO("no physical port record for hwif %s, ignoring link update", hwif_name);

        return SAI_STATUS_SUCCESS;
    }

    auto state = link_up ? SAI_PORT_OPER_STATUS_UP : SAI_PORT_OPER_STATUS_DOWN;

    send_port_oper_status_notification(port_oid, state, false);

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_set_interface_state (
        _In_ sai_object_id_t object_id,
        _In_ uint32_t vlan_id,
    _In_ bool is_up,
    _In_ uint32_t attr_count,
    _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    if (is_ip_nbr_active() == false) {
        return SAI_STATUS_SUCCESS;
    }

    std::string ifname;

    if (vppGetHwIfNameForPort(object_id, vlan_id, ifname, attr_count, attr_list))
    {
        const char *hwif_name = ifname.c_str();

        if (vlan_id)
        {
            vpp_set_sub_interface_state(ifname, is_up);
        }
        else if (interface_set_state(hwif_name, is_up) == 0 && is_up)
        {
            vpp_resync_sub_interface_admin_state(ifname);
        }

        SWSS_LOG_NOTICE("Updating router interface admin state %s %s", hwif_name,
                        (is_up ? "UP" : "DOWN"));
    }
    return SAI_STATUS_SUCCESS;
}

int SwitchVpp::vpp_set_sub_interface_state(
        _In_ const std::string& sub_hwif,
        _In_ bool is_up)
{
    SWSS_LOG_ENTER();

    int ret = interface_set_state(sub_hwif.c_str(), is_up);

    if (is_up && ret != 0)
    {
        /*
         * VPP's sw_interface_set_flags fails with "super-interface ... must be
         * up" while the parent is admin down, which is what happens to a VLAN
         * member or sub-port added before orchagent brings its port up. VPP
         * doesn't propagate a later parent admin up to the sub-interface, so
         * apply it from vpp_resync_sub_interface_admin_state() then.
         */
        m_sub_if_admin_up_pending.insert(sub_hwif);

        SWSS_LOG_NOTICE("admin up of %s refused (%d), applying it when its parent comes up",
                sub_hwif.c_str(), ret);
    }
    else
    {
        m_sub_if_admin_up_pending.erase(sub_hwif);
    }

    return ret;
}

std::vector<std::pair<std::string, bool>> SwitchVpp::vpp_resync_sub_interface_admin_state(
        _In_ const std::string& parent_hwif)
{
    SWSS_LOG_ENTER();

    std::vector<std::pair<std::string, bool>> applied;

    /*
     * The set is ordered, so the sub-interfaces of one parent ("<parent>.<vlan>")
     * are a contiguous range starting at "<parent>.".
     */
    const std::string prefix = parent_hwif + ".";

    auto it = m_sub_if_admin_up_pending.lower_bound(prefix);

    while (it != m_sub_if_admin_up_pending.end() && it->compare(0, prefix.size(), prefix) == 0)
    {
        int ret = interface_set_state(it->c_str(), true);

        if (ret == 0)
        {
            SWSS_LOG_NOTICE("applied deferred admin up to %s", it->c_str());
        }
        else
        {
            // the parent is up now, so there is nothing left to wait for
            SWSS_LOG_ERROR("deferred admin up of %s failed (%d)", it->c_str(), ret);
        }

        applied.emplace_back(*it, ret == 0);

        it = m_sub_if_admin_up_pending.erase(it);
    }

    return applied;
}

void SwitchVpp::deferSubInterfaceAdminUp(
        _In_ const std::vector<std::pair<std::string, bool>>& applied)
{
    SWSS_LOG_ENTER();

    for (const auto& sub : applied)
    {
        const std::string sub_hwif = sub.first;
        const bool admin_up = sub.second;

        VppTransaction::current().onRollback("deferred admin up of " + sub_hwif,
                [this, sub_hwif, admin_up]()
                {
                    m_sub_if_admin_up_pending.insert(sub_hwif);
                    return admin_up ? interface_set_state(sub_hwif.c_str(), false) : 0;
                });
    }
}

sai_status_t SwitchVpp::vpp_set_port_mtu (
        _In_ sai_object_id_t object_id,
        _In_ uint32_t vlan_id,
    _In_ uint32_t mtu,
    _In_ uint32_t attr_count,
    _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    if (is_ip_nbr_active() == false) {
        return SAI_STATUS_SUCCESS;
    }

    std::string ifname;

    if (vppGetHwIfNameForPort(object_id, vlan_id, ifname, attr_count, attr_list))
    {
        const char *hwif_name = ifname.c_str();

        hw_interface_set_mtu(hwif_name, mtu);
        SWSS_LOG_NOTICE("Updating router interface mtu %s to %u", hwif_name,
                        mtu);
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_set_interface_mtu (
        _In_ sai_object_id_t object_id,
        _In_ uint32_t vlan_id,
        _In_ uint32_t mtu)
{
    SWSS_LOG_ENTER();

    if (is_ip_nbr_active() == false) {
        return SAI_STATUS_SUCCESS;
    }

    std::string ifname;

    if (vppGetHwIfNameForPort(object_id, vlan_id, ifname) == true) {
        const char *hwif_name = ifname.c_str();

        sw_interface_set_mtu(hwif_name, mtu);
        SWSS_LOG_NOTICE("Updating router interface mtu %s to %u", hwif_name, mtu);
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_set_port_speed (
        _In_ sai_object_id_t object_id,
        _In_ uint32_t vlan_id,
    _In_ uint32_t speed,
    _In_ uint32_t attr_count,
    _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    if (is_ip_nbr_active() == false) {
        return SAI_STATUS_SUCCESS;
    }

    std::string ifname;

    if (vppGetHwIfNameForPort(object_id, vlan_id, ifname, attr_count, attr_list))
    {
        const char *hwif_name = ifname.c_str();

        // SAI port speed is in Mbps, VPP link speed is in Kbps
        uint32_t link_speed = speed * 1000;

        int status = sw_interface_set_link_speed(hwif_name, link_speed);

        if (status != 0)
        {
            SWSS_LOG_ERROR("Failed to update port %s speed to %u Mbps: %d",
                           hwif_name, speed, status);
            return SAI_STATUS_FAILURE;
        }

        /* Refresh SAI-VPP's cached speed before the set operation returns.
         * SONiC queries operational speed before bringing the port back up. */
        if (vpp_refresh_interface_speed(hwif_name) != 0)
        {
            SWSS_LOG_WARN("Failed to refresh VPP speed for %s after setting %u Mbps",
                          hwif_name, speed);
        }

        SWSS_LOG_NOTICE("Updating port %s speed to %u Mbps", hwif_name, speed);
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::UpdatePort(
        _In_ sai_object_id_t object_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_INGRESS_ACL, attr_count, attr_list);

    if (attr_type != NULL)
    {
        CHECK_STATUS(aclSetPortTableGroup(SAI_OBJECT_TYPE_PORT, object_id,
                    SAI_PORT_ATTR_INGRESS_ACL, attr_type->value.oid, true));
    }

    attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE, attr_count, attr_list);

    if (attr_type != NULL)
    {
        sflowPortSamplePacketSet(object_id, attr_type);
    }

    attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE, attr_count, attr_list);

    if(attr_type != NULL)
    {
        sflowPortSamplePacketSet(object_id, attr_type);
    }

    attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_EGRESS_ACL, attr_count, attr_list);

    if (attr_type != NULL)
    {
        CHECK_STATUS(aclSetPortTableGroup(SAI_OBJECT_TYPE_PORT, object_id,
                    SAI_PORT_ATTR_EGRESS_ACL, attr_type->value.oid, false));
    }

    attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, attr_count, attr_list);

    if (attr_type != NULL)
    {
        sai_status_t status = bindMirrorPort(object_id, attr_type);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to bind ingress mirror session to port %s, rc=%d",
                    sai_serialize_object_id(object_id).c_str(), status);
            return status;
        }
    }

    attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_EGRESS_MIRROR_SESSION, attr_count, attr_list);

    if (attr_type != NULL)
    {
        sai_status_t status = bindMirrorPort(object_id, attr_type);
        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to bind egress mirror session to port %s, rc=%d",
                    sai_serialize_object_id(object_id).c_str(), status);
            return status;
        }
    }

    if (is_ip_nbr_active() == false) {
        return SAI_STATUS_SUCCESS;
    }

    attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_ADMIN_STATE, attr_count, attr_list);

    if (attr_type != NULL)
    {
        vpp_set_interface_state(object_id, 0, attr_type->value.booldata,
            attr_count, attr_list);
    }

    attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_MTU, attr_count, attr_list);

    if (attr_type != NULL)
    {
        vpp_set_port_mtu(object_id, 0, attr_type->value.u32,
            attr_count, attr_list);
    }

    attr_type = sai_metadata_get_attr_by_id(SAI_PORT_ATTR_SPEED, attr_count, attr_list);

    if (attr_type != NULL)
    {
        vpp_set_port_speed(object_id, 0, attr_type->value.u32,
            attr_count, attr_list);
    }

    return SAI_STATUS_SUCCESS;
}

static void get_intf_vlanid (std::string& sub_ifname, int *vlan_id, std::string& if_name)
{
    SWSS_LOG_ENTER();

    std::size_t pos = sub_ifname.find(".");

    if (pos == std::string::npos)
    {
        if_name = sub_ifname;
        *vlan_id = 0;
    } else {
        if_name = sub_ifname.substr(0, pos);
        std::string vlan = sub_ifname.substr(pos+1);
        *vlan_id = std::stoi(vlan);
    }
}
static void get_vlan_intf_vlanid(std::string& if_name, std::string& vlan_prefix, int* vlan_id)
{
    SWSS_LOG_ENTER();

    // Check if the if_name starts with vlan_prefix
    if (if_name.compare(0, vlan_prefix.length(), vlan_prefix) != 0) {
        // If it doesn't start with vlan_prefix, set vlan_id to 0
        *vlan_id = 0;
        return;
    }

    // Find the position of the first digit in the string
    size_t pos = if_name.find_first_of("0123456789");

    // Check if a digit is found
    if (pos == std::string::npos) {
        // If no digit is found, set vlan_id to 0
        *vlan_id = 0;
        return;
    }

    // Extract the numeric part using substr
    std::string numeric_part = if_name.substr(pos);

    // Convert the numeric part to an integer using stoi
    *vlan_id = std::stoi(numeric_part);
}
static void vpp_serialize_intf_data (std::string& k1, std::string& k2, std::string &serializedData)
{
    SWSS_LOG_ENTER();

    serializedData.append(k1);
    serializedData.append("@");
    serializedData.append(k2);
}

static void vpp_deserialize_intf_data (std::string &serializedData, std::string& k1, std::string& k2)
{
    SWSS_LOG_ENTER();

    std::size_t pos = serializedData.find("@");

    if (pos != std::string::npos)
    {
        k1 = serializedData.substr(0, pos);
        k2 = serializedData.substr(pos+1);
    } else {
        SWSS_LOG_WARN("String %s does not contain delimiter @", serializedData.c_str());
    }
}

sai_status_t SwitchVpp::vpp_add_del_intf_ip_addr_norif (
    _In_ const std::string& ip_prefix_key,
    _In_ sai_route_entry_t& route_entry,
    _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    bool is_v6 = false;

    is_v6 = (route_entry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV6) ? true : false;

    // Check if this is an IPv6 link-local address (fe80::/10)
    if (is_v6) {
        const uint8_t* addr = route_entry.destination.addr.ip6;
        // Link-local addresses start with fe80::/10, so first byte is 0xfe and second byte is 0x80-0xbf
        if (addr[0] == 0xfe && (addr[1] & 0xc0) == 0x80) {
            SWSS_LOG_INFO("Skipping configuring interface IP: IPv6 link-local address");
            return SAI_STATUS_SUCCESS;
        }
    }

    std::string full_if_name;
    std::string ip_prefix_str;
    std::string intf_data;

    if (is_add)
    {
        bool found = vpp_get_intf_name_for_prefix(route_entry.destination, is_v6, full_if_name);
        if (found == false)
        {
            SWSS_LOG_ERROR("host interface for prefix not found");
            return SAI_STATUS_FAILURE;
        }
    } else {
        if (vpp_intf_get_prefix_entry(ip_prefix_key, intf_data) == false)
        {
            SWSS_LOG_DEBUG("No interface ip address found for %s", ip_prefix_key.c_str());
            return SAI_STATUS_SUCCESS;
        }
        vpp_deserialize_intf_data(intf_data, full_if_name, ip_prefix_str);
    }

    const char *linux_ifname;
    int vlan_id = 0;
    std::string if_name;

    std::string vlan_prefix = "Vlan";
    if (full_if_name.compare(0, vlan_prefix.length(), vlan_prefix) == 0)
    {
        get_vlan_intf_vlanid(full_if_name, vlan_prefix, &vlan_id);
        SWSS_LOG_NOTICE("It's Vlan interface. Vlan id: %d", vlan_id);
    } else {
        get_intf_vlanid(full_if_name, &vlan_id, if_name);
    }
    linux_ifname= full_if_name.c_str();

    std::string addr_family = ((is_v6) ? "v6" : "v4");

    swss::IpPrefix intf_ip_prefix;

    if (is_add)
    {
        bool ret = vpp_get_intf_ip_address(linux_ifname, route_entry.destination, is_v6, ip_prefix_str);
        if (ret == false)
        {
            SWSS_LOG_DEBUG("No ip address to add on router interface %s", linux_ifname);
            return SAI_STATUS_SUCCESS;
        }
        SWSS_LOG_NOTICE("Adding ip address on router interface %s", linux_ifname);

        intf_ip_prefix = swss::IpPrefix(ip_prefix_str.c_str());

        sai_ip_prefix_t saiIpPrefix;

        copy(saiIpPrefix, intf_ip_prefix);

        std::string sai_prefix;

        sai_prefix = sai_serialize_ip_prefix(saiIpPrefix);

        vpp_serialize_intf_data(full_if_name, sai_prefix, intf_data);
    } else {
        sai_ip_prefix_t saiIpPrefix;

              SWSS_LOG_NOTICE("Removing ip address on router interface %s", linux_ifname);

        sai_deserialize_ip_prefix(ip_prefix_str, saiIpPrefix);

        intf_ip_prefix = getIpPrefixFromSaiPrefix(saiIpPrefix);
    }

    vpp_ip_route_t vpp_ip_prefix;
    swss::IpAddress m_ip = intf_ip_prefix.getIp();

    vpp_ip_prefix.prefix_len = intf_ip_prefix.getMaskLength();

    switch (m_ip.getIp().family)
    {
        case AF_INET:
        {
            struct sockaddr_in *sin =  &vpp_ip_prefix.prefix_addr.addr.ip4;

            vpp_ip_prefix.prefix_addr.sa_family = AF_INET;
            sin->sin_addr.s_addr = m_ip.getV4Addr();
            break;
        }
        case AF_INET6:
        {
            const uint8_t *prefix = m_ip.getV6Addr();
            struct sockaddr_in6 *sin6 =  &vpp_ip_prefix.prefix_addr.addr.ip6;

            vpp_ip_prefix.prefix_addr.sa_family = AF_INET6;
            memcpy(sin6->sin6_addr.s6_addr, prefix, sizeof(sin6->sin6_addr.s6_addr));
            break;
        }
        default:
        {
            throw std::logic_error("Invalid family");
        }
    }

    /*
     * full_if_name is the kernel netdev that owns the prefix, i.e. a host OS
     * interface name: "Ethernet0[.<vlan>]", "PortChannel<N>[.<vlan>]" or
     * "Vlan<N>". resolveHwIfByOsIf() resolves every one of those forms,
     * sub-interface suffix included, so no per-family string surgery is needed
     * here. It also replaces a std::stoi() on the PortChannel name that used to
     * silently parse "102.20" as 102 and program the address onto the bond main
     * interface instead of the sub-interface.
     */
    const std::string hw_ifname_str = m_ifaceRegistry.resolveHwIfByOsIf(full_if_name);

    if (hw_ifname_str.empty())
    {
        SWSS_LOG_ERROR("no hwif found for interface %s", full_if_name.c_str());

        return SAI_STATUS_FAILURE;
    }

    const char *hw_ifname = hw_ifname_str.c_str();

    SWSS_LOG_NOTICE("Setting ip on hw_ifname %s", hw_ifname);

    if (is_add)
    {
        auto rec = m_ifaceRegistry.findByOsIf(full_if_name);

        const sai_object_id_t port_oid = rec ? rec->getOid() : SAI_NULL_OBJECT_ID;

        /*
         * A PORT that already has a tap, and nothing else. A LAG, a BVI or a
         * sub-interface has no tap MAC of its own to reconcile, and the hostif
         * keyed map this replaces answered for none of them either -- so the
         * tap test keeps a miss quiet here instead of letting
         * restorePortTapMac() log it as a failure.
         */
        if (objectTypeQuery(port_oid) == SAI_OBJECT_TYPE_PORT &&
                !m_ifaceRegistry.resolveTapName(port_oid).empty())
        {
            SWSS_LOG_NOTICE("reconciling tap MAC for %s before IP programming",
                    full_if_name.c_str());
            CHECK_STATUS(restorePortTapMac(port_oid));
        }
        else
        {
            SWSS_LOG_DEBUG("tap MAC reconciliation is not applicable to %s",
                    full_if_name.c_str());
        }
    }

    int ret = interface_ip_address_add_del(hw_ifname, &vpp_ip_prefix, is_add);

    if (ret == 0 && vpp_ip_prefix.prefix_addr.sa_family == AF_INET)
    {
        vpp_sonic_ext_copp_ip2me_addr_add_del(
                vpp_ip_prefix.prefix_addr.addr.ip4.sin_addr.s_addr, is_add);
    }

    if (ret == 0)
    {
        if (is_add)
        {
            m_intf_prefix_map[ip_prefix_key] = intf_data;
            m_tunnel_mgr_ipip.retry_pending_unnumbered(vpp_ip_prefix.prefix_addr);
        }
        else
        {
            vpp_intf_remove_prefix_entry(ip_prefix_key);
        }
        return SAI_STATUS_SUCCESS;
    }
    else {
        return SAI_STATUS_FAILURE;
    }
}

enum class LpbOpType {
    NOP_LPB_IF = 0,
    ADD_IP_LPB_IF = 1,
    DEL_IP_LPB_IF = 2,
    ADD_LPB_IF = 3,
    DEL_LPB_IF = 4,
};

LpbOpType getLoopbackOperationType (
    _In_ bool is_add,
    _In_ const std::string vppIfName,
    _In_ sai_route_entry_t route_entr,
    _In_ const std::unordered_map<std::string, std::string>& lpbIpToIfMap)
{
    SWSS_LOG_ENTER();

    if (is_add) {
        if ((!vppIfName.empty()) && (vppIfName.find("loop") != std::string::npos)) {
            return LpbOpType::ADD_IP_LPB_IF;
        } else if (vppIfName.empty()) {
            return LpbOpType::ADD_LPB_IF;
        }
    } else {
        int count = 0;
        // Iterate over all elements in the unordered_map
        for (const auto& pair : lpbIpToIfMap) {
            if (pair.second == vppIfName) {
                ++count;
            }
        }
        if (count == 1) {
            // last IP then remove the loopback interface
            return LpbOpType::DEL_LPB_IF;
        } else {
            return LpbOpType::DEL_IP_LPB_IF;
        }
    }
    return LpbOpType::NOP_LPB_IF;
}

sai_status_t SwitchVpp::process_interface_loopback (
   _In_ const std::string &serializedObjectId,
   _In_ bool &isLoopback,
   _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    sai_route_entry_t route_entry;
    sai_deserialize_route_entry(serializedObjectId, route_entry);
    std::string destinationIP = extractDestinationIP(serializedObjectId);
    std::string hostIfName = "";

    if (is_add)
    {
        hostIfName = get_intf_name_for_prefix(route_entry);
    } else
    {
        hostIfName = lpbIpToHostIfMap[destinationIP];
    }

    isLoopback = (hostIfName.find("Loopback") != std::string::npos);
    SWSS_LOG_NOTICE("hostIfName:%s isLoopback:%u", hostIfName.c_str(), isLoopback);

    if (isLoopback) {
        std::string vppIfName = lpbHostIfToVppIfMap[hostIfName];
        LpbOpType lpbOp = getLoopbackOperationType(is_add, vppIfName, route_entry, lpbIpToIfMap);

        switch (lpbOp) {
            case LpbOpType::ADD_IP_LPB_IF:

                // interface exists - add ip to interface
                SWSS_LOG_NOTICE("hostIfName:%s exists new-ip:%s",
                    hostIfName.c_str(), destinationIP.c_str());

                // update interafce with ip add
                vpp_interface_ip_address_update(vppIfName.c_str(),
                    serializedObjectId, true);

                lpbIpToIfMap[destinationIP] = vppIfName;
                lpbIpToHostIfMap[destinationIP] = hostIfName;
                break;

            case LpbOpType::DEL_IP_LPB_IF:

                // interface exists - remove ip from interface
                SWSS_LOG_NOTICE("hostIfName:%s exists new-ip:%s",
                    hostIfName.c_str(), destinationIP.c_str());

                // update interafce with ip remove
                vpp_interface_ip_address_update(vppIfName.c_str(),
                    serializedObjectId, false);

                lpbIpToIfMap.erase(destinationIP);
                lpbIpToHostIfMap.erase(destinationIP);
                break;

            case LpbOpType::DEL_LPB_IF:

                // interface exists - delete interface
                vpp_del_lpb_intf_ip_addr(serializedObjectId);
                break;

            case LpbOpType::ADD_LPB_IF:

                // interface does not exist - create interface
                vpp_add_lpb_intf_ip_addr(serializedObjectId);
                break;

            default:

                SWSS_LOG_INFO("No matching loopback hostIfName:%s new-ip:%s",
                    hostIfName.c_str(), destinationIP.c_str());
                break;
        }
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_interface_ip_address_update (
    _In_ const char *vppIfname,
    _In_ const std::string &serializedObjectId,
    _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    sai_route_entry_t route_entry;
    sai_deserialize_route_entry(serializedObjectId, route_entry);
    std::string destinationIP = extractDestinationIP(serializedObjectId);

    vpp_ip_route_t ip_route;
    create_route_prefix(&route_entry, &ip_route);

    if (route_entry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV6)
    {
        char prefixIp6Str[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &(ip_route.prefix_addr.addr.ip6.sin6_addr),
            prefixIp6Str, INET6_ADDRSTRLEN);

    } else if (route_entry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
        char prefixIp4Str[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &(ip_route.prefix_addr.addr.ip4.sin_addr),
            prefixIp4Str, INET_ADDRSTRLEN);
    } else {
        SWSS_LOG_ERROR("Could not determine IP address family!  destinationIP:%s",
            destinationIP.c_str());
    }

    int ret = interface_ip_address_add_del(vppIfname, &ip_route, is_add);
    if (ret != 0) {
        SWSS_LOG_ERROR("interface_ip_address_add returned error");
    } else if (is_add) {
        m_tunnel_mgr_ipip.retry_pending_unnumbered(ip_route.prefix_addr);
    }

    if (ret == 0 && route_entry.destination.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
        vpp_sonic_ext_copp_ip2me_addr_add_del(
                ip_route.prefix_addr.addr.ip4.sin_addr.s_addr, is_add);
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_add_lpb_intf_ip_addr (
    _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_route_entry_t route_entry;
    sai_deserialize_route_entry(serializedObjectId, route_entry);
    std::string destinationIP = extractDestinationIP(serializedObjectId);

    // Retrieve the current instance for the interface
    uint32_t instance = getNextLoopbackInstance();

    // Generate the loopback interface name
    std::string vppIfName = "loop" + std::to_string(instance);

    // Store the current instance interface pair
    lpbInstMap[vppIfName] = instance;

    SWSS_LOG_NOTICE("vpp_add_lpb vppIfName:%s instance:%u",
        vppIfName.c_str(), instance);

    // Get new list of physical interfaces from VS
    refresh_interfaces_list();

    // Create the loopback instance in vpp
    int ret = create_loopback_instance(vppIfName.c_str(), instance);
    if (ret != 0) {
        SWSS_LOG_ERROR("create_loopback_instance returned error: %d", ret);
    }

    // Get new list of physical interfaces from VS
    refresh_interfaces_list();

    //Set state up
    interface_set_state(vppIfName.c_str(), true /*is_up*/);

    const std::string hostIfname = get_intf_name_for_prefix(route_entry);
    SWSS_LOG_NOTICE("get_intf_name_for_prefix:%s", hostIfname.c_str());
    lpbHostIfToVppIfMap[hostIfname] = vppIfName;

    // The IP2ME route carrying the address is in the loopback's virtual
    // router. Bind the loopback to that table before the address goes on.
    vpp_router_interface_set_vrf(route_entry.vr_id, vppIfName.c_str(), 0, hostIfname.c_str());

    // create lcp tap between vpp and host
    {
        init_vpp_client();

        std::ostringstream tap_stream;
        tap_stream << "tap_" << hostIfname;
        std::string tap = tap_stream.str();

        SWSS_LOG_DEBUG("configure_lcp_interface vpp_name:%s sonic_name:%s",
            vppIfName.c_str(), hostIfname.c_str());
        configure_lcp_interface(vppIfName.c_str(), tap.c_str(), true);

        // add tc filter to redirect traffic from tap to Loopback
        CHECK_STATUS(add_tc_filter_redirect(tap, hostIfname));
    }

    // Store the ip/vppIfName pair
    lpbIpToIfMap[destinationIP] = vppIfName;
    lpbIpToHostIfMap[destinationIP] = hostIfname;

    // Update vpp interface ip address
    vpp_interface_ip_address_update(vppIfName.c_str(), serializedObjectId, true);

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_del_lpb_intf_ip_addr (
    _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_route_entry_t route_entry;
    sai_deserialize_route_entry(serializedObjectId, route_entry);
    std::string destinationIP = extractDestinationIP(serializedObjectId);

    std::string vppIfName = lpbIpToIfMap[destinationIP];
    const std::string hostIfname = lpbIpToHostIfMap[destinationIP];
    uint32_t instance = lpbInstMap[vppIfName];

    // Update vpp interface ip address
    vpp_interface_ip_address_update(vppIfName.c_str(), serializedObjectId, false);

    // Delete the loopback instance
    delete_loopback(vppIfName.c_str(), instance);

    // refresh interfaces list as we have deleted the loopback interface
    refresh_interfaces_list();

    // Remove the IP/interface mappings from the maps
    lpbInstMap.erase(vppIfName);
    lpbIpToIfMap.erase(destinationIP);
    lpbIpToHostIfMap.erase(destinationIP);
    lpbHostIfToVppIfMap.erase(hostIfname);

    // Mark the loopback instance available
    markLoopbackInstanceDeleted(instance);

    return SAI_STATUS_SUCCESS;
}

int SwitchVpp::vpp_add_ip_vrf (_In_ sai_object_id_t objectId, uint32_t vrf_id)
{
    SWSS_LOG_ENTER();

    auto it = vrf_objMap.find(objectId);

    if (it != vrf_objMap.end()) {
        auto sw = it->second;
        if (sw != nullptr) {
                 SWSS_LOG_NOTICE("VRF(%s) with id %u already exists", sai_serialize_object_id(objectId).c_str(), sw->m_vrf_id);
        } else {
            SWSS_LOG_ERROR("VRF(%s) object with null data", sai_serialize_object_id(objectId).c_str());
        }
        return 0;
    }

    bool has_vrf_table = false;
    for (const auto &kv : vrf_objMap) {
        if (kv.second != nullptr && kv.second->m_vrf_id == vrf_id) {
            has_vrf_table = true;
            break;
        }
    }

    std::string vrf_name = "vrf_" + std::to_string(vrf_id);

    /*
     * Table 0 always exists. Any other table has to exist in both address
     * families before an interface can be bound to it or a route added.
     */
    if (vrf_id != 0) {
        if (ip_vrf_add(vrf_id, vrf_name.c_str(), false) != 0) {
            SWSS_LOG_ERROR("Failed to create IPv4 VRF table %u for %s",
                           vrf_id, sai_serialize_object_id(objectId).c_str());
            return -1;
        }
        if (ip_vrf_add(vrf_id, vrf_name.c_str(), true) != 0) {
            SWSS_LOG_ERROR("Failed to create IPv6 VRF table %u for %s",
                           vrf_id, sai_serialize_object_id(objectId).c_str());
            ip_vrf_del(vrf_id, vrf_name.c_str(), false);
            return -1;
        }
    }
    SWSS_LOG_NOTICE("VRF(%s) with id %u created in VS", sai_serialize_object_id(objectId).c_str(), vrf_id);

    if (!has_vrf_table) {
        if (vpp_sonic_ext_copp_ip2me_addr_add_del(htonl(INADDR_BROADCAST), true) != 0) {
            SWSS_LOG_ERROR("Failed to add 255.255.255.255 to the CoPP IP2ME addresses, "
                           "so limited broadcasts reach the CPU unpoliced");
        }
        if (m_dhcp_trap_active &&
                vpp_ip4_limited_broadcast_receive(vrf_id, true) != 0) {
            return -1;
        }
    }

    vrf_objMap[objectId] = std::make_shared<IpVrfInfo>(objectId, vrf_id, vrf_name, false);

    uint32_t hash_mask =  VPP_IP_API_FLOW_HASH_SRC_IP | VPP_IP_API_FLOW_HASH_DST_IP | \
        VPP_IP_API_FLOW_HASH_SRC_PORT | VPP_IP_API_FLOW_HASH_DST_PORT | \
        VPP_IP_API_FLOW_HASH_PROTO | VPP_IP_API_FLOW_HASH_PEEK_INNER;

    int ret = vpp_ip_flow_hash_set(vrf_id, hash_mask, AF_INET);
    SWSS_LOG_NOTICE("ip flow hash set for VRF %s with vrf_id %u in VS, status %d",
                    sai_serialize_object_id(objectId).c_str(), vrf_id, ret);
    ret = vpp_ip_flow_hash_set(vrf_id, hash_mask, AF_INET6);
    SWSS_LOG_NOTICE("ip6 flow hash set for VRF %s with vrf_id %u in VS, status %d",
                    sai_serialize_object_id(objectId).c_str(), vrf_id, ret);

    return 0;
}

int SwitchVpp::vpp_del_ip_vrf (_In_ sai_object_id_t objectId)
{
    SWSS_LOG_ENTER();

    auto it = vrf_objMap.find(objectId);
    int ret = 0;

    if (it != vrf_objMap.end()) {
        auto sw = it->second;
        if (sw != nullptr) {
            SWSS_LOG_NOTICE("Deleting VRF(%s) with id %u", sai_serialize_object_id(objectId).c_str(), sw->m_vrf_id);
            if (sw->m_vrf_id != 0) {
                if (m_dhcp_trap_active) {
                    vpp_ip4_limited_broadcast_receive(sw->m_vrf_id, false);
                }
                int ret4 = ip_vrf_del(sw->m_vrf_id, sw->m_vrf_name.c_str(), false);
                int ret6 = ip_vrf_del(sw->m_vrf_id, sw->m_vrf_name.c_str(), true);
                if (ret4 != 0 || ret6 != 0) {
                    SWSS_LOG_ERROR("Failed to delete VRF(%s) table %u: IPv4 %d, IPv6 %d",
                                   sai_serialize_object_id(objectId).c_str(), sw->m_vrf_id, ret4, ret6);
                    ret = ret4 != 0 ? ret4 : ret6;
                }
            }
            /*
             * Forget the VRF even if a delete failed: a kept entry would make
             * vpp_add_ip_vrf() skip re-creating the family that was deleted.
             */
            if (sw->m_vrf_id >= vrf_table_id_base &&
                sw->m_vrf_id < vrf_table_id_base + vrf_table_id_pool_size) {
                vrf_table_id_pool.free(sw->m_vrf_id);
            }
            vrf_objMap.erase(it);
        }
    }
    return ret;
}

/*
 * Makes the IPv4 limited broadcast address, 255.255.255.255, a local receive
 * in table vrf_id. VPP installs it in every IPv4 table as a drop, but at the
 * lowest FIB source priority so that it can be overridden ("drop, but we'll
 * allow it to be usurped by the likes of DHCP"), and ip4-local accepts a
 * packet to it from a source it has no route to, such as a DHCP client's
 * 0.0.0.0. A limited broadcast is link-local (RFC 1812 says a router must
 * not forward it), so receiving it rather than dropping it is what a router
 * does with it.
 *
 * With the route a limited broadcast that reaches an L3 interface goes to
 * ip4-local and from there to the kernel, through linux-cp's punt redirect
 * to the interface's host tap. For a VLAN that is the BVI's copy of a
 * flooded broadcast, and it is how a DHCPv4 client broadcast reaches the
 * DHCP relay when the SAI_HOSTIF_TRAP_TYPE_DHCP action is COPY (see
 * SwitchVppFdb.cpp). Under TRAP the client broadcast is punted at a VLAN
 * member, but the same local route is required when it arrives on a routed
 * interface. With no active DHCP trap, routed ports keep VPP's default drop.
 *
 * While a DHCP trap is active a limited broadcast is to-me traffic, and
 * vpp_add_ip_vrf() adds 255.255.255.255 to sonic-ext-copp-ip2me's address set
 * with the switch's own addresses. The semantic DHCP row makes copp-ip2me
 * defer these packets to the DHCP trap-group policer at copp-ifout.
 */
int SwitchVpp::vpp_ip4_limited_broadcast_receive(
        _In_ uint32_t vrf_id,
        _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    vpp_ip_route_t *route = (vpp_ip_route_t *)
        calloc(1, sizeof(vpp_ip_route_t) + sizeof(vpp_ip_nexthop_t));

    if (!route)
    {
        SWSS_LOG_ERROR("Failed to allocate the limited broadcast route for VRF %u", vrf_id);
        return -1;
    }

    route->vrf_id = vrf_id;
    route->is_multipath = false;
    route->nexthop_cnt = 1;
    route->prefix_len = 32;
    route->prefix_addr.sa_family = AF_INET;
    route->prefix_addr.addr.ip4.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    route->nexthop[0].addr.sa_family = AF_INET;
    route->nexthop[0].type = VPP_NEXTHOP_LOCAL;
    route->nexthop[0].sw_if_index = (uint32_t)~0;

    int ret = ip_route_add_del(route, is_add);

    free(route);

    if (ret != 0)
    {
        SWSS_LOG_ERROR("Failed to %s the 255.255.255.255/32 local receive in VRF %u (ret %d)",
                is_add ? "add" : "remove", vrf_id, ret);
    }
    else
    {
        SWSS_LOG_NOTICE("%s the 255.255.255.255/32 local receive in VRF %u",
                is_add ? "Added" : "Removed", vrf_id);
    }

    return ret;
}

/*
 * Give a virtual router created through SAI a VPP table of its own, before any
 * router interface or route refers to it. The default virtual router is created
 * at switch init without passing through here and keeps table 0.
 *
 * Nothing in SAI ties a virtual router to a kernel VRF, and saivpp programs the
 * routes itself, so the id is allocated rather than read from the kernel. The
 * exception is NO_LINUX_NL=n: linux-cp then syncs the kernel routes, into VPP
 * tables keyed by the kernel table id, so the virtual router has to use that
 * id. It is resolved per router interface by vpp_router_interface_set_vrf.
 */
sai_status_t SwitchVpp::vpp_create_vrf_table(
        _In_ sai_object_id_t objectId)
{
    SWSS_LOG_ENTER();

    if (is_ip_nbr_active() == false)
    {
        SWSS_LOG_NOTICE("VRF(%s) takes its table id from the kernel VRF, routes are synced by linux-cp",
                        sai_serialize_object_id(objectId).c_str());
        return SAI_STATUS_SUCCESS;
    }

    int id = vrf_table_id_pool.alloc();

    if (id < 0)
    {
        SWSS_LOG_ERROR("No free VPP table id for VRF(%s)", sai_serialize_object_id(objectId).c_str());
        return SAI_STATUS_INSUFFICIENT_RESOURCES;
    }

    uint32_t vrf_id = (uint32_t)id;

    if (vpp_add_ip_vrf(objectId, vrf_id) != 0)
    {
        vrf_table_id_pool.free(vrf_id);
        return SAI_STATUS_FAILURE;
    }

    SWSS_LOG_NOTICE("VRF(%s) allocated VPP table %u", sai_serialize_object_id(objectId).c_str(), vrf_id);

    return SAI_STATUS_SUCCESS;
}

/*
 * Bind an interface to a table in both address families. VPP refuses to move an
 * interface that still has an address (-114).
 *
 * With undo, each family's previous table is read first, a family already in
 * the table is left alone, and each bound family records its restore at once,
 * so a failure on the other family still moves it back.
 */
static int vpp_set_interface_table(
        _In_ const char *hwif_name,
        _In_ uint32_t sub_id,
        _In_ uint32_t vrf_id,
        _In_ bool undo = false)
{
    SWSS_LOG_ENTER();

    const std::string parent = hwif_name;
    const std::string name = sub_id ? parent + "." + std::to_string(sub_id) : parent;

    for (bool is_ipv6 : {false, true})
    {
        const char *family = is_ipv6 ? "IPv6" : "IPv4";
        uint32_t previous = 0;

        if (undo)
        {
            int ret = get_interface_vrf(name.c_str(), is_ipv6, &previous);
            if (ret != 0)
            {
                SWSS_LOG_ERROR("Failed to query %s VRF for %s (%d)", family, name.c_str(), ret);
                return ret;
            }

            if (previous == vrf_id)
            {
                continue;
            }
        }

        int ret = set_interface_vrf(hwif_name, sub_id, vrf_id, is_ipv6);
        if (ret != 0)
        {
            SWSS_LOG_ERROR("Failed to bind %s to %s table %u: %d", name.c_str(), family, vrf_id, ret);
            return ret;
        }

        if (undo)
        {
            VppTransaction::current().onRollback(std::string(family) + " VRF of " + name,
                    [parent, sub_id, previous, is_ipv6]()
                    {
                        return set_interface_vrf(parent.c_str(), sub_id, previous, is_ipv6);
                    });
        }
    }

    return 0;
}

/*
 * Bind the VPP interface of a router interface to its virtual router's table.
 * Callers run this before the interface has an address; addresses arrive
 * later, from the IP2ME routes.
 */
sai_status_t SwitchVpp::vpp_router_interface_set_vrf(
        _In_ sai_object_id_t vr_oid,
        _In_ const char *hwif_name,
        _In_ uint32_t sub_id,
        _In_ const char *linux_ifname,
        _Inout_ RifCreateState *state)
{
    SWSS_LOG_ENTER();

    if (vr_oid == SAI_NULL_OBJECT_ID || hwif_name == NULL)
    {
        return SAI_STATUS_SUCCESS;
    }

    uint32_t vrf_id = 0;
    auto vrf = vpp_get_ip_vrf(vr_oid);

    // Only callers that pass state undo what they leave bound to the table,
    // so only they may undo its registration. Table 0 always exists and is
    // never deleted, so registering it is kept.
    bool registered = false;
    auto register_vrf = [&](uint32_t table)
    {
        int ret = vpp_add_ip_vrf(vr_oid, table);

        if (ret == 0 && state != nullptr && table != 0)
        {
            registered = true;
            VppTransaction::current().onRollback("registration of VRF(" + sai_serialize_object_id(vr_oid) + ")",
                    [this, vr_oid]() { return vpp_del_ip_vrf(vr_oid); });
        }

        return ret;
    };

    if (vrf != nullptr)
    {
        vrf_id = vrf->m_vrf_id;
    }
    else
    {
        sai_attribute_t attr;
        attr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;

        if (get(SAI_OBJECT_TYPE_SWITCH, m_switch_id, 1, &attr) == SAI_STATUS_SUCCESS &&
            attr.value.oid == vr_oid)
        {
            // registering the default table sets its flow hash
            if (register_vrf(0) != 0)
            {
                return SAI_STATUS_FAILURE;
            }
        }
        else
        {
            /*
             * A virtual router without a table of its own (routes synced by
             * linux-cp): follow the kernel VRF of the host interface. Leave the
             * virtual router unregistered when that gives nothing usable, so a
             * later router interface can still resolve it.
             */
            if (linux_ifname == NULL || vpp_get_vrf_id(linux_ifname, &vrf_id) != 0 || vrf_id == 0)
            {
                SWSS_LOG_ERROR("VRF(%s) has no VPP table and %s is in no kernel VRF, not binding %s",
                               sai_serialize_object_id(vr_oid).c_str(),
                               linux_ifname ? linux_ifname : "(none)", hwif_name);
                return SAI_STATUS_FAILURE;
            }

            if (vrf_id >= vrf_table_id_base && vrf_id < vrf_table_id_base + vrf_table_id_pool_size)
            {
                SWSS_LOG_ERROR("Kernel table %u of %s is inside the allocated VPP table range, not binding %s",
                               vrf_id, linux_ifname, hwif_name);
                return SAI_STATUS_FAILURE;
            }

            if (register_vrf(vrf_id) != 0)
            {
                return SAI_STATUS_FAILURE;
            }
        }
    }

    // An interface created by this request is normally unbound by its delete,
    // but that runs after the table registered above is deleted.
    const bool restore = state != nullptr && !state->interface_created;
    const bool undo = restore || registered;

    if (!undo && vrf_id == 0)
    {
        // a new interface is already in table 0
        return SAI_STATUS_SUCCESS;
    }

    SWSS_LOG_NOTICE("Binding %s (sub %u) to VRF(%s) table %u",
                    hwif_name, sub_id, sai_serialize_object_id(vr_oid).c_str(), vrf_id);

    if (vpp_set_interface_table(hwif_name, sub_id, vrf_id, undo) != 0)
    {
        return SAI_STATUS_FAILURE;
    }

    return SAI_STATUS_SUCCESS;
}

std::shared_ptr<IpVrfInfo> SwitchVpp::vpp_get_ip_vrf (_In_ sai_object_id_t objectId)
{
    SWSS_LOG_ENTER();

    auto it = vrf_objMap.find(objectId);

    if (it != vrf_objMap.end()) {
        auto vrf = it->second;
        if (vrf == nullptr) {
            SWSS_LOG_NOTICE("No Vrf found with id %s", sai_serialize_object_id(objectId).c_str());
        }
        return vrf;
    }
    return nullptr;
}

int SwitchVpp::exec(const std::string& command, std::string& output)
{
    SWSS_LOG_ENTER();

    return swss::exec(command, output);
}

/*
 * VS uses linux's vrf table id when linux_nl is active
 */
int SwitchVpp::vpp_get_vrf_id (const char *linux_ifname, uint32_t *vrf_id)
{
    SWSS_LOG_ENTER();

    std::stringstream cmd;
    std::string res;

    cmd << IP_CMD << " link show dev " << linux_ifname;
    int ret = exec(cmd.str(), res);
    if (ret)
    {
        SWSS_LOG_ERROR("Command '%s' failed with rc %d", cmd.str().c_str(), ret);
        return -1;
    }

    std::stringstream table_cmd;

    table_cmd << IP_CMD << " -d link show dev " << linux_ifname << " | grep -o 'vrf_slave table [0-9]\\+' | cut -d' ' -f3";
    ret = exec(table_cmd.str(), res);
    if (ret)
    {
        SWSS_LOG_ERROR("Command '%s' failed with rc %d", table_cmd.str().c_str(), ret);
        return -1;
    }

    if (res.length() != 0)
    {
        *vrf_id = std::stoi(res);
    } else {
        *vrf_id = 0;
    }

    return 0;
}

sai_status_t SwitchVpp::vpp_register_router_interface(
        _In_ sai_object_id_t rif_oid,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto attr_type = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_TYPE, attr_count, attr_list);

    if (attr_type == nullptr)
    {
        SWSS_LOG_ERROR("RIF type is missing for %s", sai_serialize_object_id(rif_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    const int32_t rif_type = attr_type->value.s32;

    if (rif_type != SAI_ROUTER_INTERFACE_TYPE_PORT &&
        rif_type != SAI_ROUTER_INTERFACE_TYPE_SUB_PORT &&
        rif_type != SAI_ROUTER_INTERFACE_TYPE_VLAN)
    {
        return SAI_STATUS_SUCCESS;
    }

    auto attr_id = rif_type == SAI_ROUTER_INTERFACE_TYPE_VLAN ?
        SAI_ROUTER_INTERFACE_ATTR_VLAN_ID : SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
    auto attr_backing = sai_metadata_get_attr_by_id(attr_id, attr_count, attr_list);

    if (attr_backing == nullptr)
    {
        SWSS_LOG_ERROR("Backing interface is missing for RIF %s",
                sai_serialize_object_id(rif_oid).c_str());
        return SAI_STATUS_FAILURE;
    }
    uint16_t vlan_id = 0;

    if (rif_type == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
    {
        auto attr_vlan = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID, attr_count, attr_list);

        if (attr_vlan == nullptr)
        {
            SWSS_LOG_ERROR("Outer VLAN is missing for RIF %s",
                    sai_serialize_object_id(rif_oid).c_str());
            return SAI_STATUS_FAILURE;
        }

        vlan_id = attr_vlan->value.u16;
    }

    const std::string ifname = m_ifaceRegistry.resolveHwIfName(attr_backing->value.oid, vlan_id);

    if (ifname.empty() || !m_ifaceRegistry.setRifOid(ifname, rif_oid))
    {
        SWSS_LOG_ERROR("Cannot register backing VPP interface for RIF %s",
                sai_serialize_object_id(rif_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::validateLoopbackAction(
        _In_ int32_t packet_action)
{
    SWSS_LOG_ENTER();

    // Only FORWARD and DROP are meaningful for a hairpin; the VPP dataplane has
    // no trap/copy path for it. Reject anything else instead of silently
    // treating it as forward.
    if (packet_action != SAI_PACKET_ACTION_FORWARD &&
        packet_action != SAI_PACKET_ACTION_DROP)
    {
        SWSS_LOG_ERROR("Unsupported loopback packet action %d", packet_action);
        return SAI_STATUS_NOT_SUPPORTED;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_apply_loopback_action(
        _In_ const std::string& hwif_name,
        _In_ int32_t packet_action)
{
    SWSS_LOG_ENTER();

    CHECK_STATUS(validateLoopbackAction(packet_action));
    bool enabled = false;
    CHECK_STATUS(sonicExtFeatureEnabled("iface-loopback", enabled));
    if (!enabled)
    {
        return packet_action == SAI_PACKET_ACTION_FORWARD ?
            SAI_STATUS_SUCCESS : SAI_STATUS_NOT_SUPPORTED;
    }

    int action = (packet_action == SAI_PACKET_ACTION_DROP) ? 1 : 0;

    int ret = vpp_iface_loopback_set_action(hwif_name.c_str(), action);

    SWSS_LOG_NOTICE("Loopback packet action %s on %s (ret %d)",
                    action ? "drop" : "forward", hwif_name.c_str(), ret);

    return (ret != 0) ? SAI_STATUS_FAILURE : SAI_STATUS_SUCCESS;
}

/*
 * VPP only materialises an interface's IPv6 link-local address inside
 * ip6_link_enable() (src/vnet/ip/ip6_link.c), and the only thing that used to
 * reach it on a BVI, a bond or a sub-interface was the *implicit*
 * ip6_link_enable() that ip6_add_del_interface_address() performs when the
 * first global IPv6 address lands (src/vnet/ip/ip6_forward.c). Leaning on that
 * side effect is not reliable: a RIF that is IPv6 admin-up but carries no
 * global IPv6 address.
 *
 * ip6_link_enable()/ip6_link_disable() are reference counted (ip6_link_t.
 * il_locks), so the reference taken here composes with the address-driven
 * enables and with the hostif-driven one in createHostif(); it is released on
 * RIF remove. VPP reports an already-enabled interface as VALUE_EXIST and a
 * not-enabled one as IP6_NOT_ENABLED, yet still adjusts the lock count in the
 * first case, so both are the no-op they look like and neither is an error.
 */
sai_status_t SwitchVpp::vpp_rif_ip6_enable_disable(
        _In_ const std::string& hwif_name,
        _In_ bool enable)
{
    SWSS_LOG_ENTER();

    const int VPP_API_ERROR_IP6_NOT_ENABLED = -62;
    const int VPP_API_ERROR_VALUE_EXIST = -81;

    if (hwif_name.empty())
    {
        SWSS_LOG_ERROR("Cannot %s IPv6: no VPP interface resolved",
                enable ? "enable" : "disable");
        return SAI_STATUS_FAILURE;
    }

    int ret = sw_interface_ip6_enable_disable(hwif_name.c_str(), enable);

    if (ret == VPP_API_ERROR_VALUE_EXIST || ret == VPP_API_ERROR_IP6_NOT_ENABLED)
    {
        SWSS_LOG_NOTICE("IPv6 already %s on router interface %s",
                enable ? "enabled" : "disabled", hwif_name.c_str());
        return SAI_STATUS_SUCCESS;
    }

    if (ret != 0)
    {
        SWSS_LOG_ERROR("Failed to %s IPv6 on router interface %s (%d)",
                enable ? "enable" : "disable", hwif_name.c_str(), ret);
        return SAI_STATUS_FAILURE;
    }

    SWSS_LOG_NOTICE("IPv6 %s on router interface %s",
            enable ? "enabled" : "disabled", hwif_name.c_str());

    return SAI_STATUS_SUCCESS;
}

bool SwitchVpp::vpp_ospf_rif_table(
        _In_ sai_object_id_t rif_oid,
        _Out_ uint32_t &table_id)
{
    SWSS_LOG_ENTER();

    sai_attribute_t vr{};
    vr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
    if (get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_oid, 1, &vr) != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("No virtual router stored for RIF %s",
                sai_serialize_object_id(rif_oid).c_str());
        return false;
    }

    auto table = vrf_objMap.find(vr.value.oid);
    if (table == vrf_objMap.end() || table->second == nullptr)
    {
        SWSS_LOG_ERROR("No VPP table mapping for VRF(%s) of RIF %s",
                sai_serialize_object_id(vr.value.oid).c_str(),
                sai_serialize_object_id(rif_oid).c_str());
        return false;
    }

    table_id = table->second->m_vrf_id;
    return true;
}

sai_status_t SwitchVpp::vpp_create_ospf_rif_routes(
        _In_ const std::string &hwif,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    if (!m_ospf4_trap_active && !m_ospf6_trap_active)
    {
        return SAI_STATUS_SUCCESS;
    }

    auto vr = sai_metadata_get_attr_by_id(
            SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID, attr_count, attr_list);
    if (vr == nullptr)
    {
        SWSS_LOG_ERROR("No virtual router supplied for OSPF routes on %s", hwif.c_str());
        return SAI_STATUS_FAILURE;
    }

    auto table = vrf_objMap.find(vr->value.oid);
    if (table == vrf_objMap.end() || table->second == nullptr)
    {
        SWSS_LOG_ERROR("No VPP table mapping for VRF(%s) on %s",
                sai_serialize_object_id(vr->value.oid).c_str(), hwif.c_str());
        return SAI_STATUS_FAILURE;
    }
    const uint32_t table_id = table->second->m_vrf_id;
    auto &txn = VppTransaction::current();

    for (bool is_ipv6 : {false, true})
    {
        bool trap_active = is_ipv6 ? m_ospf6_trap_active : m_ospf4_trap_active;
        auto admin = sai_metadata_get_attr_by_id(
                is_ipv6 ? SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE :
                          SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE,
                attr_count, attr_list);
        bool admin_up = admin == nullptr || admin->value.booldata;

        if (!trap_active || !admin_up)
        {
            continue;
        }

        CHECK_STATUS(vpp_set_ospf_rif_state(hwif, table_id, is_ipv6, true));
        txn.onRollback(std::string(is_ipv6 ? "OSPFv3 routes on " : "OSPFv2 routes on ") + hwif,
                [this, hwif, table_id, is_ipv6]()
                {
                    return vpp_set_ospf_rif_state(
                            hwif, table_id, is_ipv6, false);
                });
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_remove_ospf_rif_routes(
        _In_ const std::string &hwif)
{
    SWSS_LOG_ENTER();

    // A previous failed activation can leave dirty state without a confirmed
    // owner. Repair it while this interface still exists; otherwise owner-only
    // lookup below would skip it and interface deletion could strand the path.
    CHECK_STATUS(vpp_reconcile_ospf_pending_state(false));
    CHECK_STATUS(vpp_reconcile_ospf_pending_state(true));

    /*
     * A failed SAI remove leaves the RIF in the object store, so its OSPF
     * paths must come back as well. Use a nested transaction savepoint: a
     * failure in this helper rolls back only the paths removed here, while a
     * later failure in the surrounding RIF teardown can still replay the same
     * undo entries from the public request's transaction.
     */
    TxnScope scope;
    auto &txn = scope.txn();

    auto ownerTable = [&hwif](const auto &owners, uint32_t &table_id) {
        bool found = false;
        for (const auto &table : owners)
        {
            if (table.second.count(hwif) == 0)
            {
                continue;
            }
            if (found)
            {
                return -1;
            }
            table_id = table.first;
            found = true;
        }
        return found ? 1 : 0;
    };

    uint32_t table4 = 0;
    uint32_t table6 = 0;
    int state4 = ownerTable(m_ospf4_mroute_ifaces, table4);
    int state6 = ownerTable(m_ospf6_mroute_ifaces, table6);

    if (state4 < 0 || state6 < 0)
    {
        SWSS_LOG_ERROR("OSPF route owner %s is recorded in conflicting tables",
                hwif.c_str());
        return SAI_STATUS_FAILURE;
    }
    bool had4 = state4 > 0;
    bool had6 = state6 > 0;

    if (had4)
    {
        CHECK_STATUS(vpp_set_ospf_rif_state(hwif, table4, false, false));
        txn.onRollback("OSPFv2 routes on " + hwif,
                [this, hwif, table4]()
                {
                    return vpp_set_ospf_rif_state(
                            hwif, table4, false, true);
                });
    }

    if (had6)
    {
        CHECK_STATUS(vpp_set_ospf_rif_state(hwif, table6, true, false));
        txn.onRollback("OSPFv3 routes on " + hwif,
                [this, hwif, table6]()
                {
                    return vpp_set_ospf_rif_state(
                            hwif, table6, true, true);
                });
    }

    scope.commit();
    return SAI_STATUS_SUCCESS;
}

void SwitchVpp::vpp_invalidate_ospf_rif_owners(
        _In_ const std::string &hwif,
        _In_ uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    auto invalidate = [this, &hwif](OspfMrouteOwners &owners,
            OspfDirtyGroups &dirty, OspfPendingAcceptGroups &pending_accept,
            OspfPendingLocalGroups &pending_local,
            uint32_t deleted_sw_if_index,
            bool is_ipv6)
    {
        std::set<uint32_t> affected_tables;

        for (auto table = owners.begin(); table != owners.end();)
        {
            const bool erased = table->second.erase(hwif) != 0;

            if (erased)
            {
                affected_tables.insert(table->first);
            }

            if (table->second.empty())
            {
                table = owners.erase(table);
            }
            else
            {
                ++table;
            }
        }

        for (auto entry = dirty.begin(); entry != dirty.end();)
        {
            if (entry->first.second == hwif)
            {
                affected_tables.insert(entry->first.first);
                entry = dirty.erase(entry);
            }
            else
            {
                ++entry;
            }
        }

        if (deleted_sw_if_index == ~0u && !affected_tables.empty())
        {
            SWSS_LOG_WARN("Cannot clean OSPFv%d Accept paths for deleted %s: "
                    "sw_if_index lookup failed",
                    is_ipv6 ? 3 : 2, hwif.c_str());
        }

        for (uint32_t table_id : affected_tables)
        {
            if (deleted_sw_if_index != ~0u)
            {
                pending_accept[{table_id, deleted_sw_if_index}].insert(0);
                pending_accept[{table_id, deleted_sw_if_index}].insert(1);
            }

            if (owners.count(table_id) == 0)
            {
                pending_local[table_id].insert(0);
                pending_local[table_id].insert(1);
            }
        }

        const sai_status_t accept_status =
            vpp_cleanup_ospf_pending_accept_paths(is_ipv6);
        const sai_status_t local_status =
            vpp_cleanup_ospf_pending_local_paths(is_ipv6);

        if (accept_status != SAI_STATUS_SUCCESS ||
                local_status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Deferred OSPFv%d path cleanup after deleting %s "
                    "(sw_if_index %u)",
                    is_ipv6 ? 3 : 2, hwif.c_str(), deleted_sw_if_index);
        }
    };

    invalidate(m_ospf4_mroute_ifaces, m_ospf4_dirty_groups,
            m_ospf4_pending_accept_groups, m_ospf4_pending_local_groups,
            sw_if_index, false);
    invalidate(m_ospf6_mroute_ifaces, m_ospf6_dirty_groups,
            m_ospf6_pending_accept_groups, m_ospf6_pending_local_groups,
            sw_if_index, true);
}

sai_status_t SwitchVpp::vpp_create_router_interface(
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list,
        _Inout_ RifCreateState& state)
{
    SWSS_LOG_ENTER();

    auto& txn = VppTransaction::current();

    auto attr_loopback = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_LOOPBACK_PACKET_ACTION, attr_count, attr_list);
    if (attr_loopback != nullptr)
    {
        CHECK_STATUS(validateLoopbackAction(attr_loopback->value.s32));
    }

    auto attr_type = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_TYPE, attr_count, attr_list);

    if (attr_type == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_TYPE was not passed");

        return SAI_STATUS_FAILURE;
    }

    /*
     * SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE defaults to true, so an absent
     * attribute means the RIF is IPv6 admin-up and VPP has to hold a link-local
     * for it.
     */
    auto attr_v6_state = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE, attr_count, attr_list);
    const bool want_ip6 = (attr_v6_state == NULL) || attr_v6_state->value.booldata;

    if (attr_type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_VLAN)
    {
        SWSS_LOG_NOTICE("Invoking BVI interface create for attr type %d", attr_type->value.s32);

        CHECK_STATUS(vpp_create_bvi_interface(attr_count, attr_list, state));

        // The BVI MAC is programmed by create_bvi_interface() above, so the
        // link-local VPP derives here already matches the kernel's Vlan<N>.
        // If a later step fails, the lock goes away with the BVI.
        if (want_ip6 && !state.hwif.empty())
        {
            CHECK_STATUS(vpp_rif_ip6_enable_disable(state.hwif, true));
        }

        return SAI_STATUS_SUCCESS;
    }
    if (attr_type->value.s32 != SAI_ROUTER_INTERFACE_TYPE_SUB_PORT &&
        attr_type->value.s32 != SAI_ROUTER_INTERFACE_TYPE_PORT)
    {
        SWSS_LOG_NOTICE("Skipping router interface create for attr type %d", attr_type->value.s32);

        return SAI_STATUS_SUCCESS;
    }

    auto attr_obj_id = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_PORT_ID, attr_count, attr_list);

    if (attr_obj_id == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_PORT_ID was not passed");

        return SAI_STATUS_SUCCESS;
    }

    sai_object_id_t obj_id = attr_obj_id->value.oid;

    sai_object_type_t ot = objectTypeQuery(obj_id);

    if (ot == SAI_OBJECT_TYPE_VLAN)
    {
        SWSS_LOG_DEBUG("Skipping tap creation for hostif with object type VLAN");
        return SAI_STATUS_SUCCESS;
    }

    if (ot != SAI_OBJECT_TYPE_PORT && ot != SAI_OBJECT_TYPE_LAG)
    {
        SWSS_LOG_ERROR("SAI_ROUTER_INTERFACE_ATTR_PORT_ID=%s expected to be PORT or LAG but is: %s",
                sai_serialize_object_id(obj_id).c_str(),
                sai_serialize_object_type(ot).c_str());

        return SAI_STATUS_FAILURE;
    }
    auto attr_vlan_id = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID, attr_count, attr_list);

    uint16_t vlan_id = 0;
    if (attr_vlan_id == NULL) {
        if (attr_type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
        {
            SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID was not passed");

            return SAI_STATUS_FAILURE;
        }
    } else {
        vlan_id = attr_vlan_id->value.u16;
    }

    /*
     * Three names are needed below and each has exactly one source:
     *   osif_name   SONiC netdev, for `ip link` / VRF enslavement lookups;
     *               uses the existing short or long spelling for a sub-port
     *   parent_hwif VPP interface, for the VPP API calls
     *   tap_name    linux-cp tap, only for the SUB_PORT LCP pair
     * They differ for a LAG (PortChannel<id> / BondEthernet<id> / be<id>) and
     * coincide for a physical port.
     */
    std::string osif_name = m_ifaceRegistry.resolveOsIf(obj_id);

    if (osif_name.empty())
    {
        SWSS_LOG_ERROR("host interface for port id %s not found", sai_serialize_object_id(obj_id).c_str());
        return SAI_STATUS_FAILURE;
    }

    std::string parent_hwif = m_ifaceRegistry.resolveHwIfName(obj_id, 0);

    if (parent_hwif.empty())
    {
        SWSS_LOG_ERROR("No VPP interface found for %s", sai_serialize_object_id(obj_id).c_str());
        return SAI_STATUS_FAILURE;
    }

    state.hwif = parent_hwif;

    if (attr_type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
    {
        const std::string suffix = "." + std::to_string(vlan_id);
        const std::string short_osif = VppSubInterface::osIfFor(osif_name, vlan_id);
        osif_name += suffix;

        // Both PortChannel<N>.<vlan> and Po<N>.<vlan> are valid SONiC names.
        if (ot == SAI_OBJECT_TYPE_LAG)
        {
            std::string output;
            if (exec(std::string(IP_CMD) + " link show dev " + osif_name, output) != 0)
            {
                SWSS_LOG_DEBUG("Sub-interface %s not found; checking %s",
                        osif_name.c_str(), short_osif.c_str());
                osif_name = short_osif;
            }
        }

        /*
         * For a port-channel sub-port the LCP host tap must be be<id>.<vlan>
         * (a VLAN netdev on the be<id> bond tap), NOT Po<id>.<vlan>:
         * that name collides with the kernel 8021q netdev owned by the Linux
         * bond/team stack. linux-cp-punt-xc lands on be<id>.<vlan> and the
         * sonic_ext aggr-tap-redirect steers the punted copy to the
         * originating member tap (SONiC PR #2440 §5.3). For a plain port the
         * tap name is the SONiC name, so this is just Ethernet<n>.<vlan>.
         */
        std::string tap_name = m_ifaceRegistry.resolveTapName(obj_id);

        if (tap_name.empty())
        {
            SWSS_LOG_ERROR("host tap for port/lag id %s not found",
                    sai_serialize_object_id(obj_id).c_str());
            return SAI_STATUS_FAILURE;
        }

        const std::string subif_tap = tap_name + suffix;
        const std::string sub_hwif = parent_hwif + suffix;

        state.hwif = sub_hwif;

        if (create_sub_interface(parent_hwif.c_str(), vlan_id, vlan_id) != 0)
        {
            SWSS_LOG_ERROR("Failed to create RIF sub-interface %s", state.hwif.c_str());
            return SAI_STATUS_FAILURE;
        }
        state.interface_created = true;

        txn.onRollback("sub-interface " + sub_hwif, [this, parent_hwif, vlan_id, sub_hwif]()
                {
                    const uint32_t sw_if_index =
                        vpp_get_swif_idx_by_name(sub_hwif.c_str());
                    int ret = delete_sub_interface(parent_hwif.c_str(), vlan_id);

                    // a deferred admin up is only dropped with the interface
                    if (ret == 0)
                    {
                        vpp_invalidate_ospf_rif_owners(sub_hwif, sw_if_index);
                        m_ifaceRegistry.remove(sub_hwif);
                        m_sub_if_admin_up_pending.erase(sub_hwif);
                    }

                    int refresh = refresh_interfaces_list();

                    return ret != 0 ? ret : refresh;
                });

        /*
         * lcp-auto-subint is disabled in VPP startup config (vlan-bvi HLD §3.6),
         * so the VPP sub-interface does NOT get an automatic linux-cp pair.
         * Explicitly create the LCP pair binding <parent>.<vlan_id> (VPP side)
         * to its host tap (Ethernet<n>.<vlan> for a port, be<id>.<vlan> for a
         * port-channel). Without this the sub-interface will not show up in
         * `vppctl show lcp` and host punt will not work for the SUB_PORT RIF.
         */
        if (txn.run("LCP pair " + sub_hwif,
                    [&]() { return configure_lcp_interface(sub_hwif.c_str(), subif_tap.c_str(), true); },
                    [sub_hwif, subif_tap]()
                    {
                        return configure_lcp_interface(sub_hwif.c_str(), subif_tap.c_str(), false);
                    }) != 0)
        {
            SWSS_LOG_ERROR("Failed to create LCP pair for %s", sub_hwif.c_str());
            return SAI_STATUS_FAILURE;
        }

        {
            auto parent_rec = m_ifaceRegistry.findByHwif(parent_hwif);

            if (parent_rec)
            {
                auto sub_rec = m_ifaceRegistry.addSubInterface(parent_rec, vlan_id,
                        static_cast<uint16_t>(vlan_id), osif_name);

                if (sub_rec)
                {
                    /*
                     * For a bond parent this is "be<id>.<vlan>", which is NOT
                     * the SONiC sub-interface name -- the tap has to
                     * be recorded, it cannot be derived from the SONiC name.
                     */
                    m_ifaceRegistry.setTapName(sub_hwif, subif_tap);
                }
            }
        }

        /*
         * lcp-auto-subint is disabled and linux-cp lcp-sync is off, so nothing
         * brings the freshly created kernel sub-interface host netdev UP: it is
         * created admin-down and stays down. A down host netdev drops the
         * for-us punt (the kernel never processes it / generates no reply), so
         * SUB_PORT datapath silently breaks. Explicitly bring the host tap UP
         * here (SAI-driven, consistent with the no-lcp-sync design).
         */
        if (vs_set_dev_admin_up(subif_tap.c_str(), true) < 0)
        {
            SWSS_LOG_ERROR("Failed to bring host sub-interface %s admin up; "
                           "for-us traffic punted to this SUB_PORT RIF will be dropped",
                           subif_tap.c_str());
        }

        /* Get new list of physical interfaces from VS */
        refresh_interfaces_list();

    }

    sai_object_id_t vrf_obj_id = 0;

    auto attr_vrf_id = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID, attr_count, attr_list);

    if (attr_vrf_id == NULL)
    {
        SWSS_LOG_NOTICE("attr SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID was not passed");
    } else {
        vrf_obj_id = attr_vrf_id->value.oid;
        SWSS_LOG_NOTICE("attr SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID %s is passed",
                        sai_serialize_object_id(vrf_obj_id).c_str());
    }

    CHECK_STATUS(vpp_router_interface_set_vrf(vrf_obj_id, parent_hwif.c_str(), vlan_id, osif_name.c_str(), &state));
    auto attr_type_mtu = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_MTU, attr_count, attr_list);
    auto attr_type_mpls = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_ADMIN_MPLS_STATE, attr_count, attr_list);
    auto attr_type_v4 = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE, attr_count, attr_list);
    auto attr_type_v6 = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE, attr_count, attr_list);
    const bool program_interface = is_ip_nbr_active();

    // Settings changed on an interface this CREATE did not make are restored
    // on failure; a new interface is deleted instead, so it needs no snapshot.
    const bool restore = !state.interface_created;
    const std::string hwif = state.hwif;
    vpp_interface_state_t previous_state{};
    bool previous_mpls = false;

    if (restore &&
        (attr_type_mpls || (program_interface && (attr_type_mtu || attr_type_v4 || attr_type_v6))))
    {
        if (get_interface_state(hwif.c_str(), &previous_state) != 0 ||
            (attr_type_mpls && get_interface_mpls_enabled(hwif.c_str(), &previous_mpls) != 0))
        {
            SWSS_LOG_ERROR("Failed to snapshot interface settings for %s", hwif.c_str());
            return SAI_STATUS_FAILURE;
        }
    }

    if (attr_type_mtu && program_interface)
    {
        if (sw_interface_set_mtu(hwif.c_str(), attr_type_mtu->value.u32) != 0)
        {
            SWSS_LOG_ERROR("Failed to set RIF MTU for %s", hwif.c_str());
            return SAI_STATUS_FAILURE;
        }
        if (restore)
        {
            txn.onRollback("MTU of " + hwif, [hwif, previous_state]()
                    {
                        return sw_interface_set_mtu_all(hwif.c_str(), previous_state.mtu);
                    });
        }
    }

    // VPP counts MPLS enable references; matching state must not change that count.
    if (attr_type_mpls != NULL && attr_type_mpls->value.booldata != previous_mpls)
    {
        std::string mpls_hwif_name = m_ifaceRegistry.resolveHwIfName(obj_id, vlan_id);

        if (!mpls_hwif_name.empty())
        {
            CHECK_STATUS(ensureMplsTable());
            int mpls_ret = sw_interface_set_mpls_enable(mpls_hwif_name.c_str(), attr_type_mpls->value.booldata);
            if (mpls_ret != 0)
            {
                SWSS_LOG_ERROR("Failed to %s MPLS on router interface %s: %d",
                               attr_type_mpls->value.booldata ? "enable" : "disable",
                               mpls_hwif_name.c_str(), mpls_ret);
                return SAI_STATUS_FAILURE;
            }
            if (restore)
            {
                txn.onRollback("MPLS state of " + hwif, [hwif, previous_mpls]()
                        {
                            return sw_interface_set_mpls_enable(hwif.c_str(), previous_mpls);
                        });
            }
            bool mpls_enabled = false;
            if (get_interface_mpls_enabled(mpls_hwif_name.c_str(), &mpls_enabled) != 0)
            {
                SWSS_LOG_ERROR("Failed to verify MPLS state on router interface %s",
                               mpls_hwif_name.c_str());
                return SAI_STATUS_FAILURE;
            }
            if (mpls_enabled != attr_type_mpls->value.booldata)
            {
                SWSS_LOG_ERROR("MPLS state on %s remains %s after requesting %s",
                               mpls_hwif_name.c_str(), mpls_enabled ? "enabled" : "disabled",
                               attr_type_mpls->value.booldata ? "enable" : "disable");
                return SAI_STATUS_FAILURE;
            }
            SWSS_LOG_NOTICE("MPLS %s on router interface %s",
                            attr_type_mpls->value.booldata ? "enabled" : "disabled",
                            mpls_hwif_name.c_str());
        }
    }

    if (attr_loopback != NULL)
    {
        std::string loopback_hwif = m_ifaceRegistry.resolveHwIfName(obj_id, vlan_id);

        if (loopback_hwif.empty())
        {
            SWSS_LOG_ERROR("Cannot program RIF loopback packet action on %s: no VPP interface resolved",
                           sai_serialize_object_id(obj_id).c_str());
            return SAI_STATUS_FAILURE;
        }

        CHECK_STATUS(vpp_apply_loopback_action(loopback_hwif, attr_loopback->value.s32));
        if (restore)
        {
            txn.onRollback("loopback action of " + hwif, [hwif]()
                    {
                        return vpp_apply_loopback_action(hwif, SAI_PACKET_ACTION_FORWARD);
                    });
        }
    }

    /*
     * Enable IPv6 explicitly, and make sure the MAC is right before doing so:
     * ip6_link_enable() derives the EUI-64 link-local once, on the first lock,
     * and never recomputes it. For a bond that is a real ordering hazard -
     * create_bond_interface() asks VPP for use_custom_mac=0, so
     * BondEthernet<N> only inherits a MAC once its first member is enslaved,
     * which can happen after this RIF is created. Program the RIF source MAC
     * (the switch MAC, as orchagent sends it) onto the bond first so the
     * link-local matches the kernel's PortChannel<N>. A physical port already
     * had its MAC set by createHostif() before that enabled IPv6 on it.
     *
     * A sub-interface has no MAC of its own - vnet_get_sup_sw_interface()
     * resolves it to the parent - so a SUB_PORT RIF leaves the bond MAC alone:
     * writing it would also change the MAC of the bond and of every sibling
     * sub-interface.
     */
    if (want_ip6 && ot == SAI_OBJECT_TYPE_LAG &&
        attr_type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_PORT)
    {
        sai_mac_t rif_mac;

        auto attr_mac = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS,
                attr_count, attr_list);

        if (attr_mac != NULL)
        {
            memcpy(rif_mac, attr_mac->value.mac, sizeof(sai_mac_t));
        }
        else
        {
            sai_attribute_t sw_attr;
            memset(&sw_attr, 0, sizeof(sw_attr));
            sw_attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;

            CHECK_STATUS(get(SAI_OBJECT_TYPE_SWITCH, m_switch_id, 1, &sw_attr));
            memcpy(rif_mac, sw_attr.value.mac, sizeof(sai_mac_t));
        }

        if (sw_interface_set_mac(parent_hwif.c_str(), rif_mac) != 0)
        {
            SWSS_LOG_ERROR("Failed to set MAC %s on %s",
                    sai_serialize_mac(rif_mac).c_str(), parent_hwif.c_str());
            return SAI_STATUS_FAILURE;
        }
    }

    if (want_ip6)
    {
        CHECK_STATUS(vpp_rif_ip6_enable_disable(hwif, true));
        if (restore)
        {
            // through the wrapper, so an interface something else already
            // dropped the last lock on is not reported as a rollback failure
            txn.onRollback("IPv6 reference on " + hwif, [this, hwif]()
                    {
                        return vpp_rif_ip6_enable_disable(hwif, false);
                    });
        }

        // the route's bookkeeping outlives the interface, so it is undone even
        // for an interface this CREATE made
        if (m_dhcp6_trap_active &&
            txn.run("dhcpv6 mroute on " + hwif,
                    [&]() { return vpp_dhcp6_mroute(hwif.c_str(), true); },
                    [this, hwif]() { return vpp_dhcp6_mroute(hwif.c_str(), false); }) != 0)
        {
            return SAI_STATUS_FAILURE;
        }
    }

    bool v4_is_up = false, v6_is_up = false;

    if (attr_type_v4 != NULL)
    {
        v4_is_up = attr_type_v4->value.booldata;
    }
    if (attr_type_v6 != NULL)
    {
        v6_is_up = attr_type_v6->value.booldata;
    }

    if (attr_type_v4 != NULL || attr_type_v6 != NULL)
    {
        if (restore && program_interface)
        {
            const bool previous_admin_up = previous_state.admin_up;

            if (txn.run("admin state of " + hwif,
                        [&]() { return interface_set_state(hwif.c_str(), v4_is_up || v6_is_up); },
                        [hwif, previous_admin_up]()
                        {
                            return interface_set_state(hwif.c_str(), previous_admin_up);
                        }) != 0)
            {
                SWSS_LOG_ERROR("Failed to set RIF admin state for %s", hwif.c_str());
                return SAI_STATUS_FAILURE;
            }
            // Replay child requests only after this parent CREATE commits.
            state.resync_children = v4_is_up || v6_is_up;
            return SAI_STATUS_SUCCESS;
        }
        return vpp_set_interface_state(obj_id, vlan_id, (v4_is_up || v6_is_up));
    } else {
        return SAI_STATUS_SUCCESS;
    }
}

sai_status_t SwitchVpp::vpp_update_router_interface(
        _In_ sai_object_id_t object_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    int32_t rif_type;

    attr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    sai_status_t status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, object_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_TYPE was not passed");

        return SAI_STATUS_FAILURE;
    }
    rif_type = attr.value.s32;

    if (rif_type == SAI_ROUTER_INTERFACE_TYPE_VLAN)
    {
        return vpp_update_bvi_interface(object_id, attr_count, attr_list);
    }

    attr.id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
    status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, object_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_PORT_ID was not passed");

        return SAI_STATUS_FAILURE;
    }

    sai_object_id_t obj_id = attr.value.oid;

    sai_object_type_t ot = objectTypeQuery(obj_id);

    if (ot == SAI_OBJECT_TYPE_VLAN)
    {
        SWSS_LOG_DEBUG("Skipping tap creation for hostif with object type VLAN");
        return SAI_STATUS_SUCCESS;
    }

    if (ot != SAI_OBJECT_TYPE_PORT && ot != SAI_OBJECT_TYPE_LAG)
    {
        SWSS_LOG_ERROR("SAI_ROUTER_INTERFACE_ATTR_PORT_ID=%s expected to be PORT or LAG but is: %s",
                sai_serialize_object_id(obj_id).c_str(),
                sai_serialize_object_type(ot).c_str());

        return SAI_STATUS_FAILURE;
    }

    uint16_t vlan_id = 0;

    if (rif_type == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
    {
        attr.id = SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID;
        status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, object_id, 1, &attr);

        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID was not passed");

            return SAI_STATUS_FAILURE;
        }

        vlan_id = attr.value.u16;
    }

    auto attr_type_mtu = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_MTU, attr_count, attr_list);

    if (attr_type_mtu != NULL)
    {
        vpp_set_interface_mtu(obj_id, vlan_id, attr_type_mtu->value.u32);
    }

    auto attr_type_mpls = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_ADMIN_MPLS_STATE, attr_count, attr_list);

    if (attr_type_mpls != NULL)
    {
        std::string mpls_hwif_name = m_ifaceRegistry.resolveHwIfName(obj_id, vlan_id);

        if (!mpls_hwif_name.empty())
        {
            CHECK_STATUS(ensureMplsTable());
            int mpls_ret = sw_interface_set_mpls_enable(mpls_hwif_name.c_str(), attr_type_mpls->value.booldata);
            if (mpls_ret != 0)
            {
                SWSS_LOG_ERROR("Failed to %s MPLS on router interface %s: %d",
                               attr_type_mpls->value.booldata ? "enable" : "disable",
                               mpls_hwif_name.c_str(), mpls_ret);
                return SAI_STATUS_FAILURE;
            }
            SWSS_LOG_NOTICE("MPLS %s on router interface %s",
                            attr_type_mpls->value.booldata ? "enabled" : "disabled",
                            mpls_hwif_name.c_str());
        }
    }

    auto attr_loopback = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_LOOPBACK_PACKET_ACTION, attr_count, attr_list);

    if (attr_loopback != NULL)
    {
        std::string loopback_hwif = m_ifaceRegistry.resolveHwIfName(obj_id, vlan_id);

        if (loopback_hwif.empty())
        {
            SWSS_LOG_ERROR("Cannot program RIF loopback packet action on %s: no VPP interface resolved",
                           sai_serialize_object_id(object_id).c_str());
            return SAI_STATUS_FAILURE;
        }

        CHECK_STATUS(vpp_apply_loopback_action(loopback_hwif, attr_loopback->value.s32));

        // SwitchVpp::set() returns straight from vpp_update_router_interface()
        // for a RIF, bypassing the generic object-store write, so persist the
        // applied attribute here or a later get() would not see it.
        set_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE,
                     sai_serialize_object_id(object_id), attr_loopback);
    }

    auto storedAdminState = [this, object_id](sai_attr_id_t id) {
        sai_attribute_t stored{};
        stored.id = id;
        return get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, object_id, 1, &stored) !=
            SAI_STATUS_SUCCESS || stored.value.booldata;
    };

    bool previous_v4 = storedAdminState(SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE);
    bool previous_v6 = storedAdminState(SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE);
    bool v4_is_up = previous_v4;
    bool v6_is_up = previous_v6;

    auto attr_type_v4 = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE, attr_count, attr_list);

    if (attr_type_v4 != NULL)
    {
        v4_is_up = attr_type_v4->value.booldata;
    }
    auto attr_type_v6 = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE, attr_count, attr_list);

    if (attr_type_v6 != NULL)
    {
        v6_is_up = attr_type_v6->value.booldata;
    }

    if (attr_type_v4 != NULL || attr_type_v6 != NULL)
    {
        std::string hwif;
        bool v6_changed = attr_type_v6 != NULL && previous_v6 != v6_is_up;
        bool v6_programmed = false;
        bool ospf4_changed = attr_type_v4 != NULL && previous_v4 != v4_is_up &&
            m_ospf4_trap_active;
        bool ospf6_changed = attr_type_v6 != NULL && previous_v6 != v6_is_up &&
            m_ospf6_trap_active;
        bool ospf4_programmed = false;
        bool ospf6_programmed = false;
        uint32_t ospf_table = 0;

        if (attr_type_v6 != NULL || ospf4_changed || ospf6_changed)
        {
            hwif = m_ifaceRegistry.resolveHwIfName(obj_id, vlan_id);
            if (hwif.empty())
            {
                return SAI_STATUS_FAILURE;
            }
        }

        if ((ospf4_changed || ospf6_changed) &&
                !vpp_ospf_rif_table(object_id, ospf_table))
        {
            return SAI_STATUS_FAILURE;
        }

        auto restoreV6Programming = [&]() {
            if (v6_programmed)
            {
                if (vpp_rif_ip6_enable_disable(hwif, previous_v6) != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("Failed to restore IPv6 ownership on %s", hwif.c_str());
                }
                if (vpp_dhcp6_mroute(hwif.c_str(),
                        previous_v6 && m_dhcp6_trap_active) != 0)
                {
                    SWSS_LOG_ERROR("Failed to restore DHCPv6 receive state on %s", hwif.c_str());
                }
            }
        };

        auto restoreOspfProgramming = [&]() {
            if (ospf6_programmed && vpp_set_ospf_rif_state(
                    hwif, ospf_table, true, previous_v6) != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to restore OSPFv3 receive state on %s", hwif.c_str());
            }
            if (ospf4_programmed && vpp_set_ospf_rif_state(
                    hwif, ospf_table, false, previous_v4) != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to restore OSPFv2 receive state on %s", hwif.c_str());
            }
        };

        if (attr_type_v6 != NULL)
        {
            if (v6_changed && v6_is_up)
            {
                /* A LAG RIF created IPv6-admin-down did not initialize the
                 * bond MAC on CREATE. Do it before taking the first IPv6 lock:
                 * VPP derives the link-local address once and will not rebuild
                 * it after a later MAC change. SUB_PORT RIFs deliberately do
                 * not rewrite their shared parent bond. */
                if (ot == SAI_OBJECT_TYPE_LAG &&
                        rif_type == SAI_ROUTER_INTERFACE_TYPE_PORT)
                {
                    sai_attribute_t mac{};
                    mac.id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
                    if (get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, object_id, 1, &mac) !=
                            SAI_STATUS_SUCCESS)
                    {
                        mac.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
                        CHECK_STATUS(get(SAI_OBJECT_TYPE_SWITCH, m_switch_id, 1, &mac));
                    }

                    if (sw_interface_set_mac(hwif.c_str(), mac.value.mac) != 0)
                    {
                        SWSS_LOG_ERROR("Failed to set MAC %s on %s before enabling IPv6",
                                sai_serialize_mac(mac.value.mac).c_str(), hwif.c_str());
                        return SAI_STATUS_FAILURE;
                    }
                }

                CHECK_STATUS(vpp_rif_ip6_enable_disable(hwif, true));
                v6_programmed = true;
            }

            if (vpp_dhcp6_mroute(hwif.c_str(), v6_is_up && m_dhcp6_trap_active) != 0)
            {
                if (v6_programmed &&
                        vpp_rif_ip6_enable_disable(hwif, false) != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("Failed to restore IPv6 ownership on %s", hwif.c_str());
                }
                return SAI_STATUS_FAILURE;
            }

            if (v6_changed && !v6_is_up)
            {
                if (vpp_rif_ip6_enable_disable(hwif, false) != SAI_STATUS_SUCCESS)
                {
                    if (previous_v6 && m_dhcp6_trap_active &&
                            vpp_dhcp6_mroute(hwif.c_str(), true) != 0)
                    {
                        SWSS_LOG_ERROR("Failed to restore DHCPv6 receive state on %s", hwif.c_str());
                    }
                    return SAI_STATUS_FAILURE;
                }
                v6_programmed = true;
            }
        }

        if (ospf4_changed)
        {
            if (vpp_set_ospf_rif_state(
                    hwif, ospf_table, false, v4_is_up) != SAI_STATUS_SUCCESS)
            {
                restoreV6Programming();
                return SAI_STATUS_FAILURE;
            }
            ospf4_programmed = true;
        }

        if (ospf6_changed)
        {
            if (vpp_set_ospf_rif_state(
                    hwif, ospf_table, true, v6_is_up) != SAI_STATUS_SUCCESS)
            {
                restoreOspfProgramming();
                restoreV6Programming();
                return SAI_STATUS_FAILURE;
            }
            ospf6_programmed = true;
        }

        sai_status_t admin_status = vpp_set_interface_state(obj_id, vlan_id, (v4_is_up || v6_is_up));

        if (admin_status != SAI_STATUS_SUCCESS)
        {
            restoreOspfProgramming();
            restoreV6Programming();
            return admin_status;
        }

        auto restoreProgramming = [&]() {
            vpp_set_interface_state(obj_id, vlan_id, previous_v4 || previous_v6);
            restoreOspfProgramming();
            restoreV6Programming();
        };

        const std::string sid = sai_serialize_object_id(object_id);
        bool v4_persisted = false;

        if (attr_type_v4 != NULL)
        {
            sai_status_t persist_status = set_internal(
                    SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, attr_type_v4);
            if (persist_status != SAI_STATUS_SUCCESS)
            {
                restoreProgramming();
                return persist_status;
            }
            v4_persisted = true;
        }

        if (attr_type_v6 != NULL)
        {
            sai_status_t persist_status = set_internal(
                    SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, attr_type_v6);
            if (persist_status != SAI_STATUS_SUCCESS)
            {
                if (v4_persisted)
                {
                    sai_attribute_t previous_attr{};
                    previous_attr.id = SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE;
                    previous_attr.value.booldata = previous_v4;
                    set_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, &previous_attr);
                }
                restoreProgramming();
                return persist_status;
            }
        }

        return SAI_STATUS_SUCCESS;
    } else {
        return SAI_STATUS_SUCCESS;
    }
}

sai_status_t SwitchVpp::vpp_remove_router_interface(sai_object_id_t rif_id)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    int32_t rif_type;

    attr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    sai_status_t status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_TYPE was not passed");

        return SAI_STATUS_FAILURE;
    }
    if (attr.value.s32 == SAI_ROUTER_INTERFACE_TYPE_VLAN)
    {
        SWSS_LOG_NOTICE("Invoking BVI interface create for attr type %d", attr.value.s32);
        return vpp_delete_bvi_interface(rif_id);
    }
    rif_type = attr.value.s32;

    if (rif_type != SAI_ROUTER_INTERFACE_TYPE_SUB_PORT &&
        rif_type != SAI_ROUTER_INTERFACE_TYPE_PORT)
    {
        SWSS_LOG_NOTICE("Skipping router interface remove for attr type %d", rif_type);

        return SAI_STATUS_SUCCESS;
    }

    attr.id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
    status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_PORT_ID was not passed");

        return SAI_STATUS_FAILURE;
    }

    sai_object_id_t obj_id = attr.value.oid;

    sai_object_type_t ot = objectTypeQuery(obj_id);

    if (ot == SAI_OBJECT_TYPE_VLAN)
    {
        SWSS_LOG_DEBUG("Skipping tap creation for hostif with object type VLAN");
        return SAI_STATUS_SUCCESS;
    }

    if (ot != SAI_OBJECT_TYPE_PORT && ot != SAI_OBJECT_TYPE_LAG)
    {
        SWSS_LOG_ERROR("SAI_ROUTER_INTERFACE_ATTR_PORT_ID=%s expected to be PORT or LAG but is: %s",
                sai_serialize_object_id(obj_id).c_str(),
                sai_serialize_object_type(ot).c_str());

        return SAI_STATUS_FAILURE;
    }

    std::string hwif_name = m_ifaceRegistry.resolveHwIfName(obj_id, 0);

    if (hwif_name.empty())
    {
        /*
         * Nothing further can be torn down without the hwif name, but a remove
         * must stay idempotent: if the VPP side is already gone (or was never
         * brought up) the RIF delete still has to succeed, otherwise the
         * orchagent retries forever on an object that cannot come back.
         */
        SWSS_LOG_WARN("No VPP interface found for %s, skipping VPP cleanup on RIF remove",
                sai_serialize_object_id(obj_id).c_str());
        return SAI_STATUS_SUCCESS;
    }

    if (rif_type != SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
    {
        CHECK_STATUS(vpp_remove_ospf_rif_routes(hwif_name));

        if (vpp_dhcp6_mroute(hwif_name.c_str(), false) != 0)
        {
            return SAI_STATUS_FAILURE;
        }

        // Clear any loopback (hairpin) DROP so a persistent port/LAG whose RIF
        // is removed does not keep dropping if a later RIF is created on it
        // without the attribute. A failed clear is propagated instead of
        // ignored: the underlying port/LAG survives the RIF remove, so leaving
        // stale DROP state while reporting SAI success would silently blackhole
        // it. Returning the error keeps the SAI RIF present so the orchagent
        // retries the remove. Sub-ports are intentionally skipped here: their
        // action lives on the sub-interface, which VPP auto-resets on
        // delete_sub_interface (via the plugin's sw_if_add_del hook). Clearing
        // the parent hwif for a sub-port remove would wrongly reset a coexisting
        // parent-port RIF to FORWARD (hwif_name here is the parent, resolved
        // with vlan_id=0).
        sai_status_t clear_status = vpp_apply_loopback_action(hwif_name, SAI_PACKET_ACTION_FORWARD);

        if (clear_status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to clear loopback action to FORWARD on %s during RIF remove "
                           "(status %d); leaving SAI RIF for retry to avoid stale DROP state",
                           hwif_name.c_str(), clear_status);
            return clear_status;
        }

        SWSS_LOG_NOTICE("Resetting to default vrf for interface %s, hwif %s",
                sai_serialize_object_id(obj_id).c_str(), hwif_name.c_str());

        /* Remove all IP addresses before changing VRF.
         * VPP requires no addresses on the interface when rebinding to a new VRF table
         * (returns VNET_API_ERROR_ADDRESS_FOUND_FOR_INTERFACE / -114 otherwise). */
        interface_ip_address_del_all(hwif_name.c_str());

        /*
         * Release the IPv6 reference taken by vpp_create_router_interface().
         * Only the port/LAG RIF needs this: a sub-port and a BVI are torn down
         * by deleting the VPP interface itself, which drops every lock with
         * it. The addresses are already gone above, so the only outstanding
         * references left here are this one and - on a physical port - the one
         * createHostif() holds, which must survive the RIF remove. Mirror the
         * create-side default so the count stays balanced for a RIF that was
         * created IPv6 admin-down.
         */
        attr.id = SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE;

        if (get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_id, 1, &attr) != SAI_STATUS_SUCCESS ||
            attr.value.booldata)
        {
            CHECK_STATUS(vpp_rif_ip6_enable_disable(hwif_name, false));
        }

        vpp_set_interface_table(hwif_name.c_str(), 0, 0);

        return SAI_STATUS_SUCCESS;
    }

    attr.id = SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID;
    status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID was not passed");

        return SAI_STATUS_FAILURE;
    }
    uint16_t vlan_id = attr.value.u16;

    /*
     * The LCP host tap of a sub-interface is named after the parent's host
     * interface: "<tap>.<vlan>" for a port and "be<id>.<vlan>" for a bond.
     * resolveTapName() yields both forms.
     */
    std::string tap_name = m_ifaceRegistry.resolveTapName(obj_id);

    if (tap_name.empty())
    {
        /*
         * Only the host half of the LCP pair is lost here, and the LCP plugin
         * ignores it on delete anyway (see below), so carry on and still tear
         * down the VPP sub-interface rather than leaking it.
         */
        SWSS_LOG_WARN("host interface for port id %s not found, deleting sub-interface anyway",
                sai_serialize_object_id(obj_id).c_str());
    }

    /*
     * Tear down the explicit LCP pair created in vpp_create_router_interface for
     * SUB_PORT (lcp-auto-subint is disabled, HLD §3.6). The host name is ignored
     * by the LCP plugin on delete (the pair is keyed by the VPP sub-if), but keep
     * it symmetric with create (SONiC PR #2440 §5.3) for log clarity.
     */
    std::string sub_hwif = hwif_name + "." + std::to_string(vlan_id);
    std::string sub_tap = tap_name.empty() ? "" : tap_name + "." + std::to_string(vlan_id);

    CHECK_STATUS(vpp_remove_ospf_rif_routes(sub_hwif));

    if (vpp_dhcp6_mroute(sub_hwif.c_str(), false) != 0)
    {
        return SAI_STATUS_FAILURE;
    }

    configure_lcp_interface(sub_hwif.c_str(), sub_tap.c_str(), false);

    delete_sub_interface(hwif_name.c_str(), vlan_id);

    m_ifaceRegistry.remove(sub_hwif);
    m_sub_if_admin_up_pending.erase(sub_hwif);

    /* Get new list of physical interfaces from VS */
    refresh_interfaces_list();

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::createRouterif(
        _In_ sai_object_id_t object_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto& txn = VppTransaction::current();
    bool new_binding = m_ifaceRegistry.resolveHwIfByRifOid(object_id).empty();
    RifCreateState state;
    sai_status_t status = SAI_STATUS_SUCCESS;
    std::vector<sai_attribute_t> effective_attrs;

    if (m_switchConfig->m_useTapDevice == true)
    {
        auto attr_loopback = sai_metadata_get_attr_by_id(
                SAI_ROUTER_INTERFACE_ATTR_LOOPBACK_PACKET_ACTION, attr_count, attr_list);
        if (attr_loopback != nullptr && attr_loopback->value.s32 == SAI_PACKET_ACTION_DROP)
        {
            bool enabled = false;
            CHECK_STATUS(sonicExtFeatureEnabled("iface-loopback", enabled));
            if (!enabled)
            {
                // Use the same effective CREATE attributes for programming and persistence.
                effective_attrs.assign(attr_list, attr_list + attr_count);
                effective_attrs.erase(effective_attrs.begin() + (attr_loopback - attr_list));
                attr_count = static_cast<uint32_t>(effective_attrs.size());
                attr_list = effective_attrs.data();
                SWSS_LOG_WARN("RIF %s: iface-loopback disabled; CREATE DROP omitted, using FORWARD",
                        sai_serialize_object_id(object_id).c_str());
            }
        }

        sai_attribute_t tattr;

        tattr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
        if (get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, object_id, 1, &tattr) == SAI_STATUS_ITEM_NOT_FOUND)
        {
            status = vpp_create_router_interface(attr_count, attr_list, state);
        } else {
            status = vpp_update_router_interface(object_id, attr_count, attr_list);
        }

        // recorded before the calls, which can fail after a partial update
        if (status == SAI_STATUS_SUCCESS && new_binding)
        {
            txn.onRollback("RIF binding", [this, object_id]()
                    {
                        m_ifaceRegistry.clearRifOid(object_id);
                        m_rifStatsBaseMap.erase(object_id);
                        return 0;
                    });
        }
        if (status == SAI_STATUS_SUCCESS)
        {
            status = vpp_register_router_interface(object_id, attr_count, attr_list);
        }
        if (status == SAI_STATUS_SUCCESS && new_binding)
        {
            status = initializeRifStats(object_id);
        }
        auto attr_type = sai_metadata_get_attr_by_id(
                SAI_ROUTER_INTERFACE_ATTR_TYPE, attr_count, attr_list);
        const bool realized_rif = attr_type != nullptr &&
            (attr_type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_PORT ||
             attr_type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT ||
             attr_type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_VLAN);

        /*
         * LOOPBACK and other logical RIFs intentionally have no registry
         * binding. Only RIF shapes materialized as VPP interfaces can own
         * provider OSPF receive paths. Keep the missing-binding failure for
         * every realized shape so partial registration still rolls back.
         */
        if (status == SAI_STATUS_SUCCESS && new_binding && realized_rif)
        {
            const std::string hwif = m_ifaceRegistry.resolveHwIfByRifOid(object_id);

            if (hwif.empty())
            {
                SWSS_LOG_ERROR("No VPP interface registered for RIF %s",
                        sai_serialize_object_id(object_id).c_str());
                status = SAI_STATUS_FAILURE;
            }
            else
            {
                status = vpp_create_ospf_rif_routes(
                        hwif, attr_count, attr_list);
            }
        }
    }

    auto sid = sai_serialize_object_id(object_id);

    if (status == SAI_STATUS_SUCCESS)
    {
        status = create_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, switch_id, attr_count, attr_list);
    }

    // an enclosing scope can still roll back after this CREATE succeeds
    if (status == SAI_STATUS_SUCCESS)
    {
        txn.onRollback("SAI object " + sid, [this, sid]()
                {
                    return remove_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid);
                });
    }

    if (status == SAI_STATUS_SUCCESS && state.resync_children)
    {
        deferSubInterfaceAdminUp(vpp_resync_sub_interface_admin_state(state.hwif));
    }

    if (status == SAI_STATUS_SUCCESS)
    {
        auto attr_zone = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_NAT_ZONE_ID, attr_count, attr_list);

        if (attr_zone != NULL)
        {
            m_nat.setRouterInterfaceZone(object_id, attr_zone->value.u32);
        }

        auto attr_vr = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID, attr_count, attr_list);

        if (attr_vr != NULL)
        {
            m_tunnel_mgr.install_pending_decap_host_paths(attr_vr->value.oid);
        }
    }

    return status;
}

sai_status_t SwitchVpp::removeRouterif(
        _In_ sai_object_id_t objectId)
{
    SWSS_LOG_ENTER();

    // the outside feature goes before the interface does
    m_nat.removeRouterInterface(objectId);

    if (m_switchConfig->m_useTapDevice == true)
    {
        CHECK_STATUS(vpp_remove_router_interface(objectId));
    }

    auto sid = sai_serialize_object_id(objectId);

    CHECK_STATUS(remove_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid));

    m_ifaceRegistry.clearRifOid(objectId);
    m_rifStatsBaseMap.erase(objectId);

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::createVrf(
        _In_ sai_object_id_t object_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(object_id);

    CHECK_STATUS(create_internal(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sid, switch_id, attr_count, attr_list));

    if (m_switchConfig->m_useTapDevice == true)
    {
        sai_status_t status = vpp_create_vrf_table(object_id);

        if (status != SAI_STATUS_SUCCESS)
        {
            remove_internal(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sid);

            return status;
        }
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::removeVrf(
        _In_ sai_object_id_t objectId)
{
    SWSS_LOG_ENTER();

    if (m_switchConfig->m_useTapDevice == true)
    {
        vpp_del_ip_vrf(objectId);
    }

    auto sid = sai_serialize_object_id(objectId);

    CHECK_STATUS(remove_internal(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sid));

    return SAI_STATUS_SUCCESS;
}
