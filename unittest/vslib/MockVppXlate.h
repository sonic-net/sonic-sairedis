#pragma once

#include "vpp/SwitchVpp.h"
#include "vpp/vppxlate/SaiIntfStats.h"
#include "vpp/vppxlate/SaiAclStats.h"
#include "vpp/vppxlate/SaiRouteStats.h"

#include <array>
#include <chrono>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <set>
#include <tuple>
#include <string>
#include <vector>

struct VppCall
{
    std::string api;
    std::string name;
    uint32_t id;
    uint32_t sub_id;
    bool flag;
};

/**
 * @brief One vpp_sonic_ext_subnet_decap_add_del() call, its prefixes as text
 * ("192.168.0.0/24").
 */
struct VppSubnetDecapCall
{
    bool isAdd;
    uint32_t vrfId;
    std::string dst;
    std::string src;
    uint32_t swIfIndex;
    uint8_t flags;
};

struct VppRouteCall
{
    bool isAdd;
    bool isMultipath;
    uint32_t nextHopCount;
    std::vector<std::string> nextHops;
};

/**
 * @brief One vpp_pbh_profile_add_del() call, carrying the field vector exactly
 * as the SAI translation produced it.
 */
struct VppPbhProfileCall
{
    bool is_add;
    uint32_t profile_index;
    std::vector<vpp_pbh_hash_field_t> fields;
};

/**
 * @brief One vpp_pbh_table_add_replace() call. A name is only passed when a
 * table is being created, so named tells a create from a replace.
 */
struct VppPbhTableCall
{
    bool named;
    std::string name;
    uint32_t table_index;
    std::vector<vpp_pbh_rule_t> rules;
};

/**
 * @brief One vpp_pbh_interface_attach_detach() call.
 */
struct VppPbhAttachCall
{
    std::string hwif_name;
    uint32_t table_index;
    bool attach;
};

/**
 * @brief One vpp_rule_stats_query() call.
 */
struct VppRuleStatsCall
{
    vpp_rule_stats_type_t type;
    uint32_t table_index;
    uint32_t rule_index;
};

struct VppAclListCall
{
    std::string hwif_name;
    std::vector<uint32_t> ingress;
    std::vector<uint32_t> egress;
};

/**
 * @brief One vpp_classify_session_add() call: the node a frame the session
 * matches goes to, and its match, which tells what it is for.
 */
struct VppClassifySession
{
    uint32_t table_index;
    uint32_t hit_next_index;
    std::vector<uint8_t> match;
};

struct VppAclListResult
{
    int result;
    bool commitOnError;
};

struct VppCoppNeighborMissBindCall
{
    std::string policerName;
    bool isBind;
};

struct VppCoppDhcpBindCall
{
    std::string policerName;
    bool isIpv6;
    bool isBind;
};

