#pragma once

#include "vpp/SwitchVpp.h"
#include "vpp/vppxlate/SaiIntfStats.h"
#include "vpp/vppxlate/SaiAclStats.h"
#include "vpp/vppxlate/SaiRouteStats.h"

#include <array>
#include <chrono>
#include <functional>
#include <initializer_list>
#include <map>
#include <set>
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

struct VppMySidCall
{
    vpp_my_sid_entry_t entry;
    bool isDelete;
};

struct VppSrSteerCall
{
    vpp_sr_steer_t steer;
    bool isDelete;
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

/**
 * @brief One mpls_route_add_del() call, with the path of its single next hop.
 * hwifName is empty when the caller left the path recursive.
 */
struct VppMplsRouteCall
{
    bool isAdd;
    uint32_t tableId;
    uint32_t label;
    uint8_t eos;
    int eosProtoAf;
    std::string nextHop;
    uint32_t swIfIndex;
    std::string hwifName;
    std::vector<vpp_mpls_label_t> labels;
};

struct VppAclListCall
{
    std::string hwif_name;
    std::vector<uint32_t> ingress;
    std::vector<uint32_t> egress;
};

/**
 * @brief One vpp_acl_add_replace() call: the index of the ACL it replaced, or
 * the index VPP gave a new one, and the rules, copied as the caller frees them.
 */
struct VppAclCall
{
    bool is_replace;
    uint32_t index;
    std::string name;
    std::vector<vpp_acl_rule_t> rules;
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

/**
 * @brief One bfd_udp_add() or bfd_udp_del() call. The interface is empty
 * when none was passed, as for a multihop session; the timers are only set
 * for an add.
 */
struct VppBfdCall
{
    bool is_add;
    bool multihop;
    std::string hwif;
    std::string local;
    std::string peer;
    uint8_t detect_mult;
    uint32_t min_tx;
    uint32_t min_rx;
};

struct VppL2ClassifyBinding
{
    uint32_t swIfIndex;
    std::array<uint32_t, 3> tables;
    bool isInput;
};

struct VppIpv4NeighborCall
{
    uint32_t swIfIndex;
    std::array<uint8_t, 6> mac;
    bool noFibEntry;
    bool isAdd;
};

struct VppVxlanTunnelCall
{
    vpp_vxlan_tunnel_t request;
    uint32_t swIfIndex;
    bool isAdd;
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

struct VppSpanCall
{
    uint32_t from;
    uint32_t to;
    uint32_t state;
    bool is_l2;
};

struct VppGreTunnelCall
{
    bool is_add;
    uint8_t type;
    uint32_t instance;
    uint32_t outer_table_id;
    std::string src;
    std::string dst;
    uint32_t sw_if_index;
};

struct VppMirrorFixupCall
{
    uint32_t sw_if_index;
    uint16_t gre_protocol;
    uint8_t ttl;
    bool enable;
};

struct VppMacsecPortCall
{
    uint32_t sw_if_index;
    uint8_t direction;
    uint8_t encrypt;
    uint8_t send_sci;
    uint8_t replay_protect;
    uint32_t replay_window;
    bool is_add;
};

struct VppMacsecScCall
{
    uint32_t sw_if_index;
    uint8_t direction;
    uint64_t sci;
    uint8_t cipher_suite;
    uint8_t explicit_sci;
    uint8_t conf_offset;
    bool is_add;
};

struct VppMacsecSaCall
{
    uint32_t sw_if_index;
    uint8_t direction;
    uint64_t sci;
    uint8_t an;
    uint8_t sak[32];
    uint8_t sak_len;
    uint8_t salt[12];
    uint32_t ssci;
    uint8_t xpn_en;
    uint64_t init_xpn;
    bool is_add;
    uint32_t sa_index;
};

struct VppMacsecEncodingAnCall
{
    uint32_t sw_if_index;
    uint64_t sci;
    uint8_t an;
};

struct VppMacsecXpnCall
{
    uint32_t sw_if_index;
    uint8_t direction;
    uint64_t sci;
    uint8_t an;
    uint64_t xpn;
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
    int deleteResult = 0;
    // ip_vrf_add() result; on failure the table is not created
    int vrfAddResult = 0;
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

    // Segment routing arguments copied at the call boundary.
    std::vector<VppMySidCall> mySidCalls;
    std::vector<vpp_sidlist_t> sidlistAdds;
    std::vector<vpp_ip_addr_t> sidlistDeletes;
    std::vector<VppSrSteerCall> srSteerCalls;
    std::vector<vpp_ip_addr_t> srEncapSources;
    int srEncapSourceResult = 0;
    int srSteerResult = 0;

    // sonic-ext features reported as enabled. "iface-loopback" keeps its own
    // flag because the loopback tests predate this set.
    std::set<std::string> enabledFeatures;