struct VppMock
{
    bool loopbackEnabled = false;
    std::string queriedFeature;
    unsigned int loopbackCalls = 0;
    int loopbackAction = -1;
    int loopbackResult = 0;
    // The interfaces VPP fails to set a loopback packet action on, with that action
    std::set<std::pair<std::string, int>> loopbackFailures;
    int featureResult = 0;
    unsigned int featureCalls = 0;
    int featureEnableResult = 0;
    int statsResult = 0;
    int lcpResult = 0;
    unsigned int statsCalls = 0;
    unsigned int interfaceCreates = 0;
    unsigned int interfaceLookups = 0;
    uint32_t kernelVrfId = 0;
    int kernelVrfResult = 0;
    std::string kernelLinkNames;
    int kernelLinkResult = 0;
    std::vector<std::string> kernelCommands;
    std::set<std::string> kernelInterfaces;
    std::function<int(const std::string&, std::string&)> execHook;
    int getVrfResult = 0;
    int setVrfResult = 0;
    // fail only IPv6 binds with setVrfResult, after IPv4 succeeds
    bool setVrfFailsIpv6Only = false;
    unsigned int vrfSetCalls = 0;
    uint32_t nextSwIfIndex = 200;
    int settingsResult = 0;
    int mplsQueryResult = 0;
    unsigned int mplsQueryCalls = 0;
    unsigned int mplsQueryFailOnCall = 0;
    int mtuResult = 0;
    int mplsResult = 0;
    int adminResult = 0;
    // interfaces VPP refuses to bring up
    std::set<std::string> adminUpFailures;
    int deleteResult = 0;
    // vpp_bridge_domain_add_del() result for a delete
    int bdDelResult = 0;
    // each bridge domain delete asked for, with calls.size() at the time
    std::vector<std::pair<uint32_t, size_t>> bdDeletes;
    // VPP creates the BVI but create_bvi_interface() times out on the reply
    bool bviCreateReplyLost = false;
    // VPP joins these interfaces to their bridge domain, creating it, but
    // set_sw_interface_l2_bridge() times out on the reply
    std::set<std::string> bridgeJoinRepliesLost;
    // VPP takes these interfaces out of their bridge domain, but
    // set_sw_interface_l2_bridge() times out on the reply
    std::set<std::string> bridgeLeaveRepliesLost;
    // VPP refuses to join these interfaces to their bridge domain, changing
    // nothing
    std::set<std::string> bridgeJoinsRefused;
    // VPP joins an interface to its bridge domain, but
    // set_sw_interface_l2_bridge_by_index() times out on the reply
    bool joinByIndexReplyLost = false;
    // VPP joins these interfaces to a bridge domain with a split horizon
    // group, but set_sw_interface_l2_bridge_shg_by_index() times out on the
    // reply
    std::set<uint32_t> shgJoinRepliesLost;
    // ip_vrf_del() result for the address family that fails, IPv4 or IPv6
    int vrfDelResult = 0;
    bool vrfDelFailsIpv6 = false;
    // sw_interface_ip6_enable_disable() result, and the per-interface lock count
    // VPP keeps for IPv6 (ip6_link_t.il_locks), so a test can check that the
    // enables a RIF takes are released again.
    int ip6EnableResult = 0;
    std::map<std::string, int> ip6Locks;
    // sw_interface_set_mac() result, and the MAC each interface carries.
    int macResult = 0;
    std::map<std::string, std::string> macs;
    // sw_interface_add_del_mac_address() and l2fib_add_del_bvi() results, and
    // per interface, the secondary MAC addresses and the BVI L2FIB entries
    // (MAC address and bridge domain) VPP holds.
    int secondaryMacResult = 0;
    int l2fibBviResult = 0;
    std::map<std::string, std::set<std::string>> secondaryMacs;
    std::map<std::string, std::set<std::string>> bviFibEntries;
    // sw_interface_set_ip_directed_broadcast() result, for the ref-counted
    // directed-broadcast flag of the sub-net broadcast neighbors.
    int directedBcastResult = 0;
    uint32_t routeStatsIndex = 42;
    std::vector<int> routeResults;
    // Results returned by ip_route_add_del(), consumed in call order.
    std::vector<int> ipRouteResults;
    std::vector<VppRouteCall> routeCalls;
    // Run by ip_route_add_del_get_stats(), e.g. to count packets while a route
    // is being updated.
    std::function<void()> routeHook;
    // Route counters per stats index, for vpp_route_stats_query() and
    // vpp_route_stats_dump_all().
    std::map<uint32_t, vpp_route_stats_t> routeStats;
    // Active FIB next hop sw_if_index list per (table, prefix)
    std::map<std::pair<uint32_t, std::string>, std::vector<uint32_t>> fibRoutePaths;

    // sonic-ext features reported as enabled. "iface-loopback" keeps its own
    // flag because the loopback tests predate this set.
    std::set<std::string> enabledFeatures;

    // The nodes vpp_add_node_next() adds as nexts, with the next index each
    // gets; it fails for any other. None by default, so the one-time setup of
    // the L2 punt classify tables fails, which the VLAN member path tolerates.
    std::map<std::string, uint32_t> nodeNexts;
    uint32_t nextClassifyTable = 0;
    std::vector<VppClassifySession> classifySessions;

    // Semantic trap rows supplied by sonic_ext_copp.api.
    int coppNeighborMissBindResult = 0;
    int coppDhcpBindResult = 0;
    std::vector<VppCoppNeighborMissBindCall> coppNeighborMissBindCalls;
    std::vector<VppCoppDhcpBindCall> coppDhcpBindCalls;

    // Policy Based Hashing.
    int pbhProfileResult = 0;
    int pbhTableResult = 0;
    int pbhTableDelResult = 0;
    int pbhAttachResult = 0;
    int pbhStatsResult = 0;
    uint32_t nextPbhProfileIndex = 10;
    uint32_t nextPbhTableIndex = 20;
    vpp_ace_stats_t pbhStats = {};
    std::set<uint32_t> pbhProfiles;
    std::set<uint32_t> pbhTables;
    std::vector<VppPbhProfileCall> pbhProfileCalls;
    std::vector<VppPbhTableCall> pbhTableCalls;
    std::vector<uint32_t> pbhTableDels;
    std::vector<VppPbhAttachCall> pbhAttachCalls;
    std::vector<VppRuleStatsCall> ruleStatsCalls;
    int aclListResult = 0;
    int aclListReadResult = 0;
    std::vector<VppAclListResult> aclListResults;
    std::vector<VppAclListCall> aclListCalls;
    std::vector<bool> aclListAdminUp;
    std::map<std::string, VppAclListCall> aclLists;

    // IPv4 and IPv6 table of each interface; VPP binds the families separately
    std::map<std::string, uint32_t> interfaceVrfs;
    std::map<std::string, uint32_t> interfaceVrfs6;
    std::set<uint32_t> vrfTables;
    std::map<std::string, vpp_interface_stats_t> interfaceStats;
    std::map<std::string, int> actions;
    std::set<std::string> interfaces;
    std::set<std::string> missingInterfaces;
    std::set<std::string> lcpPairs;
    std::set<std::string> bridgePorts;
    // VPP's bridge domains: the interfaces in each, a VLAN's bridge virtual
    // interface included, and the MAC age set on each (none: 0, VPP's default).
    // A bridge domain exists from its first interface until it is deleted.
    std::map<uint32_t, std::set<std::string>> bdMembers;
    std::map<uint32_t, uint8_t> bdMacAges;
    // the bridge domains VPP fails to set the MAC age of
    std::set<uint32_t> macAgeFailures;
    std::vector<VppCall> calls;
    std::map<std::string, bool> adminUp;
    std::map<std::string, std::array<uint32_t, 4>> mtus;
    std::map<std::string, unsigned int> mplsReferences;
    int l2fibDelResult = 0;
    int l2fibDumpResult = 0;
    // the next dumps that fail, before l2fibDumpResult applies
    unsigned int l2fibDumpFailures = 0;
    unsigned int l2fibDumpCalls = 0;
    std::vector<vpp_l2fib_entry_t> l2fib;
    // Link state VPP reports, by interface name. Missing is down.
    std::map<std::string, bool> linkUp;
    int bfdDumpResult = 0;
    unsigned int bfdDumpCalls = 0;
    std::vector<vpp_bfd_state_notif_t> bfdSessions;
    bool natSupported = true;
    // NAT sessions VPP reports, by inside address (network order)
    std::map<uint32_t, std::vector<vpp_nat44_session_t>> natSessions;
    // sw_if_index vpp_get_swif_idx_by_name() returns for these names; any
    // other name gets the next nextSwIfIndex
    std::map<std::string, uint32_t> swIfIndexByName;
    // /sonic-ext/drop-reason/<reason> counters: reason -> sw_if_index ->
    // one value per VPP thread
    std::map<std::string, std::map<uint32_t, std::vector<uint64_t>>> dropReasonStats;
    int dropReasonDumpResult = 0;
    unsigned int dropReasonDumpCalls = 0;
    // Names of the interfaces the mock creates, by sw_if_index: IP-in-IP tunnels
    std::map<uint32_t, std::string> swifNames;
    // vpp_ipip_tunnel_del() result: on failure, VPP keeps the tunnel
    int ipipDelResult = 0;
    // vpp_sw_interface_find_by_ip() result: -1 when no interface owns the IP
    int findByIpResult = -1;
    // Calls to vpp_sw_interface_find_by_ip() and refresh_interfaces_list()
    unsigned int findByIpCalls = 0;
    unsigned int refreshInterfacesCalls = 0;
    // Encap TTL of the interfaces that have one, by name
    std::map<std::string, uint8_t> encapTtls;
    // The interfaces VPP fails to set an encap TTL on, with that TTL
    std::set<std::pair<std::string, int>> encapTtlFailures;
    // tunnel_encap_decap_flags of the IP-in-IP tunnels, by name
    std::map<std::string, uint8_t> ipipFlags;
    // Whether VPP has the sonic_ext subnet decap API
    bool subnetDecapSupported = true;
    std::vector<VppSubnetDecapCall> subnetDecapCalls;
    // Subnet decap entries VPP holds, by table, destination and source prefix
    // ("0 192.168.0.0/21 20.20.20.0/24"): tunnel sw_if_index and flags
    std::map<std::string, std::pair<uint32_t, uint8_t>> subnetDecaps;
    // Entries, by the same key, VPP fails to add
    std::set<std::string> subnetDecapFailures;
    // When true, vpp_vxlan_tunnel_add_del rejects duplicate (source, destination, ports, VNI) adds
    bool rejectDuplicateVxlanTunnels = false;
    std::set<std::string> activeVxlanTunnels;
    int vxlanTunnelDelResult = 0;
    // "local|remote|VNI" keys whose vpp_vxlan_tunnel_add_del deletes fail,
    // keeping the tunnel
    std::set<std::string> vxlanTunnelDelFailKeys;
    // the next vpp_vxlan_tunnel_add_del adds that fail, changing nothing
    unsigned int vxlanTunnelAddFailures = 0;
    // tunnels whose next vpp_vxlan_tunnel_set_l3_promiscuous call fails,
    // changing nothing
    std::set<uint32_t> vxlanL3PromiscSetFailSwIfs;
    // tunnels whose next vpp_vxlan_tunnel_set_l3_promiscuous call VPP
    // applies but whose reply is lost; taken before a failure set above
    std::set<uint32_t> vxlanL3PromiscReplyLostSwIfs;
    // with modelVxlanTunnelKeys, local addresses whose next add creates the
    // tunnel but loses the reply
    std::set<std::string> vxlanTunnelAddReplyLostSrcs;
    // local addresses whose next tunnel output classify bind fails
    std::set<std::string> outputGuardBindFailSrcs;
    // local addresses whose next tunnel output classify bind VPP applies,
    // but whose reply is lost, returning outputGuardBindReplyLostRv
    std::set<std::string> outputGuardBindReplyLostSrcs;
    int outputGuardBindReplyLostRv = -99;
    // local addresses whose next tunnel output classify unbind fails,
    // changing nothing
    std::set<std::string> outputGuardUnbindFailSrcs;
    int nbrAddDelResult = 0;
    // IPv4 neighbor adds (true) or deletes (false) VPP fails, by address in
    // network order and sw_if_index
    std::set<std::tuple<uint32_t, uint32_t, bool>> ip4NbrFailures;