    // The nodes vpp_add_node_next() adds as nexts, with the next index each
    // gets; it fails for any other. None by default, so the one-time setup of
    // the L2 punt classify tables fails, which the VLAN member path tolerates.
    std::map<std::string, uint32_t> nodeNexts;
    uint32_t nextClassifyTable = 0;
    std::vector<VppClassifySession> classifySessions;
    std::vector<VppL2ClassifyBinding> l2ClassifyBindings;
    std::vector<VppIpv4NeighborCall> ipv4NeighborCalls;
    // Results returned by ip4_nbr_add_del(), consumed in call order.
    std::vector<int> ip4NbrResults;
    std::vector<VppVxlanTunnelCall> vxlanCalls;

    // The ethertype values vpp_lcp_ethertype_enable() was asked to enable, in call
    // order, and its result.
    std::vector<uint16_t> lcpEthertypes;
    int lcpEthertypeResult = 0;

    // The ethertype values vpp_sonic_ext_copp_ifout_bind() bound (true) or
    // unbound (false) a policer for, in call order.
    std::vector<std::pair<uint16_t, bool>> coppIfoutBindCalls;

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
    // Counters vpp_rule_stats_query() returns by (table index, rule index), and
    // the rules it fails for; any other rule gets pbhStats
    std::map<std::pair<uint32_t, uint32_t>, vpp_ace_stats_t> ruleStats;
    std::set<std::pair<uint32_t, uint32_t>> ruleStatsFailures;
    // ACL plugin ACLs: the results of vpp_acl_add_replace(), consumed in call
    // order before aclAddReplaceResult applies, and of vpp_acl_del(); the index
    // the next new ACL gets; the calls made; and the rules of each ACL VPP holds.
    std::vector<int> aclAddReplaceResults;
    int aclAddReplaceResult = 0;
    int aclDelResult = 0;
    uint32_t nextAclIndex = 1000;
    std::vector<VppAclCall> aclCalls;
    std::vector<uint32_t> aclDels;
    std::map<uint32_t, std::vector<vpp_acl_rule_t>> acls;
    // sonic_ext ip2me: the interfaces it is enabled on, and the (interface,
    // enable) calls that fail
    std::set<std::string> ip2meEnabled;
    std::set<std::pair<std::string, bool>> ip2meFailures;
    // sonic_ext egress mirror: whether it is enabled, and the toggle's result
    bool egressMirrorEnabled = false;
    int egressMirrorResult = 0;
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
    // mpls_table_add_del() result, and the tables it was called for
    int mplsTableResult = 0;
    std::vector<uint32_t> mplsTableCalls;
    // Results returned by mpls_route_add_del(), consumed in call order; 0 past the end.
    std::vector<int> mplsRouteResults;
    std::vector<VppMplsRouteCall> mplsRouteCalls;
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
    // Results of bfd_udp_add(), bfd_udp_del() and bfd_udp_set_tos(), and
    // the calls made, in order
    int bfdAddResult = 0;
    int bfdDelResult = 0;
    int bfdTosResult = 0;
    std::vector<VppBfdCall> bfdCalls;
    std::vector<uint8_t> bfdTosCalls;
    bool natSupported = true;
    // NAT sessions VPP reports, by inside address (network order)
    std::map<uint32_t, std::vector<vpp_nat44_session_t>> natSessions;
    // sw_if_index for a name. Missing names get nextSwIfIndex and are stored,
    // so later lookups of the same name return the same index.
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
    uint32_t findByIpSwIfIndex = 1;
    int setUnnumberedResult = 0;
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

    // SPAN / ERSPAN. Results are consumed in call order; empty means success.
    std::vector<int> spanResults;
    std::vector<VppSpanCall> spanCalls;
    std::vector<int> greTunnelResults;
    std::vector<VppGreTunnelCall> greTunnelCalls;
    // Active GRE tunnels keyed by (src, dst, outer_table_id, type)
    std::map<std::string, uint32_t> greTunnels;
    std::vector<int> fixupResults;
    std::vector<VppMirrorFixupCall> fixupCalls;
    std::vector<int> interfaceSetStateByIndexResults;

    int macsecPortResult = 0;
    int macsecScResult = 0;
    int macsecSaResult = 0;
    int macsecXpnResult = 0;
    uint32_t nextMacsecSaIndex = 1;
    std::vector<VppMacsecPortCall> macsecPortCalls;
    std::vector<VppMacsecScCall> macsecScCalls;
    std::vector<VppMacsecSaCall> macsecSaCalls;
    std::vector<VppMacsecEncodingAnCall> macsecEncodingAnCalls;
    std::vector<VppMacsecXpnCall> macsecXpnCalls;
    std::map<uint32_t, vpp_macsec_sa_stats_t> macsecSaStats;

    void reset();
    bool isAdminUp(const std::string& hwif) const;
    std::vector<VppCall> callsTo(const std::string& api, const std::string& name) const;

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