    /*
     * When true, vpp_vxlan_tunnel_add_del keeps VPP's VXLAN tunnel key table,
     * vxlanTunnelKey() -> sw_if_index. Patch 0017 also keys the
     * source-independent entry of a decap_any tunnel there,
     * vxlanWildcardKey(), but not of one only set L3-promiscuous. An add
     * whose key is there fails; a delete removes
     * the tunnel its key leads to, which need not be the one asked for, and
     * re-points the source-independent entry at another decap_any tunnel
     * from the same local address, VNI and UDP port.
     */
    bool modelVxlanTunnelKeys = false;
    struct VxlanTunnel
    {
        std::string src;
        std::string dst;
        uint32_t vni = 0;
        bool decapAny = false;
        uint16_t port = 4789;
        // L3-promiscuous receive without the source-independent entry
        bool l3Promisc = false;
    };
    std::map<uint32_t, VxlanTunnel> vxlanTunnels;
    std::map<std::string, uint32_t> vxlanTunnelKeys;
    // the sw_if_index of each tunnel a delete removed, in order
    std::vector<uint32_t> deletedVxlanTunnels;
    // adds refused because a tunnel with the key exists
    unsigned int refusedVxlanTunnelAdds = 0;
    // the next refused adds whose TUNNEL_EXIST reply is lost: the add times out
    unsigned int vxlanTunnelRefusalRepliesLost = 0;
    // L2 output classify tables (IPv4, IPv6, other) bound to each sw_if_index
    std::map<uint32_t, std::array<uint32_t, 3>> l2OutputTables;

    /*
     * sonic-ext L2 protection: what VPP holds, by protected sw_if_index. A
     * failing set or del changes nothing, unless the mock applies failures, as
     * when VPP applies a call whose reply times out. A del of an absent entry
     * returns -6 (NO_SUCH_ENTRY), as VPP does.
     */
    struct L2ProtectionMember
    {
        uint32_t tunnel = 0;
        // inner destination MAC
        std::array<uint8_t, 6> dstMac = {};
        // VPP IP table of the frames it carries
        uint32_t table = 0;
        // inner source MAC
        std::array<uint8_t, 6> srcMac = {};

        bool operator==(const L2ProtectionMember& other) const
        {
            return tunnel == other.tunnel && dstMac == other.dstMac &&
                table == other.table && srcMac == other.srcMac;
        }
    };
    struct L2Protection
    {
        bool active = false;
        // in the order pushed
        std::vector<L2ProtectionMember> members;
    };
    bool l2ProtSupported = true;
    int l2ProtSetResult = 0;
    int l2ProtDelResult = 0;
    bool l2ProtApplyOnFailure = false;
    // the next sets, ahead of the default set result: each a result and whether VPP applies it
    std::deque<std::pair<int, bool>> l2ProtSetScript;
    unsigned int l2ProtSetCalls = 0;
    unsigned int l2ProtDelCalls = 0;
    std::map<uint32_t, L2Protection> l2Prot;
    // the entries as each interface joined a bridge domain, by interface name
    std::map<std::string, std::map<uint32_t, L2Protection>> l2ProtAtBridgeJoin;

    void reset();
    bool isAdminUp(const std::string& hwif) const;
    std::vector<VppCall> callsTo(const std::string& api, const std::string& name) const;

    /**
     * @brief The sw_if_index VPP decapsulates a VXLAN packet to local from
     * remote with vni to, by modelVxlanTunnelKeys: the tunnel to remote, or
     * else the source-independent entry. ~0u when neither is there, or when
     * the tunnel to remote is another local VTEP's (IPv6 keys have no local
     * address, and VPP then drops the packet).
     */
    uint32_t vxlanDecapLookup(const std::string& local, const std::string& remote, uint32_t vni,
                              uint16_t port = 4789) const;

    /**
     * @brief VPP's key of a VXLAN tunnel: "local|remote|VNI" for IPv4, and
     * "*|remote|VNI" for IPv6, whose key has no local address. VPP keys the
     * local UDP port too: "|port" follows unless it is 4789.
     */
    static std::string vxlanTunnelKey(const std::string& local, const std::string& remote, uint32_t vni,
                                      uint16_t port = 4789);

    /**
     * @brief Patch 0017's key of the source-independent entry of a decap_any
     * tunnel: the key of a tunnel to 0.0.0.0 for IPv4, and of a tunnel to
     * the local address for IPv6.
     */
    static std::string vxlanWildcardKey(const std::string& local, uint32_t vni, uint16_t port = 4789);

    /**
     * @brief Rule set of the last vpp_pbh_table_add_replace() call, which is
     * what VPP holds for the table the caller last programmed.
     */
    const std::vector<vpp_pbh_rule_t>& lastPbhRules() const;
};

VppMock& vppMock();

/*
 * The VPP event stream a switch's event thread reads: it waits once per pass, and
 * takes the events a test delivers, in order. Kept out of VppMock, which tests
 * reset, as that thread uses it.
 */
void deliverVppEvents(std::initializer_list<vpp_event_info_t *> events);

// The event thread has taken the delivered events, and posted them once it
// waits for the next ones
bool waitForVppEventsTaken();

// A call the event thread made on the event socket
struct VppEventCall
{
    std::string api;
    int result;
    std::chrono::steady_clock::time_point time;
};

// Forgets the calls made so far; the next pingFailures pings fail
void resetVppEventCalls(int pingFailures = 0);

std::vector<VppEventCall> vppEventCalls();

class TestableSwitchVpp : public saivs::SwitchVpp
{
public:
    using SwitchVpp::SwitchVpp;

protected:
    int vs_set_dev_admin_up(const char *dev, bool up) override;
    int exec(const std::string& command, std::string& output) override;
};
