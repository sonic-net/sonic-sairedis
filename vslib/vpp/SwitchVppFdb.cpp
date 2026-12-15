#include "SwitchVpp.h"

#include "swss/exec.h"

#include "meta/sai_serialize.h"

#include "swss/logger.h"

#include "vppxlate/SaiVppXlate.h"

#include "SwitchVppUtils.h"

#include <algorithm>
#include <set>

using namespace saivs;

/* ======================================================================
 * L2 classify-based punt infrastructure.
 *
 * Shared classify tables and resolved hit-next indices are initialised
 * lazily on the first BD member add and persist for the lifetime of
 * the process.
 *
 * Scope:
 *   - LLDP (0x88cc): redirect to linux-cp-punt at l2-input-classify
 *     so the frame ends up on the originating member's LCP host tap.
 *   - DHCPv4 client→server broadcast: redirect to
 *     sonic-ext-l2-trap-fixup, which sets VLIB_RX to the parent
 *     physical interface (parent of the bridged sub-if), and hands
 *     forwards to linux-cp-punt -> bvi-host-tap interface-output ->
 *     sonic-ext-aggr-tap-redirect -> member-host-tap.  This emulates
 *     SAI_PACKET_ACTION_TRAP for DHCP on VPP-VS: the L2-flood is
 *     skipped entirely, so no copies are flooded to other VLAN
 *     members (sonic-mgmt DHCPBroadcastNotFloodedTest depends on
 *     this).  When the DHCP trap's action is SAI_PACKET_ACTION_COPY
 *     the broadcast is flooded instead and the CPU gets the BVI's copy;
 *     see s_dhcp_member_sessions.
 *   - DHCPv6 client multicast (dst 33:33:00:01:00:02): trapped the same
 *     way, or flooded with the BVI's copy delivered through an
 *     ff02::1:2 route when the DHCPv6 trap's action is
 *     SAI_PACKET_ACTION_COPY; see s_dhcp6_member_sessions.
 *
 * LLDP needs the classifier to work around a VPP behavior: link-local
 * multicast frames (DA in 01:80:c2:00:00:00..0F) are flooded by the BD
 * because l2-input strips L2INPUT_FEAT_FWD from the per-buffer feature
 * bitmap for any frame with the multicast bit set, so the FDB is never
 * consulted and a static l2fib entry cannot suppress the flood.  Without
 * the classifier the LLDP frame would be flooded to every BD member
 * (including the BVI flood-copy, which then punts via linux-cp-punt-xc
 * to the BVI host tap), causing lldpd to observe the same neighbour on
 * multiple netdevs and producing inconsistent neighbour discovery
 * results.  The l2-input-classify arc runs before the multicast
 * feat-mask strip, so a redirect-punt session here consumes the frame
 * and delivers it only to the originating member's LCP host tap.
 *
 * DHCP needs the classifier for the dual problem: a client broadcast
 * (dst=ff:ff:ff:ff:ff:ff) would otherwise hit the BD's l2-flood and
 * fan out to every member port.  Trapping at l2-input-classify
 * consumes the buffer before flood, then this node hand-off to
 * sonic-ext-l2-trap-fixup delivers exactly one copy via the parent
 * phys's host tap (where the kernel's 8021q layer demuxes it up to
 * the Vlan netdev where dhcrelay is listening).
 *
 * LACP (0x8809) is intentionally NOT in the classifier: linux-cp
 * registers linux-cp-punt-xc as the ethernet-input next for 0x8809
 * (and 0x88cc, 0x0806) via lcp_ethertype_enable() at startup.  For
 * LACP that dispatch happens in ethernet-input on the parent phy --
 * before l2-input runs and before any sub-interface dispatch -- so
 * LACP never reaches the BD and never needs to be classifier-punted.
 * The same is true for tagged LLDP: ethernet-input dispatches by
 * outer ethertype, and 0x88cc != 0x8100, so tagged LLDP also bypasses
 * the BD via the same linux-cp-punt-xc shortcut.  Only untagged LLDP
 * (which arrives on a parent that IS in the BD) needs the classifier.
 *
 * ARP and IPv6 ND are normally handled by the sonic_ext VPP plugin via
 * the arp arc -> sonic-ext-aggr-tap-redirect on the BVI tap.  See
 * platform/vpp/vppbld/plugins/sonic_ext/.  That path depends on the
 * BD flood copy reaching the BVI, so the BD flood bit is never cleared,
 * not even when orchagent asks for FLOOD_CONTROL_TYPE_NONE: VPP shares
 * one L2INPUT_FEAT_FLOOD bit between broadcast and multicast, so it
 * cannot express either SAI attribute without also applying the other.
 * Instead the members of such a VLAN are switched over to the punting
 * table variants below.  A classify hit is terminal, so each punt
 * suppresses the flood for exactly its own traffic class:
 *
 *   SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE        == NONE
 *       -> *_arp_table   (dst ff:ff:ff:ff:ff:ff, ethertype 0x0806)
 *   SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE == NONE
 *       -> *_ip6mc_table (dst 33:33:*)
 *
 * The two are independent knobs.  See
 * SwitchVpp::vpp_set_vlan_attribute().
 *
 * Slot selection in l2-input-classify (vnet/l2/l2_input_classify.c):
 * VPP picks the per-interface table by *outer* ethertype at
 * current_data (h0->type):
 *   - 0x0800 (IPv4)   -> ip4_table_index
 *   - 0x86DD (IPv6)   -> ip6_table_index
 *   - everything else -> other_table_index   (incl. 0x8100 VLAN, 0x88CC LLDP)
 *
 * Consequently:
 *
 *   Untagged member  (wire ethertype is the inner protocol):
 *     IP4 slot   <- untag_ip4_table   (DHCPv4 broadcast match)
 *     IP6 slot   <- untag_dhcp6_table (DHCPv6 client multicast DA)
 *     OTHER slot <- untag_other_table (LLDP match)
 *     No chain between them: DHCPv4 only ever reaches the IP4 slot,
 *     IPv6 only the IP6 slot, LLDP only OTHER.  The ARP and IPv6
 *     punts therefore never interact on an untagged member.
 *
 *   Tagged member (wire ethertype is 0x8100 -> OTHER slot):
 *     IP4 slot   <- ~0
 *     IP6 slot   <- ~0   (tagged IPv6 lands in OTHER, not here)
 *     OTHER slot <- tag_dhcp_table (DHCPv4 over .1Q match)
 *                       |  on miss
 *                       v
 *                   tag_dhcp6_table (DHCPv6 over .1Q match)
 *                       |  on miss
 *                       v
 *                   continue normal L2 path
 *     (LLDP is never tagged, so no tagged-LLDP table is needed.)
 *
 *   With flood suppression configured, the punting variants take over.
 *   Untagged, each simply owns its own slot:
 *     ARP   -> OTHER slot <- untag_arp_table -> untag_other_table
 *     IPv6  -> IP6 slot   <- untag_ip6mc_table (replaces untag_dhcp6_table)
 *   Tagged, everything shares the OTHER slot, so the head of the
 *   miss-chain encodes the combination (tag_dhcp_table always chains on
 *   to tag_dhcp6_table):
 *     both     -> tag_ip6mc_table      -> tag_arp_table -> tag_dhcp_table
 *     IPv6only -> tag_ip6mc_only_table ->                  tag_dhcp_table
 *     ARP only -> tag_arp_table        ->                  tag_dhcp_table
 *     neither  -> tag_dhcp_table
 *
 * Hit-next graph slots out of l2-input-classify, resolved once via
 * vpp_add_node_next():
 *   - linux-cp-punt          : LLDP, untagged DHCPv4/DHCPv6, untagged ARP
 *     and untagged IPv6 multicast
 *   - sonic-ext-l2-trap-fixup: tagged DHCPv4/DHCPv6, tagged ARP and tagged
 *     IPv6 multicast (rewrites VLIB_RX from bridged sub-if to parent phys
 *     before handing to linux-cp-punt, because a bridged sub-if has no
 *     LCP pair).
 *   - sonic-ext-l2-trap-learn: DHCPv4, DHCPv6, ARP and IPv6 multicast, tagged and
 *     untagged, in place of the two above when the l2-trap-learn feature
 *     is on.  A trapped frame never reaches l2-learn, so its source MAC
 *     is never learned, while an ASIC learns the source MAC of the frames
 *     it traps.  The node sends a copy of the frame on to
 *     sonic-ext-l2-trap-fixup -- which leaves an untagged frame's VLIB_RX
 *     alone, as it is the parent phys already -- and the frame itself to
 *     l2-learn, from where it is dropped.
 *   - sonic-ext-l2-vlan-filter: 802.1Q frames on an untagged (access)
 *     member.  Accepts frames whose VID equals the member's access
 *     VLAN (pops the tag and re-bridges) and drops any other VID, so
 *     the tag-agnostic access bridge port does not flood foreign VLANs.
 * Untagged DHCP does not need the fixup node: VLIB_RX on an untagged
 * bridge member is already the parent phys, so linux-cp-punt resolves
 * the right LCP pair directly.
 * ====================================================================== */

#define SAIVS_CLASSIFY_ACTION_NONE   0

static bool     s_l2_punt_classify_inited = false;
static uint32_t s_punt_next_index = ~0;       /* linux-cp-punt (untagged + LLDP) */
static uint32_t s_trap_fixup_next_index = ~0; /* sonic-ext-l2-trap-fixup (tagged DHCP only) */
static uint32_t s_trap_learn_next_index = ~0; /* sonic-ext-l2-trap-learn (DHCP/ARP/IPv6-mc, if on) */
static uint32_t s_vlan_filter_next_index = ~0; /* sonic-ext-l2-vlan-filter (access-port ingress VLAN filter) */

/* Untagged member tables: ip4 slot holds DHCPv4 broadcast,
 * other slot holds LLDP.  No chain between them (different ethertype
 * families select different slots in l2-input-classify). */
static uint32_t s_untag_other_table = ~0;     /* LLDP by ethertype */
static uint32_t s_untag_ip4_table   = ~0;     /* DHCPv4 client broadcast */
static uint32_t s_untag_arp_table   = ~0;     /* broadcast ARP (bcast flood NONE) */
static uint32_t s_untag_ip6mc_table = ~0;     /* IPv6 multicast, IP6 slot (mcast flood NONE) */
static uint32_t s_untag_dhcp6_table = ~0;     /* DHCPv6 client multicast, IP6 slot otherwise */

/* Tagged member table: outer ethertype is 0x8100, so EVERY tagged
 * frame (including IPv4-inside-VLAN) lands in the other slot.  LLDP is
 * never tagged, so only the DHCPv4-over-.1Q table is needed; it is
 * attached directly to the tagged member's OTHER slot.
 *
 * The ARP and IPv6-multicast punts are independent knobs, but a tagged
 * member has only the one OTHER slot to bind, so they have to share a
 * miss-chain.  A classify table's next_table_index is fixed at creation,
 * so the IPv6-multicast head exists in two variants -- one that chains
 * through the ARP table and one that skips it -- to cover all four
 * on/off combinations. */
static uint32_t s_tag_dhcp6_table = ~0;       /* DHCPv6 client multicast over .1Q, chain tail */
static uint32_t s_tag_dhcp_table  = ~0;       /* DHCPv4 broadcast over .1Q -> s_tag_dhcp6_table */
static uint32_t s_tag_arp_table   = ~0;       /* broadcast ARP over .1Q -> s_tag_dhcp_table */
static uint32_t s_tag_ip6mc_table = ~0;       /* IPv6 mcast over .1Q -> s_tag_arp_table */
static uint32_t s_tag_ip6mc_only_table = ~0;  /* IPv6 mcast over .1Q -> s_tag_dhcp_table */

/*
 * DHCPv4 client→server broadcast match.  We match on:
 *   - dst MAC == ff:ff:ff:ff:ff:ff   (mandatory: client-side broadcast)
 *   - ethertype == 0x0800            (IPv4)
 *   - IP protocol == 17              (UDP)
 *   - UDP dport == 67                (BOOTPS; sport is NOT matched)
 *
 * IP header length is NOT matched: virtually all DHCP packets have
 * IHL=5 (no options) so the UDP header lies at the canonical offset,
 * but if a future client sends DHCP with IP options the classifier
 * mask would also need to chain a second table.  Today this is
 * a non-issue and ASIC TCAM rules used by SAI_PACKET_ACTION_TRAP
 * make the same assumption.
 *
 * Server→client broadcast (sport=67, dport=68) is NOT matched here.
 * That direction is generated by the local relay/server stack and
 * exits via the BVI tap; it does not arrive on a bridge member's
 * wire RX in this topology.
 */
#define SAIVS_DHCP_BOOTPC 68
#define SAIVS_DHCP_BOOTPS 67

/*
 * SAI_HOSTIF_TRAP_TYPE_DHCP packet action.
 *
 * The DHCPv4 sessions in s_untag_ip4_table and s_tag_dhcp_table emulate
 * SAI_PACKET_ACTION_TRAP: the classify hit is terminal, so the broadcast
 * reaches the CPU and is not flooded.  SAI_PACKET_ACTION_COPY asks for
 * both, the flood to the other VLAN members and a copy to the CPU, and a
 * single classify session cannot do both.  For COPY the member DHCPv4
 * sessions are removed instead.  The tables stay bound and their
 * miss-chains stay intact, they just miss, so the broadcast reaches
 * l2-flood like any other broadcast, flood copy to the BVI included.
 *
 * The CPU gets the BVI's copy.  VPP installs 255.255.255.255/32 in every
 * IPv4 table as a drop, but at the lowest priority so that it can be
 * overridden, and while the DHCP trap action is COPY that entry is
 * overridden with a local receive in each VRF table (see
 * vpp_ip4_limited_broadcast_receive()).  So the copy goes to ip4-local,
 * and from there to the BVI's host tap the way any punted packet for the
 * BVI does: sonic-ext-aggr-tap-redirect moves it to the originating
 * member's tap (re-adding the tag for a tagged member) and the kernel
 * lifts it to the Vlan netdev, where the DHCP relay listens.
 *
 * Every other action, and no DHCP trap at all, keeps the TRAP behavior on
 * VLAN members and leaves VPP's default drop on 255.255.255.255/32 in place
 * so routed interfaces do not punt limited broadcasts when no COPY DHCP
 * trap is configured.
 */
static bool     s_dhcp_member_sessions = false; /* DHCPv4 sessions present in the member tables */

/* Untagged member: DHCPv4 client broadcast, see s_untag_ip4_table. */
static void dhcp_untag_match(uint8_t m[48])
{
    memset(m, 0, 48);
    m[0] = m[1] = m[2] = m[3] = m[4] = m[5] = 0xFF;
    m[12] = 0x08; m[13] = 0x00;
    m[23] = 0x11;                                /* IPPROTO_UDP */
    m[36] = (SAIVS_DHCP_BOOTPS >> 8) & 0xFF;     /* UDP dport == 67 */
    m[37] =  SAIVS_DHCP_BOOTPS       & 0xFF;
}

/* Tagged member: the same over .1Q, see s_tag_dhcp_table. */
static void dhcp_tag_match(uint8_t m[48])
{
    memset(m, 0, 48);
    m[0] = m[1] = m[2] = m[3] = m[4] = m[5] = 0xFF;
    m[16] = 0x08; m[17] = 0x00;
    m[27] = 0x11;
    m[40] = (SAIVS_DHCP_BOOTPS >> 8) & 0xFF;     /* UDP dport == 67 */
    m[41] =  SAIVS_DHCP_BOOTPS       & 0xFF;
}

/*
 * Adds or removes the member DHCPv4 sessions so that they are present
 * exactly when the DHCP trap action is not COPY.  Does nothing before the
 * member tables exist: CoPP is usually programmed before the first VLAN
 * member, so l2_punt_classify_apply() calls it again on every member once
 * the tables are there.
 */
static void l2_punt_dhcp_sessions_set(bool present)
{
    SWSS_LOG_ENTER();

    if (!s_l2_punt_classify_inited || present == s_dhcp_member_sessions)
        return;

    uint8_t m[48];

    if (s_untag_ip4_table != ~0u) {
        uint32_t untag_next = s_trap_learn_next_index != ~0u
            ? s_trap_learn_next_index : s_punt_next_index;
        dhcp_untag_match(m);
        if (present)
            vpp_classify_session_add(s_untag_ip4_table, untag_next,
                                     m, 48, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);
        else
            vpp_classify_session_del(s_untag_ip4_table, m, 48);
    }

    if (s_tag_dhcp_table != ~0u) {
        uint32_t tag_next = s_trap_learn_next_index != ~0u
            ? s_trap_learn_next_index : s_trap_fixup_next_index;
        dhcp_tag_match(m);
        if (present)
            vpp_classify_session_add(s_tag_dhcp_table, tag_next,
                                     m, 48, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);
        else
            vpp_classify_session_del(s_tag_dhcp_table, m, 48);
    }

    s_dhcp_member_sessions = present;

    SWSS_LOG_NOTICE("l2_punt_dhcp_sessions_set: DHCPv4 member sessions %s",
                    present ? "installed (trap)" : "removed (copy)");
}

/*
 * SAI_HOSTIF_TRAP_TYPE_DHCPV6 packet action.
 *
 * Every DHCPv6 client message is sent to All_DHCP_Relay_Agents_and_Servers,
 * ff02::1:2, so it is matched on the destination MAC alone,
 * 33:33:00:01:00:02 (RFC 2464).  Neither the IPv6 nor the UDP header is
 * matched, so IPv6 extension headers do not cause a miss.  Anything else
 * sent to that MAC is trapped along with it: Relay-Forward from another
 * relay on the link, MLDv1 reports for ff02::1:2, and the other groups
 * ending in 0001:0002.
 *
 * As for DHCPv4, the member sessions emulate SAI_PACKET_ACTION_TRAP and are
 * removed for SAI_PACKET_ACTION_COPY.  The client multicast then floods,
 * and the CPU gets the BVI's copy through the ff02::1:2 route that
 * vpp_dhcp6_mroute() installs on every BVI while the action is COPY.
 */
static bool     s_dhcp6_member_sessions = false; /* DHCPv6 sessions present in the member tables */

static const uint8_t s_dhcp6_mac[6] = { 0x33, 0x33, 0x00, 0x01, 0x00, 0x02 };

/* Untagged member: see s_untag_dhcp6_table.  The ethertype is implied by
 * the IP6 slot. */
static void dhcp6_untag_match(uint8_t m[16])
{
    memset(m, 0, 16);
    memcpy(m, s_dhcp6_mac, sizeof(s_dhcp6_mac));
}

/* Tagged member: the same over .1Q, see s_tag_dhcp6_table. */
static void dhcp6_tag_match(uint8_t m[32])
{
    memset(m, 0, 32);
    memcpy(m, s_dhcp6_mac, sizeof(s_dhcp6_mac));
    m[16] = 0x86; m[17] = 0xDD;
}

/*
 * Adds or removes the member DHCPv6 sessions so that they are present
 * exactly when the DHCPv6 trap action is not COPY.  Like
 * l2_punt_dhcp_sessions_set(), it does nothing before the member tables
 * exist.
 */
static int l2_punt_dhcp6_sessions_set(bool present)
{
    SWSS_LOG_ENTER();

    if (!s_l2_punt_classify_inited || present == s_dhcp6_member_sessions)
        return 0;

    bool untag_changed = false;

    if (s_untag_dhcp6_table != ~0u) {
        uint32_t untag_next = s_trap_learn_next_index != ~0u
            ? s_trap_learn_next_index : s_punt_next_index;
        uint8_t m[16];
        dhcp6_untag_match(m);
        int ret = present ?
            vpp_classify_session_add(s_untag_dhcp6_table, untag_next,
                                     m, 16, 0, 0, SAIVS_CLASSIFY_ACTION_NONE) :
            vpp_classify_session_del(s_untag_dhcp6_table, m, 16);
        if (ret != 0) {
            SWSS_LOG_ERROR("Failed to %s the untagged DHCPv6 member session: %d",
                           present ? "add" : "remove", ret);
            return ret;
        }
        untag_changed = true;
    }

    if (s_tag_dhcp6_table != ~0u) {
        uint32_t tag_next = s_trap_learn_next_index != ~0u
            ? s_trap_learn_next_index : s_trap_fixup_next_index;
        uint8_t m[32];
        dhcp6_tag_match(m);
        int ret = present ?
            vpp_classify_session_add(s_tag_dhcp6_table, tag_next,
                                     m, 32, 0, 0, SAIVS_CLASSIFY_ACTION_NONE) :
            vpp_classify_session_del(s_tag_dhcp6_table, m, 32);
        if (ret != 0) {
            SWSS_LOG_ERROR("Failed to %s the tagged DHCPv6 member session: %d",
                           present ? "add" : "remove", ret);

            if (untag_changed) {
                uint32_t untag_next = s_trap_learn_next_index != ~0u
                    ? s_trap_learn_next_index : s_punt_next_index;
                uint8_t untag_match[16];
                dhcp6_untag_match(untag_match);
                int rollback = present ?
                    vpp_classify_session_del(s_untag_dhcp6_table, untag_match, 16) :
                    vpp_classify_session_add(s_untag_dhcp6_table, untag_next,
                            untag_match, 16, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);
                if (rollback != 0) {
                    SWSS_LOG_ERROR("Failed to roll back the untagged DHCPv6 member session: %d",
                                   rollback);
                }
            }
            return ret;
        }
    }

    s_dhcp6_member_sessions = present;

    SWSS_LOG_NOTICE("l2_punt_dhcp6_sessions_set: DHCPv6 member sessions %s",
                    present ? "installed (trap)" : "removed (copy)");

    return 0;
}

/* Called only from the single SAI processing thread; the s_* globals need no locking. */
static int l2_punt_classify_init()
{
    SWSS_LOG_ENTER();
    if (s_l2_punt_classify_inited)
        return 0;

    /* Resolve hit-next graph slots out of l2-input-classify.  These
     * register the target nodes as nexts of l2-input-classify so the
     * hit_next_index in each session is a valid graph edge.
     *
     * linux-cp-punt is required (LLDP + untagged DHCP).
     * sonic-ext-l2-trap-fixup is only required for tagged DHCP: it
     * rewrites VLIB_RX from the bridged sub-if to the parent phys so
     * linux-cp-punt picks the parent's LCP host tap (the sub-if has
     * no LCP pair when it is a pure bridge member). */
    if (vpp_add_node_next("l2-input-classify", "linux-cp-punt",
                                &s_punt_next_index) != 0) {
        SWSS_LOG_ERROR("l2_punt_classify_init: vpp_add_node_next(linux-cp-punt) failed");
        return -1;
    }
    if (!sonicExtFeatureEnabled("l2-trap-fixup")) {
        SWSS_LOG_NOTICE("l2_punt_classify_init: sonic-ext-l2-trap-fixup disabled; "
                        "tagged DHCP/ARP/IPv6-mcast broadcast "
                        "will not be punted");
        s_trap_fixup_next_index = ~0;
    } else if (vpp_add_node_next("l2-input-classify", "sonic-ext-l2-trap-fixup",
                                &s_trap_fixup_next_index) != 0) {
        /* Not fatal: without the fixup node, only tagged-DHCP punt
         * is broken.  Untagged DHCP and LLDP still work via the
         * direct linux-cp-punt next. */
        SWSS_LOG_WARN("l2_punt_classify_init: sonic-ext-l2-trap-fixup not registered; "
                      "tagged DHCP broadcast will not be punted (untagged DHCP unaffected)");
        s_trap_fixup_next_index = ~0;
    } else {
        SWSS_LOG_NOTICE("l2_punt_classify_init: trap_fixup_next_index=%u",
                        s_trap_fixup_next_index);
    }

    /* sonic-ext-l2-vlan-filter next: ingress VLAN filter for untagged
     * (access) bridge members.  A tagged frame on an access member is
     * classified (outer ethertype 0x8100) and handed to this node,
     * which compares the frame's VID against the member's own access
     * VLAN (derived from its bridge-domain id): if they match it pops
     * the tag and re-bridges the frame; otherwise it drops it.  Runs at
     * l2-input-classify, BEFORE l2-fwd/l2-flood.  Not fatal if
     * unavailable: the ingress VLAN filter session is simply not
     * installed (tagged frames then follow the default L2 path). */
    if (!sonicExtFeatureEnabled("l2-vlan-filter")) {
        SWSS_LOG_NOTICE("l2_punt_classify_init: sonic-ext-l2-vlan-filter disabled; "
                        "ingress VLAN filtering on access members "
                        "not installed");
        s_vlan_filter_next_index = ~0;
    } else if (vpp_add_node_next("l2-input-classify", "sonic-ext-l2-vlan-filter",
                                &s_vlan_filter_next_index) != 0) {
        SWSS_LOG_WARN("l2_punt_classify_init: sonic-ext-l2-vlan-filter not registered; "
                      "ingress VLAN filtering on access members disabled");
        s_vlan_filter_next_index = ~0;
    }

    /* sonic-ext-l2-trap-learn next: hit-next of the DHCPv4, ARP and IPv6
     * multicast trap sessions, tagged and untagged, so that the source MAC
     * of a trapped frame is learned.  It sends its copy of the frame to
     * sonic-ext-l2-trap-fixup, so it is only used along with that node.
     * Not fatal if unavailable: those sessions then trap straight to
     * linux-cp-punt (untagged) or sonic-ext-l2-trap-fixup (tagged), and
     * the source MACs of trapped frames are not learned.  LLDP is not
     * learned either way. */
    uint32_t untag_trap_next_index = s_punt_next_index;
    uint32_t tag_trap_next_index = s_trap_fixup_next_index;
    if (s_trap_fixup_next_index == ~0u) {
        s_trap_learn_next_index = ~0;
    } else if (!sonicExtFeatureEnabled("l2-trap-learn")) {
        SWSS_LOG_NOTICE("l2_punt_classify_init: sonic-ext-l2-trap-learn disabled; "
                        "source MACs of trapped frames will not be learned");
        s_trap_learn_next_index = ~0;
    } else if (vpp_add_node_next("l2-input-classify", "sonic-ext-l2-trap-learn",
                                &s_trap_learn_next_index) != 0) {
        SWSS_LOG_WARN("l2_punt_classify_init: sonic-ext-l2-trap-learn not registered; "
                      "source MACs of trapped frames will not be learned");
        s_trap_learn_next_index = ~0;
    } else {
        untag_trap_next_index = tag_trap_next_index = s_trap_learn_next_index;
        SWSS_LOG_NOTICE("l2_punt_classify_init: trap_learn_next_index=%u",
                        s_trap_learn_next_index);
    }

    SWSS_LOG_NOTICE("l2_punt_classify_init: punt_next_index=%u", s_punt_next_index);

    /* --- Untagged IP4-slot table (DHCPv4 broadcast) ---
     *
     * l2-input-classify selects this slot when the outer ethertype is
     * 0x0800, which is the case for ALL IPv4 frames on an untagged
     * member (including DHCPv4 client broadcasts).
     *
     * Match span: 0..37  -> skip=0, match=3 (3 x 16 = 48-byte vector).
     *   bytes  0..5   -> dst MAC = ff:ff:ff:ff:ff:ff
     *   bytes 12..13  -> ethertype = 0x0800
     *   byte  23      -> IP protocol = UDP (17)
     *   bytes 36..37  -> UDP dport (67); sport (bytes 34..35) NOT matched
     *
     * Hit_next is linux-cp-punt directly: VLIB_RX is already the
     * parent phys (untagged BD member IS the parent phys; sub-if
     * dispatch never ran), so linux-cp-punt picks the correct LCP
     * pair straight away.  No fixup node needed.  With l2-trap-learn on
     * it is sonic-ext-l2-trap-learn instead, as for every trap session
     * except LLDP's.
     *
     * No chain on miss: non-DHCP IPv4 traffic should fall through to
     * the rest of the L2 feature arc unchanged.
     *
     * The session (dhcp_untag_match()) is added by
     * l2_punt_dhcp_sessions_set(), which l2_punt_classify_apply() calls
     * once the tables exist, and only while the DHCP trap action is not
     * COPY.
     */
    {
        uint8_t mask[48] = {0};
        mask[0] = mask[1] = mask[2] = mask[3] = mask[4] = mask[5] = 0xFF;
        mask[12] = 0xFF; mask[13] = 0xFF;
        mask[23] = 0xFF;
        mask[36] = 0xFF; mask[37] = 0xFF;       /* UDP dport only (sport ignored) */

        if (vpp_classify_table_create(
                8 /*nbuckets*/, 4*1024 /*memory_size: 1 session*/,
                0 /*skip*/, 3 /*match_n_vectors*/,
                ~0 /*next_table*/, ~0 /*miss_next=continue*/,
                mask, 48, &s_untag_ip4_table) != 0) {
            SWSS_LOG_ERROR("l2_punt_classify_init: untag_ip4 table create failed");
            s_untag_ip4_table = ~0;
        }
    }

    /* --- Untagged OTHER-slot table: match ethertype at offset 12 ---
     * l2-input-classify selects this slot for non-IPv4/IPv6 ethertypes
     * (LLDP 0x88CC, ARP, etc.).  Single LLDP session, no chain. */
    {
        uint8_t mask[16] = {0};
        mask[12] = 0xFF; mask[13] = 0xFF;

        if (vpp_classify_table_create(
                8 /*nbuckets*/, 4*1024 /*memory_size: 2 sessions*/,
                0 /*skip*/, 1 /*match_n_vectors*/,
                ~0 /*next_table=none*/,
                ~0 /*miss_next=continue*/,
                mask, 16, &s_untag_other_table) != 0) {
            SWSS_LOG_ERROR("l2_punt_classify_init: untag_other table create failed");
            return -1;
        }

        /* LLDP 0x88CC → redirect-punt (consume) */
        uint8_t m[16] = {0}; m[12] = 0x88; m[13] = 0xCC;
        vpp_classify_session_add(s_untag_other_table, s_punt_next_index,
                                 m, 16, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);

        /* 802.1Q 0x8100 → sonic-ext-l2-vlan-filter (ingress VLAN
         * filter). Runs at l2-input-classify, BEFORE l2-fwd/l2-flood.
         * The node accepts frames whose VID equals the access member's
         * own VLAN (popping the tag and re-bridging) and drops frames
         * carrying any other (unconfigured) VID, instead of letting the
         * tag-agnostic bridge domain flood them. */
        if (s_vlan_filter_next_index != ~0u) {
            uint8_t md[16] = {0}; md[12] = 0x81; md[13] = 0x00;
            vpp_classify_session_add(s_untag_other_table, s_vlan_filter_next_index,
                                     md, 16, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);
        }
    }

    /* --- Untagged OTHER-slot variant that ALSO punts broadcast ARP ---
     *
     * Bound to members of a VLAN with
     * SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE ==
     * SAI_VLAN_FLOOD_CONTROL_TYPE_NONE.
     *
     * This table *is* the implementation of that attribute: a classify
     * hit is terminal (l2-input-classify dispatches straight to the
     * session's next node, and the frame never reaches l2-flood), so
     * matching here both delivers the request to the control plane and
     * stops it reaching l2-flood.  That is exactly what the attribute
     * asks for, and it is why the BD's L2_FLOOD bit is left alone --
     * VPP shares that bit between broadcast and multicast, so clearing
     * it would also strip L2INPUT_FEAT_FWD from IPv6 ND and kill it at
     * feature-bitmap-drop, with no proxy-NDP in SONiC to answer in its
     * place.
     *
     * The effect mirrors the ASIC's SAI_HOSTIF_TRAP_TYPE_ARP_REQUEST,
     * exactly as the DHCP sessions above emulate SAI_PACKET_ACTION_TRAP.
     * linux-cp-punt delivers it to the member's LCP host tap, the kernel
     * bridge lifts it to the Vlan netdev, and proxy_arp answers there.
     *
     * Only dst=ff:ff:ff:ff:ff:ff is matched.  Unicast ARP (replies, and
     * requests aimed at a known MAC) is forwarded normally from the
     * L2FIB and is not broadcast in the first place, so there is no
     * reason to steal it from the data path.
     *
     * On miss this chains to s_untag_other_table so LLDP punt keeps
     * working while this table owns the untagged OTHER slot.
     *
     * A separate table -- rather than adding/removing an ARP session on
     * the shared LLDP table -- keeps the behavior per VLAN.  The classify
     * tables are global, but they are bound per interface and every
     * bridge member belongs to exactly one VLAN, so VLANs without proxy
     * ARP keep the LLDP-only table and continue to flood ARP normally.
     */
    {
        uint8_t mask[16] = {0};
        mask[0] = mask[1] = mask[2] = mask[3] = mask[4] = mask[5] = 0xFF;
        mask[12] = 0xFF; mask[13] = 0xFF;

        if (vpp_classify_table_create(
                8 /*nbuckets*/, 4*1024 /*memory_size: 1 session*/,
                0 /*skip*/, 1 /*match_n_vectors*/,
                s_untag_other_table /*next_table: chain to LLDP on miss*/,
                ~0 /*miss_next=continue*/,
                mask, 16, &s_untag_arp_table) != 0) {
            SWSS_LOG_ERROR("l2_punt_classify_init: untag_arp table create failed");
            s_untag_arp_table = ~0;
        } else {
            uint8_t m[16] = {0};
            m[0] = m[1] = m[2] = m[3] = m[4] = m[5] = 0xFF;
            m[12] = 0x08; m[13] = 0x06;        /* ARP */
            vpp_classify_session_add(s_untag_arp_table, untag_trap_next_index,
                                     m, 16, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);
        }
    }

    /* --- Untagged IP6-slot table: IPv6 multicast ---
     *
     * Bound to members of a VLAN with
     * SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE ==
     * SAI_VLAN_FLOOD_CONTROL_TYPE_NONE.  Like the ARP table above, this is
     * the implementation of the attribute rather than a workaround: the
     * classify hit is terminal, so the frame never reaches l2-flood and is
     * not delivered to the other bridge members, which is what "do not
     * flood unknown multicast" asks for.  Whether the control plane does
     * anything useful with the punted copy is a separate question -- the
     * flood suppression is required either way.
     *
     * Match is the 33:33 DA prefix, i.e. all IPv6 multicast (RFC 2464):
     * NS/DAD (33:33:ff:xx:xx:xx), RS (33:33:00:00:00:02), MLD and
     * all-nodes (33:33:00:00:00:01).
     *
     * The ethertype is deliberately NOT part of the match: this table is
     * bound to the IP6 slot, and l2-input-classify only selects that slot
     * for outer ethertype 0x86DD, so it is already implied.
     *
     * Deliberately scoped to IPv6 rather than "all multicast" (mask 0x01
     * on byte 0): there is no CoPP/policer on this path, so a multicast
     * data stream would reach the host tap at line rate.
     *
     * The IP6 slot carries nothing else, so no chaining is needed and the
     * LLDP/DHCP/ARP tables are untouched -- which is precisely why the
     * untagged IPv6 punt is fully independent of the untagged ARP punt.
     */
    {
        uint8_t mask[16] = {0};
        mask[0] = 0xFF; mask[1] = 0xFF;

        if (vpp_classify_table_create(
                8 /*nbuckets*/, 4*1024 /*memory_size: 1 session*/,
                0 /*skip*/, 1 /*match_n_vectors*/,
                ~0 /*next_table=none*/,
                ~0 /*miss_next=continue*/,
                mask, 16, &s_untag_ip6mc_table) != 0) {
            SWSS_LOG_ERROR("l2_punt_classify_init: untag_ip6mc table create failed");
            s_untag_ip6mc_table = ~0;
        } else {
            uint8_t m[16] = {0};
            m[0] = 0x33; m[1] = 0x33;          /* IPv6 multicast DA prefix */
            vpp_classify_session_add(s_untag_ip6mc_table, untag_trap_next_index,
                                     m, 16, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);
        }
    }

    /* --- Untagged IP6-slot table: DHCPv6 client multicast ---
     *
     * Bound to the IP6 slot of members whose VLAN does not punt all IPv6
     * multicast; s_untag_ip6mc_table punts DHCPv6 along with the rest of
     * 33:33.  Match is the destination MAC 33:33:00:01:00:02 (bytes 0..5),
     * see dhcp6_untag_match().  No chain on miss: other IPv6 traffic
     * continues on the L2 path.
     *
     * The session is added by l2_punt_dhcp6_sessions_set(), only while the
     * DHCPv6 trap action is not COPY.
     */
    {
        uint8_t mask[16] = {0};
        mask[0] = mask[1] = mask[2] = mask[3] = mask[4] = mask[5] = 0xFF;

        if (vpp_classify_table_create(
                8 /*nbuckets*/, 4*1024 /*memory_size: 1 session*/,
                0 /*skip*/, 1 /*match_n_vectors*/,
                ~0 /*next_table=none*/,
                ~0 /*miss_next=continue*/,
                mask, 16, &s_untag_dhcp6_table) != 0) {
            SWSS_LOG_ERROR("l2_punt_classify_init: untag_dhcp6 table create failed");
            s_untag_dhcp6_table = ~0;
        }
    }

    /* --- Tagged DHCPv6-over-.1Q table, the tail of the tagged chain ---
     *
     * Match span: 0..17 -> skip=0, match=2 (32-byte vector).
     *   bytes  0..5  -> dst MAC = 33:33:00:01:00:02
     *   bytes 16..17 -> inner ethertype = 0x86DD (IPv6)
     *
     * Created before s_tag_dhcp_table, which chains to it on miss, so every
     * tagged chain head ends here.  hit_next is sonic-ext-l2-trap-fixup (or
     * sonic-ext-l2-trap-learn) for the usual reason: a bridged sub-if has no
     * LCP pair.  The session is added by l2_punt_dhcp6_sessions_set().
     */
    if (s_trap_fixup_next_index != ~0u) {
        uint8_t mask[32] = {0};
        mask[0] = mask[1] = mask[2] = mask[3] = mask[4] = mask[5] = 0xFF;
        mask[16] = 0xFF; mask[17] = 0xFF;

        if (vpp_classify_table_create(
                8 /*nbuckets*/, 4*1024 /*memory_size: 1 session*/,
                0 /*skip*/, 2 /*match_n_vectors*/,
                ~0 /*next_table=none*/,
                ~0 /*miss_next=continue*/,
                mask, 32, &s_tag_dhcp6_table) != 0) {
            SWSS_LOG_ERROR("l2_punt_classify_init: tag_dhcp6 table create failed");
            s_tag_dhcp6_table = ~0;
        }
    }

    /* --- Tagged DHCP table.  Frame at l2-input-classify on a tagged
     *     sub-if still carries the outer 802.1Q tag (VTR pop has not
     *     yet run), so all post-L2 offsets shift by +4.
     *
     * Match span: 0..41  -> skip=0, match=3 (48-byte vector).
     *   bytes  0..5   -> dst MAC = ff:ff:ff:ff:ff:ff
     *   bytes 16..17  -> inner ethertype = 0x0800
     *   byte  27      -> IP protocol = UDP (= 14 + 4 vlan + 9)
     *   bytes 40..41  -> UDP dport (67); sport (bytes 38..39) NOT matched
     *
     * Tagged hit_next is sonic-ext-l2-trap-fixup (NOT linux-cp-punt
     * directly): VLIB_RX is the sub-if (e.g. Ethernet0.10), which has
     * no LCP pair for a bridged sub-if, so linux-cp-punt would drop
     * the frame.  The fixup node rewrites VLIB_RX to the parent phys
     * (Ethernet0), which always has an LCP pair.  Skip table install
     * if the fixup node is not registered (untagged DHCP still works).
     * With l2-trap-learn on, hit_next is sonic-ext-l2-trap-learn, which
     * hands its copy of the frame to the fixup node -- here and for the
     * tagged ARP and IPv6 multicast tables below.
     *
     * As for the untagged table, the session (dhcp_tag_match()) is added
     * by l2_punt_dhcp_sessions_set().  The table itself is created either
     * way, because the ARP and IPv6-multicast tables chain to it.  On miss
     * it chains to s_tag_dhcp6_table.
     */
    if (s_trap_fixup_next_index != ~0u) {
        uint8_t mask[48] = {0};
        mask[0] = mask[1] = mask[2] = mask[3] = mask[4] = mask[5] = 0xFF;
        mask[16] = 0xFF; mask[17] = 0xFF;
        mask[27] = 0xFF;
        mask[40] = 0xFF; mask[41] = 0xFF;        /* UDP dport only (sport ignored) */

        if (vpp_classify_table_create(
                8, 4*1024 /*memory_size: 1 session*/,
                0 /*skip*/, 3 /*match_n_vectors*/,
                s_tag_dhcp6_table /*next_table: chain to DHCPv6 on miss*/,
                ~0 /*miss_next*/,
                mask, 48, &s_tag_dhcp_table) != 0) {
            SWSS_LOG_ERROR("l2_punt_classify_init: tag_dhcp table create failed");
            s_tag_dhcp_table = ~0;
        }
    }

    /* --- Tagged broadcast-ARP-over-.1Q table (proxy-ARP VLANs only) ---
     *
     * Same purpose as s_untag_arp_table, for tagged members.  At
     * l2-input-classify the frame still carries the outer 802.1Q tag
     * (VTR pop has not run yet), so the inner ethertype sits at 16..17.
     *
     * Match span: 0..17 -> skip=0, match=2 (32-byte vector).
     *   bytes  0..5  -> dst MAC = ff:ff:ff:ff:ff:ff
     *   bytes 16..17 -> inner ethertype = 0x0806 (ARP)
     *
     * Chains to s_tag_dhcp_table on miss so tagged DHCPv4 punt keeps
     * working while this table owns the tagged OTHER slot.
     *
     * hit_next is sonic-ext-l2-trap-fixup, not linux-cp-punt: a bridged
     * sub-if has no LCP pair, so VLIB_RX must first be rewritten to the
     * parent phys (same constraint as tagged DHCP above).
     */
    if (s_trap_fixup_next_index != ~0u) {
        uint8_t mask[32] = {0};
        mask[0] = mask[1] = mask[2] = mask[3] = mask[4] = mask[5] = 0xFF;
        mask[16] = 0xFF; mask[17] = 0xFF;

        if (vpp_classify_table_create(
                8 /*nbuckets*/, 4*1024 /*memory_size: 1 session*/,
                0 /*skip*/, 2 /*match_n_vectors*/,
                s_tag_dhcp_table /*next_table: chain to DHCP on miss*/,
                ~0 /*miss_next=continue*/,
                mask, 32, &s_tag_arp_table) != 0) {
            SWSS_LOG_ERROR("l2_punt_classify_init: tag_arp table create failed");
            s_tag_arp_table = ~0;
        } else {
            uint8_t m[32] = {0};
            m[0] = m[1] = m[2] = m[3] = m[4] = m[5] = 0xFF;
            m[16] = 0x08; m[17] = 0x06;
            vpp_classify_session_add(s_tag_arp_table, tag_trap_next_index,
                                     m, 32, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);
        }
    }

    /* --- Tagged IPv6-multicast-over-.1Q tables ---
     *
     * Same purpose as s_untag_ip6mc_table, for tagged members.  A tagged
     * frame has outer ethertype 0x8100, so it lands in the OTHER slot
     * rather than the IP6 slot and has to share the tagged miss-chain with
     * the ARP and DHCP tables.
     *
     * Because next_table_index is fixed when a table is created, and the
     * ARP punt can be on or off independently of this one, two variants
     * are built so l2_punt_classify_apply() can pick a head that produces
     * the right chain:
     *
     *     s_tag_ip6mc_table      -> s_tag_arp_table -> s_tag_dhcp_table
     *     s_tag_ip6mc_only_table ->                    s_tag_dhcp_table
     *
     * They are otherwise identical (same mask, same session).
     *
     * Match span: 0..17 -> skip=0, match=2 (32-byte vector).
     *   bytes  0..1  -> dst MAC prefix = 33:33
     *   bytes 16..17 -> inner ethertype = 0x86DD (IPv6)
     * Unlike the untagged case the ethertype IS matched here, because the
     * OTHER slot carries every tagged frame regardless of inner protocol.
     *
     * hit_next is sonic-ext-l2-trap-fixup for the usual reason: a bridged
     * sub-if has no LCP pair.
     */
    if (s_trap_fixup_next_index != ~0u) {
        uint8_t mask[32] = {0};
        mask[0] = 0xFF; mask[1] = 0xFF;
        mask[16] = 0xFF; mask[17] = 0xFF;

        uint8_t m[32] = {0};
        m[0] = 0x33; m[1] = 0x33;
        m[16] = 0x86; m[17] = 0xDD;

        struct {
            uint32_t next_table;
            uint32_t *out;
            const char *name;
        } variants[] = {
            { s_tag_arp_table,  &s_tag_ip6mc_table,      "tag_ip6mc"      },
            { s_tag_dhcp_table, &s_tag_ip6mc_only_table, "tag_ip6mc_only" },
        };

        for (auto &v: variants) {
            if (vpp_classify_table_create(
                    8 /*nbuckets*/, 4*1024 /*memory_size: 1 session*/,
                    0 /*skip*/, 2 /*match_n_vectors*/,
                    v.next_table,
                    ~0 /*miss_next=continue*/,
                    mask, 32, v.out) != 0) {
                SWSS_LOG_ERROR("l2_punt_classify_init: %s table create failed", v.name);
                *v.out = ~0;
            } else {
                vpp_classify_session_add(*v.out, tag_trap_next_index,
                                         m, 32, 0, 0, SAIVS_CLASSIFY_ACTION_NONE);
            }
        }
    }

    s_l2_punt_classify_inited = true;
    SWSS_LOG_NOTICE("L2 punt classify tables initialized: "
                    "untag_ip4=%u untag_other=%u untag_arp=%u untag_ip6mc=%u "
                    "untag_dhcp6=%u tag_dhcp6=%u "
                    "tag_dhcp=%u tag_arp=%u tag_ip6mc=%u tag_ip6mc_only=%u "
                    "punt_next=%u trap_fixup_next=%u trap_learn_next=%u "
                    "vlan_filter_next=%u",
                    s_untag_ip4_table, s_untag_other_table, s_untag_arp_table,
                    s_untag_ip6mc_table, s_untag_dhcp6_table, s_tag_dhcp6_table,
                    s_tag_dhcp_table, s_tag_arp_table, s_tag_ip6mc_table,
                    s_tag_ip6mc_only_table,
                    s_punt_next_index, s_trap_fixup_next_index, s_trap_learn_next_index,
                    s_vlan_filter_next_index);
    return 0;
}

/*
 * punt_arp and punt_ip6mc select the punting variants of the classify tables.
 * They are independent knobs driven by two independent SAI attributes:
 *
 *   punt_arp   <- SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE        == NONE
 *   punt_ip6mc <- SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE == NONE
 *
 * A classify hit is terminal -- l2-input-classify dispatches straight to the
 * session's next node, and the frame never reaches l2-flood -- so each punt
 * suppresses flooding for its own traffic class without affecting the other,
 * and without touching the bridge domain's shared L2_FLOOD bit.  See the
 * s_untag_arp_table and s_untag_ip6mc_table comments in
 * l2_punt_classify_init().
 *
 * punt_dhcp and punt_dhcp6 are switch-wide rather than per VLAN: they are
 * false while the SAI_HOSTIF_TRAP_TYPE_DHCP and SAI_HOSTIF_TRAP_TYPE_DHCPV6
 * actions, respectively, are COPY.  They are applied to the shared DHCP
 * tables, not by picking a table here, so every member's chain stays as it
 * is.
 */
static int l2_punt_classify_apply(const char *hwif_name, bool is_tagged,
                                  bool punt_arp, bool punt_ip6mc, bool punt_dhcp,
                                  bool punt_dhcp6)
{
    SWSS_LOG_ENTER();
    if (l2_punt_classify_init() != 0) {
        SWSS_LOG_ERROR("l2_punt_classify_apply: init failed for %s", hwif_name);
        return -1;
    }

    l2_punt_dhcp_sessions_set(punt_dhcp);
    l2_punt_dhcp6_sessions_set(punt_dhcp6);

    /* Tagged frames carry outer ethertype 0x8100, so they all land in the
     * OTHER slot and every tagged punt has to share one miss-chain.
     * Untagged frames carry the inner ethertype on the wire, so DHCPv4
     * (0x0800) lands in the IP4 slot, IPv6 (0x86DD) in the IP6 slot and
     * LLDP (0x88CC) in the OTHER slot -- three separate slots, so the
     * untagged punts do not interact at all.  The IP6 slot holds the
     * DHCPv6 table unless all IPv6 multicast, DHCPv6 included, is punted. */
    uint32_t ip4_tbl = is_tagged ? (uint32_t)~0u : s_untag_ip4_table;
    uint32_t ip6_tbl = is_tagged ? (uint32_t)~0u
        : (punt_ip6mc && s_untag_ip6mc_table != ~0u) ? s_untag_ip6mc_table
        : s_untag_dhcp6_table;
    uint32_t other_tbl;

    bool arp_ok   = false;
    bool ip6mc_ok = false;

    if (is_tagged) {
        /* Pick the chain head that yields the requested combination:
         *   ip6mc + arp -> s_tag_ip6mc_table      -> arp -> dhcp
         *   ip6mc only  -> s_tag_ip6mc_only_table ->        dhcp
         *   arp only    -> s_tag_arp_table        ->        dhcp
         *   neither     -> s_tag_dhcp_table
         * Falling back to a shorter chain when a table failed to create
         * degrades to "not punted" for that class, never to a wrong one. */
        if (punt_ip6mc && punt_arp && s_tag_ip6mc_table != ~0u && s_tag_arp_table != ~0u) {
            other_tbl = s_tag_ip6mc_table;
            arp_ok = ip6mc_ok = true;
        } else if (punt_ip6mc && !punt_arp && s_tag_ip6mc_only_table != ~0u) {
            other_tbl = s_tag_ip6mc_only_table;
            ip6mc_ok = true;
        } else if (punt_arp && s_tag_arp_table != ~0u) {
            other_tbl = s_tag_arp_table;
            arp_ok = true;
        } else if (punt_ip6mc && s_tag_ip6mc_only_table != ~0u) {
            other_tbl = s_tag_ip6mc_only_table;
            ip6mc_ok = true;
        } else {
            other_tbl = s_tag_dhcp_table;
        }
    } else {
        /* s_untag_arp_table chains to s_untag_other_table (LLDP) on miss. */
        if (punt_arp && s_untag_arp_table != ~0u) {
            other_tbl = s_untag_arp_table;
            arp_ok = true;
        } else {
            other_tbl = s_untag_other_table;
        }
        ip6mc_ok = (ip6_tbl != ~0u && ip6_tbl == s_untag_ip6mc_table);
    }

    if (punt_arp && !arp_ok) {
        SWSS_LOG_WARN("l2_punt_classify_apply: ARP punt requested for %s but no "
                      "suitable ARP table is available; broadcast ARP will keep "
                      "flooding", hwif_name);
    }

    if (punt_ip6mc && !ip6mc_ok) {
        SWSS_LOG_WARN("l2_punt_classify_apply: IPv6 multicast punt requested for %s "
                      "but no suitable table is available; IPv6 multicast will keep "
                      "flooding", hwif_name);
    }

    int rc = vpp_classify_set_interface_l2_tables(
        hwif_name, ip4_tbl, ip6_tbl, other_tbl, true /*is_input*/);
    if (rc == 0) {
        SWSS_LOG_NOTICE("l2_punt_classify_apply: %s tagged=%d punt_arp=%d punt_ip6mc=%d "
                        "ip4=%u ip6=%u other=%u",
                        hwif_name, is_tagged, punt_arp, punt_ip6mc,
                        ip4_tbl, ip6_tbl, other_tbl);
    } else {
        SWSS_LOG_ERROR("l2_punt_classify_apply: set_interface_l2_tables failed(%d) for %s",
                       rc, hwif_name);
    }
    return rc;
}

static int l2_punt_classify_remove(const char *hwif_name)
{
    SWSS_LOG_ENTER();
    /* Detach all tables from the interface */
    return vpp_classify_set_interface_l2_tables(
        hwif_name, ~0, ~0, ~0, true /*is_input*/);
}

/*
 * Switches DHCPv4 client broadcasts between absent, TRAP (punt, no flood),
 * and COPY (flood, and the CPU gets the BVI's copy). An active trap also
 * makes 255.255.255.255 a local receive for DHCP arriving on a routed port.
 */
sai_status_t SwitchVpp::vpp_set_dhcp_trap_state(
        _In_ bool active,
        _In_ bool copy)
{
    SWSS_LOG_ENTER();

    const bool active_changed = active != m_dhcp_trap_active;
    const bool copy_changed = copy != m_dhcp_trap_copy;

    if (!active_changed && !copy_changed)
    {
        return SAI_STATUS_SUCCESS;
    }

    if (active_changed)
    {
        std::set<uint32_t> vrfs;
        std::vector<uint32_t> applied;

        for (const auto &kv : vrf_objMap)
        {
            if (kv.second)
            {
                vrfs.insert(kv.second->m_vrf_id);
            }
        }

        for (uint32_t vrf_id : vrfs)
        {
            if (vpp_ip4_limited_broadcast_receive(vrf_id, active) != 0)
            {
                for (auto it = applied.rbegin(); it != applied.rend(); ++it)
                {
                    if (vpp_ip4_limited_broadcast_receive(*it, m_dhcp_trap_active) != 0)
                    {
                        SWSS_LOG_ERROR("Failed to restore DHCPv4 receive state in VRF %u", *it);
                    }
                }
                return SAI_STATUS_FAILURE;
            }
            applied.push_back(vrf_id);
        }
    }

    if (copy_changed)
    {
        l2_punt_dhcp_sessions_set(!copy);
    }

    m_dhcp_trap_active = active;
    m_dhcp_trap_copy = copy;

    SWSS_LOG_NOTICE("DHCP hostif trap state %s: DHCPv4 client broadcasts are %s",
            active ? (copy ? "COPY" : "TRAP") : "absent",
            active ? (copy ? "flooded in their VLAN and copied to the CPU"
                           : "trapped on VLAN members and received on routed RIFs")
                   : "not received on routed RIFs");

    return SAI_STATUS_SUCCESS;
}

/*
 * Switches DHCPv6 client multicast between TRAP (punt at the VLAN member, no
 * flood) and COPY (flood, and the CPU gets the BVI's copy through the
 * ff02::1:2 route on every BVI).  See the s_dhcp6_member_sessions comment.
 */
sai_status_t SwitchVpp::vpp_set_dhcp6_trap_state(
        _In_ bool active,
        _In_ bool copy)
{
    SWSS_LOG_ENTER();

    if (active == m_dhcp6_trap_active && copy == m_dhcp6_trap_copy)
    {
        return SAI_STATUS_SUCCESS;
    }

    struct RouteTransition
    {
        std::string hwif;
        bool old_receive;
        bool new_receive;
    };

    std::vector<RouteTransition> transitions;

    auto routePresent = [this](const std::string &hwif) {
        for (const auto &table : m_dhcp6_mroute_ifaces)
        {
            if (table.second.count(hwif) != 0)
            {
                return true;
            }
        }
        return false;
    };

    auto rifs = m_objectHash.find(SAI_OBJECT_TYPE_ROUTER_INTERFACE);

    if (rifs != m_objectHash.end())
    {
        for (auto &kv : rifs->second)
        {
            auto type = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first, SAI_ROUTER_INTERFACE_ATTR_TYPE);
            if (type == nullptr)
            {
                continue;
            }

            auto admin_v6 = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first,
                    SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE);
            bool receive = active &&
                (admin_v6 == nullptr || admin_v6->value.booldata);
            std::string hwif;

            if (type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_VLAN)
            {
                auto vlan = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first,
                        SAI_ROUTER_INTERFACE_ATTR_VLAN_ID);
                if (vlan == nullptr)
                {
                    continue;
                }
                auto vid = stored_attr(SAI_OBJECT_TYPE_VLAN,
                        sai_serialize_object_id(vlan->value.oid),
                        SAI_VLAN_ATTR_VLAN_ID);
                if (vid == nullptr)
                {
                    continue;
                }
                hwif = VppVlanInterface::hwifNameFor(vid->value.u16);
                receive = receive && copy;
            }
            else if (type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_PORT ||
                     type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
            {
                auto port = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first,
                        SAI_ROUTER_INTERFACE_ATTR_PORT_ID);
                if (port == nullptr)
                {
                    continue;
                }
                uint16_t vlan_id = 0;
                if (type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
                {
                    auto vlan = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first,
                            SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID);
                    if (vlan == nullptr)
                    {
                        continue;
                    }
                    vlan_id = vlan->value.u16;
                }
                hwif = m_ifaceRegistry.resolveHwIfName(port->value.oid, vlan_id);
            }

            if (!hwif.empty())
            {
                bool old_receive = routePresent(hwif);
                if (old_receive != receive)
                {
                    transitions.push_back({hwif, old_receive, receive});
                }
            }
        }
    }

    const bool old_sessions = s_dhcp6_member_sessions;
    // With no DHCPv6 trap, preserve normal bridge flooding without punting a
    // member copy to the CPU. Member classifier sessions emulate TRAP only.
    const bool new_sessions = active && !copy;
    bool sessions_changed = false;
    std::vector<RouteTransition> applied;

    auto rollbackRoutes = [this, &applied]() {
        for (auto it = applied.rbegin(); it != applied.rend(); ++it)
        {
            if (vpp_dhcp6_mroute(it->hwif.c_str(), it->old_receive) != 0)
            {
                SWSS_LOG_ERROR("Failed to restore DHCPv6 receive state on %s",
                               it->hwif.c_str());
            }
        }
    };

    auto applyRoutes = [this, &transitions, &applied]() {
        for (const auto &transition : transitions)
        {
            if (vpp_dhcp6_mroute(transition.hwif.c_str(), transition.new_receive) != 0)
            {
                return false;
            }
            applied.push_back(transition);
        }
        return true;
    };

    /* Entering COPY must establish every receive path before member trapping
     * is removed. All other transitions install the member trap first and
     * then remove or add receive paths. Either order is rolled back on error. */
    const bool routes_first = copy && !m_dhcp6_trap_copy;

    if (routes_first)
    {
        if (!applyRoutes())
        {
            rollbackRoutes();
            return SAI_STATUS_FAILURE;
        }

        if (old_sessions != new_sessions)
        {
            if (l2_punt_dhcp6_sessions_set(new_sessions) != 0)
            {
                rollbackRoutes();
                return SAI_STATUS_FAILURE;
            }
            sessions_changed = true;
        }
    }
    else
    {
        if (old_sessions != new_sessions)
        {
            if (l2_punt_dhcp6_sessions_set(new_sessions) != 0)
            {
                return SAI_STATUS_FAILURE;
            }
            sessions_changed = true;
        }

        if (!applyRoutes())
        {
            rollbackRoutes();
            if (sessions_changed && l2_punt_dhcp6_sessions_set(old_sessions) != 0)
            {
                SWSS_LOG_ERROR("Failed to restore DHCPv6 member sessions");
            }
            return SAI_STATUS_FAILURE;
        }
    }

    m_dhcp6_trap_active = active;
    m_dhcp6_trap_copy = copy;

    SWSS_LOG_NOTICE("DHCPv6 hostif trap state %s: DHCPv6 client multicast is %s",
            active ? (copy ? "COPY" : "TRAP") : "absent",
            active ? (copy ? "flooded in its VLAN and copied to the CPU"
                           : "trapped on VLAN members and received on routed RIFs")
                   : "not received on routed RIFs");

    return SAI_STATUS_SUCCESS;
}

/*
 * The route goes in the accepting interface's own IPv6 table. In particular,
 * a BVI is bound to its router interface's VRF for IPv4 only.
 */
int SwitchVpp::vpp_dhcp6_mroute(
        _In_ const char *accept_hwif,
        _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    static const uint8_t all_dhcp_relay_agents_and_servers[16] = {
        0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0, 0x02 };

    uint32_t table_id = 0;
    auto table = m_dhcp6_mroute_ifaces.end();

    if (!is_add)
    {
        for (auto it = m_dhcp6_mroute_ifaces.begin();
                it != m_dhcp6_mroute_ifaces.end(); ++it)
        {
            if (it->second.count(accept_hwif) != 0)
            {
                table = it;
                table_id = it->first;
                break;
            }
        }
        if (table == m_dhcp6_mroute_ifaces.end())
        {
            return 0;
        }
    }
    else if (get_interface_vrf(accept_hwif, true, &table_id) != 0)
    {
        SWSS_LOG_ERROR("Failed to get the IPv6 table of %s", accept_hwif);
        return -1;
    }

    if (is_add)
    {
        table = m_dhcp6_mroute_ifaces.find(table_id);
    }
    bool present = table != m_dhcp6_mroute_ifaces.end() &&
        table->second.count(accept_hwif) != 0;
    if (present == is_add)
    {
        return 0;
    }

    size_t owners = table == m_dhcp6_mroute_ifaces.end() ? 0 : table->second.size();
    bool with_local_path = is_add ? owners == 0 : owners == 1;
    int ret = ip6_mroute_local_add_del(table_id, all_dhcp_relay_agents_and_servers, 128,
                                       accept_hwif, with_local_path, is_add);

    if (ret != 0)
    {
        SWSS_LOG_ERROR("Failed to %s ff02::1:2/128 on %s in IPv6 table %u (ret %d)",
                is_add ? "add" : "remove", accept_hwif, table_id, ret);
    }
    else
    {
        if (is_add)
        {
            m_dhcp6_mroute_ifaces[table_id].insert(accept_hwif);
        }
        else
        {
            table->second.erase(accept_hwif);
            if (table->second.empty())
            {
                m_dhcp6_mroute_ifaces.erase(table);
            }
        }

        SWSS_LOG_NOTICE("%s ff02::1:2/128 accepting on %s and forwarding to local in IPv6 table %u",
                is_add ? "Added" : "Removed", accept_hwif, table_id);
    }

    return ret;
}

/**
 * @brief FDB_ENTRY FLUSH Modes.
 */
 typedef enum _fdb_flush_mode_t
 {
     FLUSH_BY_INTERFACE = 1, /* Flushing DYNAMIC FDB_ENTRY on Interface */
     FLUSH_BY_BD_ID = 2,     /* Flushing DYNAMIC FDB_ENTRY on Bridge */
     FLUSH_ALL = 4,          /* Flushing all DYNAMIC FDB_ENTRY on all */
 } fdb_flush_mode;

// utility function to check whether a bridge port is of type TUNNEL
bool SwitchVpp::is_tunnel_bridge_port(
        _In_ sai_object_id_t br_port_id)
{
    SWSS_LOG_ENTER();

    try
    {
        auto br_port_attrs = m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT)
                                         .at(sai_serialize_object_id(br_port_id));

        auto meta = sai_metadata_get_attr_metadata(
                        SAI_OBJECT_TYPE_BRIDGE_PORT, SAI_BRIDGE_PORT_ATTR_TYPE);

        auto it = br_port_attrs.find(meta->attridname);

        if (it != br_port_attrs.end() &&
            it->second->getAttr()->value.s32 == SAI_BRIDGE_PORT_TYPE_TUNNEL)
        {
            return true;
        }
    }
    catch (const std::exception &e)
    {
        SWSS_LOG_WARN("is_tunnel_bridge_port: exception for %s: %s",
                sai_serialize_object_id(br_port_id).c_str(), e.what());
    }

    return false;
}

sai_status_t SwitchVpp::createVlanMember(
        _In_ sai_object_id_t object_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(object_id);

    CHECK_STATUS(create_internal(SAI_OBJECT_TYPE_VLAN_MEMBER, sid, switch_id, attr_count, attr_list));

    sai_status_t status = vpp_create_vlan_member(attr_count, attr_list);
    if (status != SAI_STATUS_SUCCESS)
    {
        remove_internal(SAI_OBJECT_TYPE_VLAN_MEMBER, sid);
    }
    return status;

}

/*
 * Resolves SAI_BRIDGE_PORT_ATTR_PORT_ID on a bridge port.
 *
 * Every caller used to open-code this as
 *
 *     m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).at(serialized_oid)
 *         [meta->attridname]->getAttr()->value.oid
 *
 * which is unsafe twice over: .at() throws std::out_of_range if the bridge
 * port is not in the store, and operator[] default-inserts a null attribute
 * that is then dereferenced. Going through SaiObject turns both into plain
 * error returns.
 *
 * Note that tunnel bridge ports have no port id at all, so callers are still
 * expected to filter them out with is_tunnel_bridge_port() first rather than
 * relying on the error path here.
 */
bool SwitchVpp::bridge_port_to_port_id(
        _In_ sai_object_id_t br_port_oid,
        _Out_ sai_object_id_t &port_id)
{
    SWSS_LOG_ENTER();

    port_id = SAI_NULL_OBJECT_ID;

    auto br_port = get_sai_object(SAI_OBJECT_TYPE_BRIDGE_PORT,
            sai_serialize_object_id(br_port_oid));

    if (!br_port)
    {
        SWSS_LOG_ERROR("bridge port %s not found",
                sai_serialize_object_id(br_port_oid).c_str());
        return false;
    }

    sai_attribute_t attr;
    attr.id = SAI_BRIDGE_PORT_ATTR_PORT_ID;

    if (br_port->get_attr(attr) != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_BRIDGE_PORT_ATTR_PORT_ID is not present on bridge port %s",
                sai_serialize_object_id(br_port_oid).c_str());
        return false;
    }

    port_id = attr.value.oid;

    return true;
}

sai_status_t SwitchVpp::vpp_create_vlan_member(
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    sai_object_id_t br_port_id;

    //find sw_if_index for given l2 interface
    auto attr_type = sai_metadata_get_attr_by_id(SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID, attr_count, attr_list);

    if (attr_type == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID was not passed");

        return SAI_STATUS_FAILURE;
    }

    br_port_id = attr_type->value.oid;
    sai_object_type_t obj_type = objectTypeQuery(br_port_id);

    if (obj_type != SAI_OBJECT_TYPE_BRIDGE_PORT)
    {
        SWSS_LOG_ERROR("SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID=%s expected to be BRIDGE PORT but is: %s",
                sai_serialize_object_id(br_port_id).c_str(),
                sai_serialize_object_type(obj_type).c_str());

        return SAI_STATUS_FAILURE;
    }

    // Skip VPP operations for tunnel bridge ports -- they have no physical port
    if (is_tunnel_bridge_port(br_port_id))
    {
        SWSS_LOG_NOTICE("Skipping VLAN member VPP create for tunnel bridge port %s",
                sai_serialize_object_id(br_port_id).c_str());
        return SAI_STATUS_SUCCESS;
    }

    std::string hwif_str;

    sai_object_id_t port_id;

    if (!bridge_port_to_port_id(br_port_id, port_id))
    {
        return SAI_STATUS_FAILURE;
    }

    obj_type = objectTypeQuery(port_id);

    if (obj_type != SAI_OBJECT_TYPE_PORT && obj_type != SAI_OBJECT_TYPE_LAG )
    {
        SWSS_LOG_NOTICE("SAI_BRIDGE_PORT_ATTR_PORT_ID=%s expected to be PORT or LAG but is: %s",
                sai_serialize_object_id(port_id).c_str(),
                sai_serialize_object_type(obj_type).c_str());
        return SAI_STATUS_FAILURE;
    }

    hwif_str = m_ifaceRegistry.resolveHwIfName(port_id, 0);

    if (hwif_str.empty())
    {
        SWSS_LOG_NOTICE("No VPP interface found for bridge port id :%s",
                sai_serialize_object_id(br_port_id).c_str());
        return SAI_STATUS_FAILURE;
    }

    const char *hwifname = hwif_str.c_str();

    auto attr_vlan_member = sai_metadata_get_attr_by_id(SAI_VLAN_MEMBER_ATTR_VLAN_ID, attr_count, attr_list);

    sai_object_id_t vlan_oid;

    if (attr_vlan_member == NULL)
    {
	    SWSS_LOG_NOTICE("attr SAI_VLAN_MEMBER_ATTR_VLAN_ID was not passed");
	    return SAI_STATUS_FAILURE;
    } else {
	    vlan_oid = attr_vlan_member->value.oid;
    }
    auto attr_vlanid_map = m_objectHash.at(SAI_OBJECT_TYPE_VLAN).at(sai_serialize_object_id(vlan_oid));
    auto md_vlan_id = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_VLAN, SAI_VLAN_ATTR_VLAN_ID);
    auto vlan_id =  attr_vlanid_map.at(md_vlan_id->attridname)->getAttr()->value.u16;

    if (vlan_id == 0)
    {
        SWSS_LOG_NOTICE("attr VLAN object id  was not passed");
        return SAI_STATUS_FAILURE;
    }

    uint32_t bridge_id = (uint32_t)vlan_id;
    auto attr_tag_mode = sai_metadata_get_attr_by_id(SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE, attr_count, attr_list);
    uint32_t tagging_mode = 0;
    const char *hw_ifname;
    char host_subifname[32];

    /* Whether VPP has another member of the VLAN in its bridge domain already */
    bool bd_has_member = m_ifaceRegistry.collectMemberBdIds().count(bridge_id) != 0;

    /* If this VLAN already has flood suppression configured, the new member
     * must join with the matching punting classify tables so its broadcast
     * ARP / IPv6 multicast is punted rather than flooded to the other
     * members. */
    bool punt_arp = vlan_flood_punt_enabled(
            vlan_oid, SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE);
    bool punt_ip6mc = vlan_flood_punt_enabled(
            vlan_oid, SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE);

    if (attr_tag_mode == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_MEMBER_ATTR_VLAN_ID was not passed");
        return SAI_STATUS_FAILURE;
    }

    tagging_mode = attr_tag_mode->value.u32;

    if (tagging_mode == SAI_VLAN_TAGGING_MODE_TAGGED)
    {
        /*
         create vpp subinterface and set it as bridge port
        */
        snprintf(host_subifname, sizeof(host_subifname), "%s.%u", hwifname, vlan_id);

        /* lcp-auto-subint creates the host tap automatically */
        if (create_vlan_sub_interface(hwifname, vlan_id, vlan_id) != 0)
        {
            return SAI_STATUS_FAILURE;
        }

        {
            auto parent_rec = m_ifaceRegistry.findByHwif(hwifname);

            if (!parent_rec || !m_ifaceRegistry.addSubInterface(parent_rec, vlan_id,
                    static_cast<uint16_t>(vlan_id)))
            {
                delete_sub_interface(hwifname, vlan_id);
                return SAI_STATUS_FAILURE;
            }
        }

        hw_ifname = host_subifname;

        // Keep the member down until its forwarding and inherited ACL policy
        // are ready. A failed bind must not expose an unfiltered VLAN member.
        auto rollback_member = [&]() {
            m_sub_if_admin_up_pending.erase(hw_ifname);
            interface_set_state(hw_ifname, false);
            aclRemoveInterfacePolicy(hw_ifname);
            aclRemoveInterfacePbh(hw_ifname);
            set_sw_interface_l2_bridge(hw_ifname, bridge_id, false, VPP_API_PORT_TYPE_NORMAL);
            swif_bdid_untrack(hw_ifname);
            if (delete_sub_interface(hwifname, vlan_id) == 0)
            {
                aclForgetInterfacePolicy(hw_ifname);
                m_ifaceRegistry.remove(hw_ifname);
                m_sub_if_admin_up_pending.erase(hw_ifname);
            }
        };

        if (set_sw_interface_l2_bridge(hw_ifname, bridge_id, true, VPP_API_PORT_TYPE_NORMAL) != 0)
        {
            rollback_member();
            return SAI_STATUS_FAILURE;
        }

        swif_bdid_track(hw_ifname, bridge_id);

        /* Strip the outer 802.1Q tag on ingress to the BD; VPP pushes
         * it back on egress symmetrically. Required so the BD/BVI
         * sees untagged frames and ip4-dvr-reinject does not deliver
         * tagged frames to the LCP host tap.
         */
        {
            vpp_l2_vtr_op_t vtr_op = L2_VTR_POP_1;
            vpp_vlan_type_t push_dot1q = VLAN_DOT1Q;
            uint32_t tag1 = (uint32_t)vlan_id;
            uint32_t tag2 = ~0;
            if (set_l2_interface_vlan_tag_rewrite(hw_ifname, tag1, tag2, push_dot1q, vtr_op) != 0)
            {
                rollback_member();
                return SAI_STATUS_FAILURE;
            }
        }

        if (aclInheritInterfacePolicy(hwifname, hw_ifname) != SAI_STATUS_SUCCESS)
        {
            rollback_member();
            return SAI_STATUS_FAILURE;
        }

        // Set interface state up, or once the parent is up if it isn't yet.
        // The inherited policy is ready before either activation path.
        vpp_set_sub_interface_state(hw_ifname, true);

        /* Enable L2 classify-based punt on the sub-interface so control
         * protocols (LLDP, LACP, ARP, DHCP) are punted/copied to the
         * LCP host tap.  Tagged frames still carry the 802.1Q header
         * when l2-input-classify runs (VTR has not yet stripped it).
         *
         * Treated as best-effort: on failure the member still comes
         * up, but control-plane punt on this member is not enabled.
         */
        if (l2_punt_classify_apply(hw_ifname, true /*tagged*/, punt_arp, punt_ip6mc,
                                   !m_dhcp_trap_copy,
                                   m_dhcp6_trap_active && !m_dhcp6_trap_copy) != 0) {
            SWSS_LOG_WARN("l2_punt_classify_apply failed for tagged member %s (vlan %u)",
                          hw_ifname, vlan_id);
        }
    }
    else if (tagging_mode == SAI_VLAN_TAGGING_MODE_UNTAGGED)
    {
        hw_ifname = hwifname;

        //Create bridge and set the l2 port
        set_sw_interface_l2_bridge(hw_ifname,bridge_id, true, VPP_API_PORT_TYPE_NORMAL);

        swif_bdid_track(hw_ifname, bridge_id);

        // Untagged BD member: do NOT install an input tag-rewrite on
        // the phy. The wire frame is untagged and must remain untagged
        // through l2-input/BD/BVI; otherwise ip4-dvr-reinject will
        // egress LCP traffic with a stale 802.1Q tag.

        /* Enable L2 classify-based punt on the parent so control
         * protocols (LLDP, LACP, ARP, DHCP) arriving on the parent
         * are punted/copied to the LCP host tap.
         *
         * Treated as best-effort; see the tagged branch above.
         */
        if (l2_punt_classify_apply(hw_ifname, false /*untagged*/, punt_arp, punt_ip6mc,
                                   !m_dhcp_trap_copy,
                                   m_dhcp6_trap_active && !m_dhcp6_trap_copy) != 0) {
            SWSS_LOG_WARN("l2_punt_classify_apply failed for untagged member %s (vlan %u)",
                          hw_ifname, vlan_id);
        }
    }
    else {
        SWSS_LOG_ERROR("Tagging Mode %d not implemented", tagging_mode);
        return SAI_STATUS_FAILURE;
    }

    /* The bridge domain can have any MAC age when the first member joins:
     * VPP keeps the one of a VLAN with a router interface, with its MAC age,
     * when the last member leaves, and creates one in the slot of a deleted
     * bridge domain without resetting its MAC age */
    vpp_apply_fdb_aging_time(bridge_id, bd_has_member);

    local_fdb_resync(vlan_id);

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::removeVlanMember(
        _In_ sai_object_id_t objectId)
{
    SWSS_LOG_ENTER();

    CHECK_STATUS(vpp_remove_vlan_member(objectId));

    auto sid = sai_serialize_object_id(objectId);

    CHECK_STATUS(remove_internal(SAI_OBJECT_TYPE_VLAN_MEMBER, sid));

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_remove_vlan_member(
        _In_ sai_object_id_t vlan_member_oid)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;

    attr.id = SAI_VLAN_MEMBER_ATTR_VLAN_ID;

    sai_status_t status = get(SAI_OBJECT_TYPE_VLAN_MEMBER, vlan_member_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_MEMBER_ATTR_VLAN_ID is not present");

        return SAI_STATUS_FAILURE;
    }
    sai_object_id_t vlan_oid = attr.value.oid;

    sai_object_type_t obj_type = objectTypeQuery(vlan_oid);

    if (obj_type != SAI_OBJECT_TYPE_VLAN)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_MEMBER_ATTR_VLAN_ID is not valid");
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    status = get(SAI_OBJECT_TYPE_VLAN, vlan_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_ATTR_VLAN_ID is not present");

        return SAI_STATUS_FAILURE;
    }
    auto vlan_id = attr.value.u16;
    uint32_t bridge_id = (uint32_t)vlan_id;

    attr.id = SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID;
    status = get(SAI_OBJECT_TYPE_VLAN_MEMBER, vlan_member_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID is not present");
        return SAI_STATUS_FAILURE;
    }

    sai_object_id_t br_port_oid = attr.value.oid;

    obj_type = objectTypeQuery(br_port_oid);
    if (obj_type != SAI_OBJECT_TYPE_BRIDGE_PORT)
    {
        SWSS_LOG_ERROR("SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID=%s expected to be BRIDGE PORT but is: %s",
                sai_serialize_object_id(br_port_oid).c_str(),
                sai_serialize_object_type(obj_type).c_str());

        return SAI_STATUS_FAILURE;
    }

    // Skip VPP operations for tunnel bridge ports -- they have no physical port
    if (is_tunnel_bridge_port(br_port_oid))
    {
        SWSS_LOG_NOTICE("Skipping vlan member remove for TUNNEL bridge port %s",
                sai_serialize_object_id(br_port_oid).c_str());
        return SAI_STATUS_SUCCESS;
    }

    std::string hwif_str;

    sai_object_id_t port_id;

    if (!bridge_port_to_port_id(br_port_oid, port_id))
    {
        return SAI_STATUS_FAILURE;
    }

    obj_type = objectTypeQuery(port_id);

    if (obj_type != SAI_OBJECT_TYPE_PORT && obj_type != SAI_OBJECT_TYPE_LAG)
    {
        SWSS_LOG_NOTICE("SAI_BRIDGE_PORT_ATTR_PORT_ID=%s expected to be PORT or LAG but is: %s",
                sai_serialize_object_id(port_id).c_str(),
                sai_serialize_object_type(obj_type).c_str());
        return SAI_STATUS_FAILURE;
    }

    // Default VLAN members can be removed before their ports are registered.
    // Resolve the stored lanes when the registry has no physical port yet.
    if (!vppGetHwIfNameForPort(port_id, 0, hwif_str))
    {
        SWSS_LOG_NOTICE("No VPP interface found for bridge port id :%s",
                sai_serialize_object_id(br_port_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    const char *hw_ifname = hwif_str.c_str();

    attr.id = SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE;
    status = get(SAI_OBJECT_TYPE_VLAN_MEMBER, vlan_member_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE is not present");

        return SAI_STATUS_FAILURE;
    }

    uint32_t tagging_mode = attr.value.s32;
    char host_subifname[32];
    if (tagging_mode == SAI_VLAN_TAGGING_MODE_UNTAGGED)
    {
        local_fdb_drop_hwif(hw_ifname, bridge_id);

        /* Disable L2 classify punt before removing the parent
         * from the BD (mirror of the add path).
         */
        l2_punt_classify_remove(hw_ifname);

        /* Untagged member: parent itself is the BD member. No VTR was
         * installed on add, so just remove the parent from the BD.
         */
        set_sw_interface_l2_bridge(hw_ifname, bridge_id, false, VPP_API_PORT_TYPE_NORMAL);
        swif_bdid_untrack(hw_ifname);
    }
    else if (tagging_mode == SAI_VLAN_TAGGING_MODE_TAGGED)
    {
        // Tagged member: subif <parent>.<vid> is the BD member.
        const char *parent_hwif = hw_ifname;
        snprintf(host_subifname, sizeof(host_subifname), "%s.%u", hw_ifname, vlan_id);
        hw_ifname = host_subifname;

        auto quiesce_unverified_policy = [&]() {
            m_sub_if_admin_up_pending.erase(hw_ifname);
            if (interface_set_state(hw_ifname, false) != 0)
            {
                SWSS_LOG_ERROR("Failed to bring VLAN member %s down with unverified ACL policy",
                        hw_ifname);
            }
        };
        vpp_interface_state_t previous_state = {};
        if (get_interface_state(hw_ifname, &previous_state) != 0)
        {
            if (m_acl_interface_state_unknown.count(hw_ifname))
            {
                quiesce_unverified_policy();
            }
            SWSS_LOG_ERROR("Cannot read admin state of VLAN member %s before removal", hw_ifname);
            return SAI_STATUS_FAILURE;
        }
        if (m_acl_interface_state_unknown.count(hw_ifname))
        {
            status = aclReadInterfacePolicy(hw_ifname);
            if (status != SAI_STATUS_SUCCESS)
            {
                quiesce_unverified_policy();
                return status;
            }
        }
        auto policy_it = m_port_acl_tables.find(hw_ifname);
        const auto previous_policy = policy_it == m_port_acl_tables.end() ?
            PortAclTables{} : policy_it->second;
        const bool previous_admin_up_pending = m_sub_if_admin_up_pending.count(hw_ifname) != 0;
        auto restore_activation = [&]() {
            if (previous_state.admin_up)
            {
                if (vpp_set_sub_interface_state(hw_ifname, true) != 0)
                {
                    SWSS_LOG_ERROR("Failed to restore admin up of VLAN member %s; activation remains deferred",
                            hw_ifname);
                }
            }
            else if (previous_admin_up_pending)
            {
                m_sub_if_admin_up_pending.insert(hw_ifname);
            }
        };

        // Quiesce before removing filters, including activation deferred until
        // the parent comes up. A failed teardown must not expose an unfiltered child.
        m_sub_if_admin_up_pending.erase(hw_ifname);
        if (interface_set_state(hw_ifname, false) != 0)
        {
            // No ACL operation has run; the previous policy still protects it.
            restore_activation();
            return SAI_STATUS_FAILURE;
        }
        status = aclRemoveInterfacePolicy(hw_ifname);
        if (status != SAI_STATUS_SUCCESS)
        {
            // A failed list update may already have removed either direction.
            // Restore the complete policy before restoring activation intent.
            if (aclApplyInterfacePolicy(hw_ifname, previous_policy) == SAI_STATUS_SUCCESS)
            {
                restore_activation();
            }
            else
            {
                SWSS_LOG_ERROR("Failed to restore ACL policy of VLAN member %s; leaving it down for removal retry",
                        hw_ifname);
            }
            return status;
        }

        // PBH owns separate attachments; release this child's contribution
        // while it is still a bridge member and keep it down if cleanup fails.
        CHECK_STATUS(aclRemoveInterfacePbh(hw_ifname));
        local_fdb_drop_hwif(hw_ifname, bridge_id);

        /* Disable L2 classify punt on subif before teardown */
        l2_punt_classify_remove(hw_ifname);

        // Disable tag-rewrite before removing the subif from the bridge.
        {
            vpp_l2_vtr_op_t vtr_op = L2_VTR_DISABLED;
            vpp_vlan_type_t push_dot1q = VLAN_DOT1Q;
            uint32_t tag1 = (uint32_t)vlan_id;
            uint32_t tag2 = ~0;
            if (set_l2_interface_vlan_tag_rewrite(hw_ifname, tag1, tag2, push_dot1q, vtr_op) != 0)
            {
                return SAI_STATUS_FAILURE;
            }
        }

        // Remove the l2 port from bridge
        if (set_sw_interface_l2_bridge(hw_ifname, bridge_id, false, VPP_API_PORT_TYPE_NORMAL) != 0)
        {
            return SAI_STATUS_FAILURE;
        }
        swif_bdid_untrack(hw_ifname);

        // delete subinterface (lcp-auto-subint removes host tap automatically)
        if (delete_sub_interface(parent_hwif, vlan_id) != 0)
        {
            return SAI_STATUS_FAILURE;
        }

        aclForgetInterfacePolicy(hw_ifname);
        m_ifaceRegistry.remove(hw_ifname);
        m_sub_if_admin_up_pending.erase(hw_ifname);
    }
    else {

        SWSS_LOG_ERROR("Tagging mode %d not implemented", tagging_mode);
        return SAI_STATUS_FAILURE;
    }

    /* hw_ifname now names the actual BD member (parent for untagged,
     * <parent>.<vid> for tagged). */

    /*
     * VPP clears the parent hardware interface's promiscuous flag as soon as
     * its last L2 (sub-)interface leaves a bridge domain.
     *
     * Only PORT is restored here. A LAG is not affected: VPP's
     * bond_set_l2_mode_function() handles the bond members, and
     * vpp_create_lag_member()/vpp_set_lag_member_egress() already re-apply
     * promiscuous on each member after enslaving.
     */
    if (objectTypeQuery(port_id) == SAI_OBJECT_TYPE_PORT)
    {
        interface_set_promiscuous(hwif_str.c_str(), true);
    }

    //Check if the bridge has zero ports left, if so remove the bridge as well
    uint32_t member_count = 0;
    bridge_domain_get_member_count (bridge_id, &member_count);
    if (member_count == 0)
    {
        vpp_bridge_domain_add_del(bridge_id, false);
    }

    return SAI_STATUS_SUCCESS;
}

/*
 * Reads a VLAN flood-control attribute straight out of the stored SAI object,
 * so there is no shadow copy of it to keep in sync.
 *
 * m_objectHash is read directly rather than through get(): get() logs a
 * warning for an attribute that is not present, and absence is the normal
 * case here -- orchagent only ever sets these two attributes when proxy ARP
 * is toggled, so a VLAN that has never had it enabled simply has no entry.
 * That case is the SAI default, FLOOD_CONTROL_TYPE_ALL, i.e. no punt.
 */
bool SwitchVpp::vlan_flood_punt_enabled(
        _In_ sai_object_id_t vlan_oid,
        _In_ sai_attr_id_t attr_id)
{
    SWSS_LOG_ENTER();

    auto meta = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_VLAN, attr_id);

    if (meta == NULL)
    {
        return false;
    }

    auto &vlans = m_objectHash.at(SAI_OBJECT_TYPE_VLAN);

    auto vit = vlans.find(sai_serialize_object_id(vlan_oid));

    if (vit == vlans.end())
    {
        return false;
    }

    auto ait = vit->second.find(meta->attridname);

    if (ait == vit->second.end())
    {
        return false;
    }

    return ait->second->getAttr()->value.s32 == SAI_VLAN_FLOOD_CONTROL_TYPE_NONE;
}

/*
 * Resolves a VLAN member to the VPP interface that is the actual bridge domain
 * member, mirroring how vpp_create_vlan_member() named it: the parent hwif for
 * an untagged member, <parent>.<vid> for a tagged one.
 *
 * This is what lets the flood-control handler walk the members of a VLAN
 * straight out of SaiObjectDB instead of keeping a shadow member list.
 */
bool SwitchVpp::vlan_member_hwif(
        _In_ const SaiObject &vlan_member,
        _In_ uint16_t vlan_id,
        _Out_ std::string &hwif_name,
        _Out_ bool &is_tagged)
{
    SWSS_LOG_ENTER();

    /* get_linked_object() also validates that the attribute really points at a
     * bridge port, so the object type does not have to be checked again. */
    auto br_port = vlan_member.get_linked_object(
            SAI_OBJECT_TYPE_BRIDGE_PORT, SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID);

    if (!br_port)
    {
        SWSS_LOG_WARN("Cannot resolve bridge port of vlan member %s",
                vlan_member.get_id().c_str());
        return false;
    }

    sai_object_id_t br_port_oid;
    sai_deserialize_object_id(br_port->get_id(), br_port_oid);

    /* Tunnel bridge ports have no physical interface, so there is nothing to
     * bind classify tables to. vpp_create_vlan_member() skips them too. */
    if (is_tunnel_bridge_port(br_port_oid))
    {
        return false;
    }

    sai_object_id_t port_id;

    if (!bridge_port_to_port_id(br_port_oid, port_id))
    {
        return false;
    }

    sai_object_type_t obj_type = objectTypeQuery(port_id);

    if (obj_type != SAI_OBJECT_TYPE_PORT && obj_type != SAI_OBJECT_TYPE_LAG)
    {
        return false;
    }

    std::string hwif_str = m_ifaceRegistry.resolveHwIfName(port_id, 0);

    if (hwif_str.empty())
    {
        SWSS_LOG_WARN("No VPP interface for vlan member %s",
                vlan_member.get_id().c_str());
        return false;
    }

    const char *hwifname = hwif_str.c_str();

    sai_attribute_t attr;

    attr.id = SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE;

    if (vlan_member.get_attr(attr) != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_WARN("attr SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE is not present on %s",
                vlan_member.get_id().c_str());
        return false;
    }

    is_tagged = (attr.value.s32 == SAI_VLAN_TAGGING_MODE_TAGGED);

    if (is_tagged)
    {
        char subifname[32];
        snprintf(subifname, sizeof(subifname), "%s.%u", hwifname, vlan_id);
        hwif_name = subifname;
    }
    else
    {
        hwif_name = hwifname;
    }

    return true;
}

/*
 * SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE /
 * SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE handler.
 *
 * orchagent sets both to SAI_VLAN_FLOOD_CONTROL_TYPE_NONE when proxy ARP is
 * enabled on a VLAN interface (IntfsOrch::setIntfProxyArp ->
 * setIntfVlanFloodType) and back to SAI_VLAN_FLOOD_CONTROL_TYPE_ALL when it is
 * disabled, but SAI keeps them independent and they are honoured independently
 * here.
 *
 * Both are implemented purely with the l2-input-classify punt tables; the
 * bridge domain's L2INPUT_FEAT_FLOOD bit is deliberately left alone.
 *
 * Why the classifier and not the flood bit: a classify hit is terminal.
 * l2-input-classify dispatches the frame straight to the session's next node
 * and clears only L2INPUT_FEAT_INPUT_CLASSIFY -- it never calls
 * vnet_l2_feature_next(), so the frame leaves the L2 feature arc and l2-flood
 * is never reached.  Punting a traffic class therefore *is* flood suppression
 * for that class, and it is per class, which is exactly the granularity SAI
 * asks for.  The flood bit cannot do this: VPP has a single
 * L2INPUT_FEAT_FLOOD covering broadcast *and* multicast, so clearing it would
 * apply both attributes at once, and it would additionally make l2-input strip
 * L2INPUT_FEAT_FWD from every frame whose DA has the multicast bit set,
 * dropping them at feature-bitmap-drop instead of punting them.
 *
 *   broadcast NONE         -> punt broadcast ARP (dst ff:ff:ff:ff:ff:ff)
 *   unknown multicast NONE -> punt IPv6 multicast (dst 33:33:*)
 *
 * The punted copy is delivered to the member's LCP host tap.  Whether the
 * control plane acts on it is independent of this: the flood suppression the
 * attribute asks for happens either way.
 *
 * Traffic outside those two matches still floods, so NONE is honoured for the
 * control-plane classes rather than literally.  Widening the matches is
 * deliberately avoided -- there is no CoPP/policer on the punt path, so a
 * broad match would let a data-plane stream reach the host tap at line rate.
 */
sai_status_t SwitchVpp::vpp_set_vlan_attribute(
        _In_ sai_object_id_t vlan_oid,
        _In_ const sai_attribute_t *attr)
{
    SWSS_LOG_ENTER();

    if (attr == NULL ||
        (attr->id != SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE &&
         attr->id != SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE))
    {
        return SAI_STATUS_SUCCESS;
    }

    bool is_bcast = (attr->id == SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE);
    const char *attr_name = is_bcast ? "broadcast" : "unknown-multicast";

    sai_attribute_t vid_attr;
    vid_attr.id = SAI_VLAN_ATTR_VLAN_ID;

    sai_status_t status = get(SAI_OBJECT_TYPE_VLAN, vlan_oid, 1, &vid_attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_ATTR_VLAN_ID is not present for %s",
                sai_serialize_object_id(vlan_oid).c_str());
        return status;
    }

    uint32_t bridge_id = (uint32_t)vid_attr.value.u16;
    int32_t flood_type = attr->value.s32;
    bool punt;

    switch (flood_type)
    {
        case SAI_VLAN_FLOOD_CONTROL_TYPE_ALL:
            punt = false;
            break;

        case SAI_VLAN_FLOOD_CONTROL_TYPE_NONE:
            punt = true;
            break;

        default:
            /* L2MC_GROUP / COMBINED need L2 multicast group support, which the
             * VPP platform does not implement.  Rejected before set_internal()
             * caches it, so the stored object never holds a value this code
             * cannot act on. */
            SWSS_LOG_WARN("VLAN %u %s flood control type %d is not supported on VPP; "
                          "leaving flooding unchanged", bridge_id, attr_name, flood_type);
            return SAI_STATUS_NOT_SUPPORTED;
    }

    /* This runs before set_internal(), so the attribute being set is not in
     * the stored object yet -- take it from attr and read only the other one
     * back. */
    bool punt_arp = is_bcast
        ? punt
        : vlan_flood_punt_enabled(vlan_oid, SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE);

    bool punt_ip6mc = is_bcast
        ? vlan_flood_punt_enabled(vlan_oid, SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE)
        : punt;

    /* Walk the VLAN's members through SaiObjectDB. The VLAN only appears as a
     * parent object once it has at least one member, so a null lookup here
     * just means there is nothing to re-bind yet; members created later pick
     * the punt configuration up from the stored attributes in
     * vpp_create_vlan_member(). */
    auto vlan_db_obj = get_sai_object(SAI_OBJECT_TYPE_VLAN, sai_serialize_object_id(vlan_oid));

    if (vlan_db_obj)
    {
        auto members = vlan_db_obj->get_child_objs(SAI_OBJECT_TYPE_VLAN_MEMBER);

        if (members != nullptr)
        {
            for (auto &member: *members)
            {
                std::string member_hwif;
                bool member_tagged = false;

                if (!member.second ||
                    !vlan_member_hwif(*member.second, vid_attr.value.u16, member_hwif, member_tagged))
                {
                    continue;
                }

                if (l2_punt_classify_apply(member_hwif.c_str(), member_tagged,
                                           punt_arp, punt_ip6mc,
                                           !m_dhcp_trap_copy,
                                           m_dhcp6_trap_active && !m_dhcp6_trap_copy) != 0)
                {
                    SWSS_LOG_WARN("Failed to update punt classify tables on %s (vlan %u)",
                            member_hwif.c_str(), bridge_id);
                }
            }
        }
    }

    SWSS_LOG_NOTICE("VLAN %u %s flood control set to %s: ARP punt %s, "
            "IPv6 multicast punt %s (bridge domain flooding left enabled)",
            bridge_id,
            attr_name,
            punt ? "NONE" : "ALL",
            punt_arp ? "enabled" : "disabled",
            punt_ip6mc ? "enabled" : "disabled");

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_create_bvi_interface(
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list,
        _Inout_ RifCreateState& state)
{
    SWSS_LOG_ENTER();

    auto attr_vlan_oid = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_VLAN_ID, attr_count, attr_list);

    if (attr_vlan_oid == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_VLAN_ID was not passed");
        return SAI_STATUS_SUCCESS;
    }

    sai_object_id_t vlan_oid = attr_vlan_oid->value.oid;

    sai_object_type_t obj_type = objectTypeQuery(vlan_oid);

    if (obj_type != SAI_OBJECT_TYPE_VLAN)
    {
        SWSS_LOG_ERROR(" VLAN object type was not passed");
        return SAI_STATUS_SUCCESS;
    }
    auto vlan_attrs = m_objectHash.at(SAI_OBJECT_TYPE_VLAN).at(sai_serialize_object_id(vlan_oid));
    auto md_vlan_id = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_VLAN, SAI_VLAN_ATTR_VLAN_ID);
    auto vlan_id = (uint32_t) vlan_attrs.at(md_vlan_id->attridname)->getAttr()->value.u16;

    if (vlan_id == 0)
    {
	    SWSS_LOG_NOTICE("attr VLAN object id  was not passed");
	    return SAI_STATUS_FAILURE;
    }

    auto attr_vrf = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID,
                                                attr_count, attr_list);
    if (attr_vrf == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID was not passed");
        return SAI_STATUS_FAILURE;
    }

    sai_mac_t mac_addr;

    auto attr_mac_addr = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS, attr_count, attr_list);
    if (attr_mac_addr != NULL)
    {
	    memcpy(mac_addr, attr_mac_addr->value.mac, sizeof(sai_mac_t));
    }
    else
    {
	    // SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS is optional; per the SAI
	    // spec its default is the switch source MAC. When a caller omits it
	    // (e.g. the OCP sai_test PTF suite creates VLAN RIFs without a MAC,
	    // unlike orchagent which always supplies the switch MAC), fall back to
	    // SAI_SWITCH_ATTR_SRC_MAC_ADDRESS instead of failing the BVI create.
	    // Without this the VLAN BVI is never created, so SVI ingress traffic
	    // floods L2 instead of being routed - which broke every standalone L3
	    // route/RIF test whose ingress is a VLAN access port. See
	    // .azure-pipelines/docker-sai-test-vpp/devdocs/progress-6-17.md (Issue B).
	    sai_attribute_t sw_attr;
	    memset(&sw_attr, 0, sizeof(sw_attr));
	    sw_attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;

	    sai_status_t mac_status = get(SAI_OBJECT_TYPE_SWITCH, m_switch_id, 1, &sw_attr);
	    if (mac_status != SAI_STATUS_SUCCESS)
	    {
		    SWSS_LOG_ERROR("RIF src MAC not provided and failed to read switch src MAC on %s: %s",
				    sai_serialize_object_id(m_switch_id).c_str(),
				    sai_serialize_status(mac_status).c_str());
		    return SAI_STATUS_FAILURE;
	    }

	    memcpy(mac_addr, sw_attr.value.mac, sizeof(sai_mac_t));
	    SWSS_LOG_NOTICE("RIF src MAC not provided; using switch src MAC for BVI of vlan %u", vlan_id);
    }

    auto& txn = VppTransaction::current();

    //Create BVI interface
    if (create_bvi_interface(mac_addr, vlan_id) != 0)
    {
        SWSS_LOG_ERROR("Failed to create BVI for VLAN %u", vlan_id);
        return SAI_STATUS_FAILURE;
    }
    const std::string bvi_hwif = VppVlanInterface::hwifNameFor(static_cast<uint16_t>(vlan_id));
    state.hwif = bvi_hwif;
    state.interface_created = true;

    txn.onRollback("BVI " + bvi_hwif, [this, bvi_hwif]()
            {
                int ret = delete_bvi_interface(bvi_hwif.c_str());

                if (ret == 0)
                {
                    m_ifaceRegistry.remove(bvi_hwif);
                }

                int refresh = refresh_interfaces_list();

                return ret != 0 ? ret : refresh;
            });

    // Get new list of physical interfaces from VS
    refresh_interfaces_list();

    // LCP copies the BVI's MTU into its tap when the pair is created, so
    // apply the SAI MTU first instead of inheriting VPP's Ethernet default.
    auto attr_mtu = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_MTU, attr_count, attr_list);
    auto md_mtu = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_ROUTER_INTERFACE, SAI_ROUTER_INTERFACE_ATTR_MTU);
    uint32_t mtu = attr_mtu != NULL ? attr_mtu->value.u32 : md_mtu->defaultvalue->u32;
    int mtu_ret = sw_interface_set_mtu(bvi_hwif.c_str(), mtu);
    if (mtu_ret != 0)
    {
        SWSS_LOG_ERROR("Failed to set MTU %u on BVI %s (ret %d)", mtu, bvi_hwif.c_str(), mtu_ret);
        return SAI_STATUS_FAILURE;
    }
    SWSS_LOG_NOTICE("Set MTU %u on BVI %s", mtu, bvi_hwif.c_str());

    // Put the BVI in its virtual router's table, in both address families,
    // while it has no address yet; the SVI addresses arrive later, from the
    // IP2ME routes.
    std::string linux_ifname = "Vlan" + std::to_string(vlan_id);

    if (vpp_router_interface_set_vrf(attr_vrf->value.oid, bvi_hwif.c_str(), 0, linux_ifname.c_str(), &state) != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to bind %s to the table of VRF(%s)", bvi_hwif.c_str(),
                       sai_serialize_object_id(attr_vrf->value.oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    // A new RIF starts with both admin states up (the SAI default)
    for (auto attr_id: {SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE, SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE})
    {
        auto attr_admin = sai_metadata_get_attr_by_id(attr_id, attr_count, attr_list);

        if (attr_admin != NULL && vpp_set_bvi_admin_state(bvi_hwif.c_str(), attr_admin, true) != SAI_STATUS_SUCCESS)
        {
            return SAI_STATUS_FAILURE;
        }
    }

    //Create bridge and set the l2 port as BVI
    if (txn.run("bridge port " + bvi_hwif,
                [&]() { return set_sw_interface_l2_bridge(bvi_hwif.c_str(), vlan_id, true, VPP_API_PORT_TYPE_BVI); },
                [bvi_hwif, vlan_id]()
                {
                    return set_sw_interface_l2_bridge(bvi_hwif.c_str(), vlan_id, false, VPP_API_PORT_TYPE_BVI);
                }) != 0)
    {
        SWSS_LOG_ERROR("Failed to attach BVI %s to bridge %u", bvi_hwif.c_str(), vlan_id);
        return SAI_STATUS_FAILURE;
    }

    //Set interface state up
    interface_set_state(bvi_hwif.c_str(), true);

    // BVI is the L3 endpoint of the BD and exchanges *untagged* frames
    // with the BD, matching the Linux model where Vlan<id> is presented
    // untagged to the IP stack. No vlan tag-rewrite on the BVI itself.

    // Create LCP pair between bvi<id> and a Linux tap (tap_Vlan<id>).
    // The pair is required so that:
    //   - lcp_itf_pair_add fires the sonic_ext plugin's vft callback,
    //     which enables sonic-ext-aggr-tap-redirect on the BVI tap's
    //     interface-output arc (used by ARP / L3 punt paths).
    //   - linux-cp-punt[-xc] has a host tap to set VLIB_TX to before
    //     aggr-tap-redirect rewrites it to the originating member tap.
    // The kernel-visible Vlan<id> netdev is provisioned independently by
    // SONiC; data-plane punts land on the originating member tap via
    // aggr-tap-redirect, not on tap_Vlan<id>, so no tc mirror is required.
    {
        std::string tap_name = std::string("tap_Vlan") + std::to_string(vlan_id);

        SWSS_LOG_NOTICE("configure_lcp_interface vpp_name:%s tap:%s",
                        bvi_hwif.c_str(), tap_name.c_str());
        if (txn.run("LCP pair " + bvi_hwif,
                    [&]() { return configure_lcp_interface(bvi_hwif.c_str(), tap_name.c_str(), true); },
                    [bvi_hwif, tap_name]()
                    {
                        return configure_lcp_interface(bvi_hwif.c_str(), tap_name.c_str(), false);
                    }) != 0)
        {
            SWSS_LOG_ERROR("Failed to create LCP pair for %s", bvi_hwif.c_str());
            return SAI_STATUS_FAILURE;
        }

        refresh_interfaces_list();
        interface_set_state(tap_name.c_str(), true);

        /*
         * The BVI is the only interface kind whose three names are all
         * derivable (bvi<id> / Vlan<id> / tap_Vlan<id>), but the tap is still
         * recorded explicitly: it exists only once the LCP pair above has been
         * created, and hasTapName() is what tells a reader that.
         */
        auto bvi_rec = m_ifaceRegistry.addBvi(static_cast<uint16_t>(vlan_id), vlan_oid);

        if (bvi_rec)
        {
            m_ifaceRegistry.setTapName(bvi_rec->getHwifName(), tap_name);
        }

        auto attr_v6 = sai_metadata_get_attr_by_id(
                SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE, attr_count, attr_list);
        bool admin_v6 = attr_v6 == nullptr || attr_v6->value.booldata;

        // the route's bookkeeping outlives the BVI, so it is undone even though
        // the BVI is deleted
        if (admin_v6 && m_dhcp6_trap_active && m_dhcp6_trap_copy &&
            txn.run("dhcpv6 moute on " + bvi_hwif,
                    [&]() { return vpp_dhcp6_mroute(bvi_hwif.c_str(), true); },
                    [this, bvi_hwif]() { return vpp_dhcp6_mroute(bvi_hwif.c_str(), false); }) != 0)
        {
            return SAI_STATUS_FAILURE;
        }
    }

    // Apply a create-time loopback (hairpin) packet action on the BVI so a VLAN
    // RIF created with SAI_ROUTER_INTERFACE_ATTR_LOOPBACK_PACKET_ACTION=DROP is
    // programmed immediately. SAI marks the attribute CREATE_AND_SET, so a
    // conforming create can carry it; without this the BVI would forward until a
    // later SET (vpp_update_bvi_interface) arrived.
    auto attr_loopback = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_LOOPBACK_PACKET_ACTION, attr_count, attr_list);

    if (attr_loopback != NULL)
    {
        CHECK_STATUS(vpp_apply_loopback_action(bvi_hwif, attr_loopback->value.s32));
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_update_bvi_interface(
        _In_ sai_object_id_t rif_obj_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    // A VLAN RIF is realized in VPP as a BVI named "bvi<vlan_id>". The VLAN id
    // is not part of the update attribute list, so resolve it from the RIF's
    // stored SAI_ROUTER_INTERFACE_ATTR_VLAN_ID (mirrors vpp_create_bvi_interface).
    sai_attribute_t attr;
    attr.id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;

    sai_status_t status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_obj_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to get vlan id for router interface %s (status %d)",
                       sai_serialize_object_id(rif_obj_id).c_str(), status);
        return SAI_STATUS_FAILURE;
    }

    sai_object_id_t vlan_oid = attr.value.oid;

    if (objectTypeQuery(vlan_oid) != SAI_OBJECT_TYPE_VLAN)
    {
        SWSS_LOG_ERROR("SAI_ROUTER_INTERFACE_ATTR_VLAN_ID=%s is not a VLAN object",
                       sai_serialize_object_id(vlan_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    status = get(SAI_OBJECT_TYPE_VLAN, vlan_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Failed to get SAI_VLAN_ATTR_VLAN_ID for VLAN %s (router interface %s, status %d)",
                       sai_serialize_object_id(vlan_oid).c_str(),
                       sai_serialize_object_id(rif_obj_id).c_str(), status);
        return status;
    }

    uint32_t vlan_id = attr.value.u16;

    if (vlan_id == 0)
    {
        SWSS_LOG_ERROR("Unable to resolve VLAN id for router interface %s",
                       sai_serialize_object_id(rif_obj_id).c_str());
        return SAI_STATUS_FAILURE;
    }

    char hwif_name[32];
    snprintf(hwif_name, sizeof(hwif_name), "bvi%u", vlan_id);

    auto sid = sai_serialize_object_id(rif_obj_id);

    // Apply the source MAC update
    auto attr_mac = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS, attr_count, attr_list);

    if (attr_mac != NULL)
    {
        SaiAttrBackup backup;
        CHECK_STATUS(backupAttr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, attr_mac->id, backup));

        // Put back the stored MAC attribute and the MAC it gave the BVI.
        auto restore_prev_mac = [&]()
        {
            restoreAttr(backup);
            sai_mac_t prev_mac;
            bool have_prev_mac = false;
            if (backup.m_value)
            {
                memcpy(prev_mac, backup.m_value->getAttr()->value.mac, sizeof(sai_mac_t));
                have_prev_mac = true;
            }
            else
            {
                sai_attribute_t sw_mac_attr{};
                sw_mac_attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
                if (get(SAI_OBJECT_TYPE_SWITCH, m_switch_id, 1, &sw_mac_attr) == SAI_STATUS_SUCCESS)
                {
                    memcpy(prev_mac, sw_mac_attr.value.mac, sizeof(sai_mac_t));
                    have_prev_mac = true;
                }
            }
            if (have_prev_mac)
            {
                sw_interface_set_mac(hwif_name, prev_mac);
            }
        };

        sai_mac_t mac_addr;
        memcpy(mac_addr, attr_mac->value.mac, sizeof(sai_mac_t));

        int ret = sw_interface_set_mac(hwif_name, mac_addr);

        if (ret < 0)
        {
            SWSS_LOG_ERROR("failed to set MAC %s on BVI %s (ret %d)",
                           sai_serialize_mac(attr_mac->value.mac).c_str(), hwif_name, ret);
            return SAI_STATUS_FAILURE;
        }

        SWSS_LOG_INFO("Set MAC %s on BVI %s",
                      sai_serialize_mac(attr_mac->value.mac).c_str(), hwif_name);
        sai_status_t set_status = set_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, attr_mac);
        if (set_status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("failed to store MAC %s for router interface %s (status %d)",
                           sai_serialize_mac(attr_mac->value.mac).c_str(), sid.c_str(), set_status);
            restore_prev_mac();
            return set_status;
        }

        sai_attribute_t vr_attr{};
        vr_attr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        if (get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_obj_id, 1, &vr_attr) == SAI_STATUS_SUCCESS)
        {
            sai_status_t refresh_status = m_tunnel_mgr.refresh_l3_vni_router_mac(vr_attr.value.oid);
            if (refresh_status != SAI_STATUS_SUCCESS)
            {
                restore_prev_mac();
                m_tunnel_mgr.refresh_l3_vni_router_mac(vr_attr.value.oid);
                return refresh_status;
            }
            resyncBridgePortProtections();
        }
    }

    // Apply the MTU update
    auto attr_mtu = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_MTU, attr_count, attr_list);

    if (attr_mtu != NULL)
    {
        int ret = sw_interface_set_mtu(hwif_name, attr_mtu->value.u32);

        if (ret < 0)
        {
            SWSS_LOG_ERROR("failed to set MTU %u on BVI %s (ret %d)",
                           attr_mtu->value.u32, hwif_name, ret);
            return SAI_STATUS_FAILURE;
        }

        SWSS_LOG_INFO("Set MTU %u on BVI %s", attr_mtu->value.u32, hwif_name);

        set_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, attr_mtu);
    }

    auto attr_v4 = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE, attr_count, attr_list);

    if (attr_v4 != NULL)
    {
        sai_attribute_t cur;
        cur.id = SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE;
        bool was_up = (get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_obj_id, 1, &cur) != SAI_STATUS_SUCCESS) ||
                      cur.value.booldata;

        CHECK_STATUS(vpp_set_bvi_admin_state(hwif_name, attr_v4, was_up));

        set_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, attr_v4);
    }

    // Apply the loopback (hairpin) packet action on the BVI, so a VLAN RIF is
    // covered like any port/LAG RIF.
    auto attr_loopback = sai_metadata_get_attr_by_id(SAI_ROUTER_INTERFACE_ATTR_LOOPBACK_PACKET_ACTION, attr_count, attr_list);

    if (attr_loopback != NULL)
    {
        CHECK_STATUS(vpp_apply_loopback_action(hwif_name, attr_loopback->value.s32));
        set_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, attr_loopback);
    }

    auto attr_v6 = sai_metadata_get_attr_by_id(
            SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE, attr_count, attr_list);
    if (attr_v6 != NULL)
    {
        sai_attribute_t previous_attr{};
        previous_attr.id = SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE;
        bool previous = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif_obj_id,
                1, &previous_attr) != SAI_STATUS_SUCCESS || previous_attr.value.booldata;
        bool desired = attr_v6->value.booldata;
        bool receive = desired && m_dhcp6_trap_active && m_dhcp6_trap_copy;
        bool ownership_changed = previous != desired;

        if (ownership_changed && desired)
        {
            CHECK_STATUS(vpp_rif_ip6_enable_disable(hwif_name, true));
        }

        if (vpp_dhcp6_mroute(hwif_name, receive) != 0)
        {
            if (ownership_changed && desired &&
                    vpp_rif_ip6_enable_disable(hwif_name, false) != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to restore IPv6 ownership on %s", hwif_name);
            }
            return SAI_STATUS_FAILURE;
        }

        if (ownership_changed && !desired &&
                vpp_rif_ip6_enable_disable(hwif_name, false) != SAI_STATUS_SUCCESS)
        {
            if (previous && m_dhcp6_trap_active && m_dhcp6_trap_copy &&
                    vpp_dhcp6_mroute(hwif_name, true) != 0)
            {
                SWSS_LOG_ERROR("Failed to restore DHCPv6 receive state on %s", hwif_name);
            }
            return SAI_STATUS_FAILURE;
        }

        // The admin state goes last so that its failure shares the rollback below.
        sai_status_t persist_status = vpp_set_bvi_admin_state(hwif_name, attr_v6, previous);
        bool admin_state_applied = (persist_status == SAI_STATUS_SUCCESS);

        if (admin_state_applied)
        {
            persist_status = set_internal(
                    SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid, attr_v6);
        }
        if (persist_status != SAI_STATUS_SUCCESS)
        {
            if (admin_state_applied)
            {
                sai_attribute_t restore_attr{};
                restore_attr.id = SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE;
                restore_attr.value.booldata = previous;

                if (vpp_set_bvi_admin_state(hwif_name, &restore_attr, desired) != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("Failed to restore the IPv6 admin state on %s", hwif_name);
                }
            }
            if (ownership_changed &&
                    vpp_rif_ip6_enable_disable(hwif_name, previous) != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to restore IPv6 ownership on %s", hwif_name);
            }
            if (vpp_dhcp6_mroute(hwif_name,
                    previous && m_dhcp6_trap_active && m_dhcp6_trap_copy) != 0)
            {
                SWSS_LOG_ERROR("Failed to restore DHCPv6 receive state on %s", hwif_name);
            }
            return persist_status;
        }
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_set_bvi_admin_state(
        _In_ const char *hwif_name,
        _In_ const sai_attribute_t *attr_admin,
        _In_ bool was_up)
{
    SWSS_LOG_ENTER();

    // Per-AF admin state: drop routed unicast of that AF on BVI ingress via
    // VPP's ip4/ip6-not-enabled feature, leaving the other AF and the bridge alone.
    bool is_v4 = (attr_admin->id == SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE);
    bool is_up = attr_admin->value.booldata;

    // VPP's own IP enable/disable toggles the same feature and each enable adds
    // another instance, so only toggle on change to keep enables and disables paired.
    if (was_up == is_up)
    {
        return SAI_STATUS_SUCCESS;
    }

    int ret = sw_interface_feature_enable_disable(hwif_name,
                                                  is_v4 ? "ip4-unicast" : "ip6-unicast",
                                                  is_v4 ? "ip4-not-enabled" : "ip6-not-enabled",
                                                  !is_up);

    if (ret < 0)
    {
        SWSS_LOG_ERROR("failed to set admin %s state %s on BVI %s (ret %d)",
                       is_v4 ? "v4" : "v6", is_up ? "up" : "down", hwif_name, ret);
        return SAI_STATUS_FAILURE;
    }

    SWSS_LOG_NOTICE("Set admin %s state %s on BVI %s",
                    is_v4 ? "v4" : "v6", is_up ? "up" : "down", hwif_name);

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_delete_bvi_interface(
        _In_ sai_object_id_t bvi_obj_id)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;

    attr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    sai_status_t status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, bvi_obj_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_TYPE is not present");
        return SAI_STATUS_FAILURE;
    }

    if (attr.value.s32 != SAI_ROUTER_INTERFACE_TYPE_VLAN)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_TYPE is not VLAN");
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;
    status = get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, bvi_obj_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_ROUTER_INTERFACE_ATTR_VLAN_ID is not present");
        return SAI_STATUS_FAILURE;
    }

    sai_object_id_t vlan_oid = attr.value.oid;
    sai_object_type_t obj_type = objectTypeQuery(vlan_oid);

    if (obj_type != SAI_OBJECT_TYPE_VLAN)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_MEMBER_ATTR_VLAN_ID is not valid");
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    status = get(SAI_OBJECT_TYPE_VLAN, vlan_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_VLAN_ATTR_VLAN_ID is not present");
        return SAI_STATUS_FAILURE;
    }
    auto vlan_id = attr.value.u16;
    uint32_t bd_id = (uint32_t)vlan_id;
    char hw_bviifname[32];
    const char *hw_ifname;
    snprintf(hw_bviifname, sizeof(hw_bviifname), "bvi%u",vlan_id);
    hw_ifname = hw_bviifname;

    if (vpp_dhcp6_mroute(hw_ifname, false) != 0)
    {
        return SAI_STATUS_FAILURE;
    }

    //Remove interface from bridge, interface type should be changed to others types like l3.
    set_sw_interface_l2_bridge(hw_ifname, bd_id, false, VPP_API_PORT_TYPE_BVI);

    // Tear down LCP pair for the BVI tap.  Tap name is deterministic:
    // tap_Vlan<id>; no per-instance lookup table is needed.
    {
        std::string tap_name = std::string("tap_Vlan") + std::to_string(vlan_id);

        SWSS_LOG_NOTICE("configure_lcp_interface remove vpp_name:%s tap:%s",
                        hw_ifname, tap_name.c_str());
        configure_lcp_interface(hw_ifname, tap_name.c_str(), false);
    }

    //Remove the bvi interface
    delete_bvi_interface(hw_ifname);

    m_ifaceRegistry.remove(hw_ifname);

    // refresh interfaces from VS
    refresh_interfaces_list();

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::createLag(
        _In_ sai_object_id_t object_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(object_id);
    CHECK_STATUS(create_internal(SAI_OBJECT_TYPE_LAG, sid, switch_id, attr_count, attr_list));
    return vpp_create_lag(object_id, attr_count, attr_list);

}

/*
 * This function determines the ID of a newly created PortChannel.
 * It does this by querying the list of PortChannels using the ip command and
 * comparing it to the bond ids already claimed by a registered LAG.
 *
 * The kernel netdev name is the only source of the number: SAI passes no name
 * with a LAG object, and a bond record's "PortChannel<N>" is built FROM its id,
 * so the registry can supply the already-used set but never a new id.
 *
 * This function is necessary due to the way IP addresses are set on interfaces in Sonic-VPP,
 * which requires mapping between the PortChannel interface and the BondEthernet in VPP.
 * Although no issues have been observed during manual and sonic-mgmt testing,
 * it should be noted that this design may theoretically present a race condition,
 * where the wrong ID is returned for a given LAG interface if multiple PortChannels are created concurrently.
 */
uint32_t SwitchVpp::find_new_bond_id()
{
    SWSS_LOG_ENTER();

    std::stringstream cmd;
    std::string res;
    uint32_t bond_id = ~0;

    // Get list of PortChannels from ip command
    cmd << IP_CMD << " -o link show | awk -F': ' '{print $2}' | grep " << PORTCHANNEL_PREFIX;

    int ret = exec(cmd.str(), res);
    if (ret) {
        SWSS_LOG_ERROR("Command '%s' failed with rc %d", cmd.str().c_str(), ret);
        return ~0;
    }

    if (res.length() == 0) {
        SWSS_LOG_ERROR("No PortChannels found in output of command '%s': %s", cmd.str().c_str(), res.c_str());
        return ~0;
    }

    SWSS_LOG_DEBUG("Output of ip command: %s", res.c_str());

    std::unordered_set<uint32_t> existing_bond_ids = m_ifaceRegistry.collectBondIds();

    std::istringstream iss(res);
    std::string line;
    const std::string prefix = PORTCHANNEL_PREFIX;
    bool found_new_bond_id = false;
    while (std::getline(iss, line)) {
        // Match the parent name, not e.g. Po54.54@PortChannel54.
        if (line.compare(0, prefix.size(), prefix) != 0)
        {
            continue;
        }
        const std::string id = line.substr(prefix.size());
        if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos)
        {
            continue;
        }

        std::istringstream number(id);
        if (!(number >> bond_id) || bond_id == ~0u)
        {
            SWSS_LOG_WARN("Ignoring out-of-range PortChannel name: %s", line.c_str());
            continue;
        }

        if (existing_bond_ids.find(bond_id) == existing_bond_ids.end()) {
            SWSS_LOG_NOTICE("Found new bond id from PortChannel name: %u", bond_id);
            found_new_bond_id = true;
            break;
        }
    }

    if (!found_new_bond_id)
    {
        SWSS_LOG_ERROR("No unclaimed PortChannel found in output of command '%s'", cmd.str().c_str());
    }
    return found_new_bond_id ? bond_id : ~0;
}

sai_status_t SwitchVpp::vpp_create_lag(
        _In_ sai_object_id_t lag_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    uint32_t mode, lb;
    uint32_t bond_id = ~0;
    uint32_t swif_idx = ~0;
    const char *hw_ifname;

    // Extract bond_id from PortChannel name
    bond_id = find_new_bond_id();
    if (bond_id == static_cast<uint32_t>(~0))
    {
        SWSS_LOG_ERROR("Bond id could not be found");
        return SAI_STATUS_FAILURE;
    }

    // Set mode and lb. SONiC config does not have provision to pass mode and load balancing algorithm.
    // Select VPP's new opt-in inner-aware LAG hash algorithm (BOND_API_LB_ALGO_L34_INNER, value 6,
    // CLI keyword "l34-inner") so that LAG distribution stays balanced for IPinIP / 6in4 / 4in6 /
    // 6in6 / GRE / NVGRE transit tunnel traffic.  The existing BOND_API_LB_ALGO_L34 (= 1) and the
    // registered hash function "hash-eth-l34" are byte-for-byte unchanged on the VPP side, so a
    // libsaivs that selects value 1 keeps the legacy outer-only hashing behaviour; libsaivs that
    // selects value 6 (this code) gets the inner-aware hash function "hash-eth-l34-inner".
    // ABI compatibility with stock libvppinfra is preserved because the new enum value carries the
    // [backwards_compatible] annotation in src/vnet/bonding/bond.api -- vppapigen excludes it from
    // the CRC of every bond_create* / sw_interface_bond_details / sw_bond_interface_details message.
    mode = VPP_BOND_API_MODE_XOR;
    lb = VPP_BOND_API_LB_ALGO_L34_INNER;

    int ret = create_bond_interface(bond_id, mode, lb, &swif_idx);
    if (ret != 0 || swif_idx == static_cast<uint32_t>(~0) || swif_idx == 0)
    {
        SWSS_LOG_ERROR("failed to create bond interface in VPP for %s (ret=%d, swif_idx=%u)",
                sai_serialize_object_id(lag_id).c_str(), ret, swif_idx);
        return SAI_STATUS_FAILURE;
    }

    // Update the lag to bond map
    /*
     * A bond is fully identified the moment it is created: the oid came in as a
     * parameter, the bond id was just allocated and the sw_if_index came back
     * from VPP. The tap ("be<N>") is not bound here -- it only exists once the
     * LCP pair is created.
     */
    m_ifaceRegistry.addLag(bond_id, swif_idx, lag_id);

    SWSS_LOG_NOTICE("vpp bond interface created for lag_id:%s, swif index:%d, bond_id:%d\n", sai_serialize_object_id(lag_id).c_str(), swif_idx, bond_id);
    refresh_interfaces_list();

    // Set the bond interface state up
    hw_ifname = vpp_get_swif_name(swif_idx);
    SWSS_LOG_NOTICE("Setting lag hw interface state to up :%s",hw_ifname);
    interface_set_state(hw_ifname, true);
    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::removeLag(
        _In_ sai_object_id_t lag_oid)
{
    SWSS_LOG_ENTER();

    CHECK_STATUS_QUIET(vpp_remove_lag(lag_oid));
    auto sid = sai_serialize_object_id(lag_oid);
    CHECK_STATUS(remove_internal(SAI_OBJECT_TYPE_LAG, sid));
    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_remove_lag(
        _In_ sai_object_id_t lag_oid)
{
    SWSS_LOG_ENTER();

    int ret;

    auto lag_rec = m_ifaceRegistry.findLag(lag_oid);

    if (!lag_rec)
    {
        SWSS_LOG_ERROR("no bond record for lag id: %s", sai_serialize_object_id(lag_oid).c_str());
        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    uint32_t lag_swif_idx = lag_rec->getSwIfIndex();
    auto lag_ifname =  vpp_get_swif_name(lag_swif_idx);
    SWSS_LOG_NOTICE("lag swif idx :%d swif_name:%s",lag_swif_idx, lag_ifname);
    if (lag_ifname == NULL)
    {
        SWSS_LOG_NOTICE("LAG interface name is not found for LAG PORT :%s",sai_serialize_object_id(lag_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    //Delete the Bond interface (also deletes the lcp pair)
    ret = delete_bond_interface(lag_ifname);
    if (ret != 0)
    {
        SWSS_LOG_ERROR("failed to delete bond interface in VPP for %s", sai_serialize_object_id(lag_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    /*
     * delete_bond_interface() also tears down the LCP pair and any
     * sub-interfaces, so drop the whole subtree. Doing this by oid rather than
     * by name avoids depending on lag_ifname, which VPP may already have freed.
     */
    m_ifaceRegistry.removeByOid(lag_oid);

    refresh_interfaces_list();

    return SAI_STATUS_SUCCESS;
}


sai_status_t SwitchVpp::createLagMember(
        _In_ sai_object_id_t object_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(object_id);

    CHECK_STATUS(create_internal(SAI_OBJECT_TYPE_LAG_MEMBER, sid, switch_id, attr_count, attr_list));

    // Add the member to the VPP bond first so the bond (and its LCP/tap) inherits
    // the member MAC, then detach it from the bond if it is created egress-disabled.
    CHECK_STATUS(vpp_create_lag_member(attr_count, attr_list));

    auto egress_disable = sai_metadata_get_attr_by_id(SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE, attr_count, attr_list);
    if (egress_disable != NULL && egress_disable->value.booldata)
    {
        SWSS_LOG_NOTICE("LAG member %s created with egress disabled, detach from VPP bond", sid.c_str());
        CHECK_STATUS(vpp_set_lag_member_egress_disable(object_id, true));
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_create_lag_member(
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    bool is_long_timeout = false;
    bool is_passive = false;
    int ret;
    uint32_t bond_if_idx;
    sai_object_id_t lag_oid, lag_port_oid;

    //Get the bond interface index from attr SAI_LAG_MEMBER_ATTR_LAG_ID
    auto attr_type = sai_metadata_get_attr_by_id(SAI_LAG_MEMBER_ATTR_LAG_ID, attr_count, attr_list);
    if (attr_type == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_LAG_ID was not passed");
        return SAI_STATUS_FAILURE;
    }
    lag_oid = attr_type->value.oid;
    sai_object_type_t obj_type = objectTypeQuery(lag_oid);

    if (obj_type != SAI_OBJECT_TYPE_LAG)
    {
        SWSS_LOG_ERROR(" SAI_LAG_MEMBER_ATTR_LAG_ID = %s expected to be LAG ID but is: %s",
                sai_serialize_object_id(lag_oid).c_str(),
                sai_serialize_object_type(obj_type).c_str());
        return SAI_STATUS_FAILURE;
    }

    auto bond_rec = m_ifaceRegistry.findLag(lag_oid);

    if (!bond_rec)
    {
        SWSS_LOG_ERROR("no bond record for lag id: %s", sai_serialize_object_id(lag_oid).c_str());
        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    bond_if_idx = bond_rec->getSwIfIndex();
    SWSS_LOG_NOTICE("bond if index is %d\n", bond_if_idx);

    attr_type = sai_metadata_get_attr_by_id(SAI_LAG_MEMBER_ATTR_PORT_ID, attr_count, attr_list);

    if (attr_type == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_PORT_ID was not present\n");
        return SAI_STATUS_FAILURE;
    }

    lag_port_oid = attr_type->value.oid;
    SWSS_LOG_NOTICE("lag port id is %s",sai_serialize_object_id(lag_port_oid).c_str());
    obj_type = objectTypeQuery(lag_port_oid);
    if (obj_type != SAI_OBJECT_TYPE_PORT)
    {
        SWSS_LOG_NOTICE("SAI_BRIDGE_PORT_ATTR_PORT_ID=%s expected to be PORT but is: %s",
                sai_serialize_object_id(lag_port_oid).c_str(),
                sai_serialize_object_type(obj_type).c_str());
        return SAI_STATUS_FAILURE;
    }

    std::string hwif_str = m_ifaceRegistry.resolveHwIfName(lag_port_oid, 0);

    if (hwif_str.empty())
    {
        SWSS_LOG_NOTICE("No VPP interface found for lag port id :%s",
                sai_serialize_object_id(lag_port_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    const char *hwifname = hwif_str.c_str();

    SWSS_LOG_NOTICE("hwif name for port is %s", hwifname);

    ret = create_bond_member(bond_if_idx, hwifname, is_passive, is_long_timeout);
    if (ret != 0)
    {
        SWSS_LOG_ERROR("failed to add bond member in VPP for %s", sai_serialize_object_id(lag_port_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    // Enslaving a port into the bond clears its promiscuous flag in VPP, so
    // re-apply it here. Traffic forwarded over the PortChannel arrives with the
    // common SONiC router MAC (different from the member's hardware MAC), and
    // PortChannel sub-interface traffic is VLAN tagged against the bond rather
    // than the member, neither of which the member accepts unless promiscuous.
    interface_set_promiscuous(hwifname, true);

    // vs_create_hostif_tap_interface() unconditionally enables IPv6 on every port
    // hwif to give it a link-local address. IPv4 has no such explicit enable, it is
    // refcounted by VPP and drops away on its own when the member's RIF addresses
    // are removed on joining the PortChannel. IPv6 has to be turned off explicitly
    // so the member does not keep a link-local and an active ip6 config while L3 is
    // owned by the bond. It stays disabled for as long as the port is a member,
    // including across egress-disable detach/re-attach, and is restored in
    // removeLagMember().
    vpp_set_lag_member_ip6(lag_port_oid, false);

    CHECK_STATUS(vpp_ensure_lag_lcp(lag_oid));

    return SAI_STATUS_SUCCESS;
}

void SwitchVpp::vpp_set_lag_member_ip6(
        _In_ sai_object_id_t port_oid,
        _In_ bool enable)
{
    SWSS_LOG_ENTER();

    // Best effort, the caller must still complete the LAG member add/remove because
    // the VPP bond membership change already happened and failing here would leave
    // the object model inconsistent.
    std::string hwif_str = m_ifaceRegistry.resolveHwIfName(port_oid, 0);

    if (hwif_str.empty())
    {
        SWSS_LOG_ERROR("no hwif found for port %s, IPv6 not %s",
                sai_serialize_object_id(port_oid).c_str(),
                enable ? "enabled" : "disabled");
        return;
    }

    const char *hwif_name = hwif_str.c_str();

    if (sw_interface_ip6_enable_disable(hwif_name, enable) < 0)
    {
        SWSS_LOG_ERROR("failed to %s IPv6 on %s",
                enable ? "enable" : "disable", hwif_name);
        return;
    }

    SWSS_LOG_NOTICE("%s IPv6 on LAG member %s",
            enable ? "Enabled" : "Disabled", hwif_name);
}

sai_status_t SwitchVpp::vpp_ensure_lag_lcp(
        _In_ sai_object_id_t lag_oid)
{
    SWSS_LOG_ENTER();

    auto lag_rec = m_ifaceRegistry.findLag(lag_oid);

    if (!lag_rec)
    {
        SWSS_LOG_ERROR("no bond record for lag id: %s", sai_serialize_object_id(lag_oid).c_str());
        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    VppBondInterface *bond = lag_rec->asBond();

    if (bond->isLcpCreated())
    {
        return SAI_STATUS_SUCCESS;
    }

    std::string tap = VppBondInterface::tapNameFor(bond->getBondId());

    const char *hw_ifname = vpp_get_swif_name(lag_rec->getSwIfIndex());
    if (hw_ifname == NULL)
    {
        SWSS_LOG_ERROR("failed to get VPP bond interface name for %s", sai_serialize_object_id(lag_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    configure_lcp_interface(hw_ifname, tap.c_str(), true);

    /*
     * Control-plane punt for the port channel is handled by the sonic_ext
     * plugin's punt-via-member path (sonic-ext-capture + aggr-tap-redirect),
     * which steers the punted copy to the originating member tap. The legacy
     * be<id> -> PortChannel<id> tc mirred redirect is no longer needed and is
     * intentionally not installed (SONiC PR #2440 §5.3).
     */

    /*
     * A LAG has no SAI hostif, so this is the ONLY point at which its host
     * netdev comes into existence. Without recording it here the registry
     * record for BondEthernet<N> would never gain a tap name, and every
     * registry-backed tap lookup for a port channel would silently fall
     * through to the legacy path.
     *
     * The tap is "be<N>", deliberately NOT "PortChannel<N>": the latter is the
     * kernel bond/team netdev owned by SONiC, and naming the LCP tap after it
     * would collide with that device (same reason a port-channel sub-port uses
     * be<N>.<vlan> rather than PortChannel<N>.<vlan>).
     */
    m_ifaceRegistry.setTapName(hw_ifname, tap);

    bond->setLcpCreated(true);

    SWSS_LOG_NOTICE("Created LCP for LAG %s", sai_serialize_object_id(lag_oid).c_str());

    return SAI_STATUS_SUCCESS;
}

SwitchVpp::LagMemberEgressDisableAction SwitchVpp::getLagMemberEgressDisableAction(
        _In_ bool requested_egress_disable,
        _In_ bool current_attr_found,
        _In_ bool current_egress_disable)
{
    SWSS_LOG_ENTER();

    if (current_attr_found && current_egress_disable == requested_egress_disable)
    {
        return LagMemberEgressDisableAction::NONE;
    }

    if (!current_attr_found && !requested_egress_disable)
    {
        return LagMemberEgressDisableAction::NONE;
    }

    return requested_egress_disable ? LagMemberEgressDisableAction::DISABLE : LagMemberEgressDisableAction::ENABLE;
}

sai_status_t SwitchVpp::setLagMember(
        _In_ sai_object_id_t lagMemberId,
        _In_ const sai_attribute_t* attr)
{
    SWSS_LOG_ENTER();

    if (attr == nullptr)
    {
        SWSS_LOG_ERROR("LAG member set attribute is null");
        return SAI_STATUS_INVALID_PARAMETER;
    }

    auto sid = sai_serialize_object_id(lagMemberId);

    auto &objectHash = m_objectHash.at(SAI_OBJECT_TYPE_LAG_MEMBER);
    if (objectHash.find(sid) == objectHash.end())
    {
        SWSS_LOG_ERROR("not found %s:%s",
                sai_serialize_object_type(SAI_OBJECT_TYPE_LAG_MEMBER).c_str(),
                sid.c_str());

        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    if (attr->id != SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE)
    {
        return set_internal(SAI_OBJECT_TYPE_LAG_MEMBER, sid, attr);
    }

    sai_attribute_t current_attr = {};
    current_attr.id = SAI_LAG_MEMBER_ATTR_EGRESS_DISABLE;
    sai_status_t status = get(SAI_OBJECT_TYPE_LAG_MEMBER, lagMemberId, 1, &current_attr);

    // Missing EGRESS_DISABLE means the SAI default is false. Object existence
    // was checked above, so get failure here is treated as missing attr.
    auto action = getLagMemberEgressDisableAction(
            attr->value.booldata,
            status == SAI_STATUS_SUCCESS,
            current_attr.value.booldata);

    if (action == LagMemberEgressDisableAction::NONE)
    {
        return set_internal(SAI_OBJECT_TYPE_LAG_MEMBER, sid, attr);
    }

    if (action == LagMemberEgressDisableAction::DISABLE)
    {
        SWSS_LOG_NOTICE("Disable egress on LAG member %s, detach from VPP bond", sid.c_str());
        CHECK_STATUS(vpp_set_lag_member_egress_disable(lagMemberId, true));
    }
    else
    {
        SWSS_LOG_NOTICE("Enable egress on LAG member %s, re-attach to VPP bond", sid.c_str());
        CHECK_STATUS(vpp_set_lag_member_egress_disable(lagMemberId, false));
    }

    return set_internal(SAI_OBJECT_TYPE_LAG_MEMBER, sid, attr);
}

sai_status_t SwitchVpp::get_lag_member_port(
        _In_ sai_object_id_t lag_member_oid,
        _Out_ sai_object_id_t& port_oid)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    attr.id = SAI_LAG_MEMBER_ATTR_PORT_ID;
    sai_status_t status = get(SAI_OBJECT_TYPE_LAG_MEMBER, lag_member_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_PORT_ID is not present");
        return SAI_STATUS_FAILURE;
    }

    port_oid = attr.value.oid;
    sai_object_type_t obj_type = objectTypeQuery(port_oid);

    if (obj_type != SAI_OBJECT_TYPE_PORT)
    {
        SWSS_LOG_ERROR("SAI_LAG_MEMBER_ATTR_PORT_ID=%s expected to be PORT but is: %s",
                sai_serialize_object_id(port_oid).c_str(),
                sai_serialize_object_type(obj_type).c_str());
        return SAI_STATUS_FAILURE;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::get_lag_member_bond_index(
        _In_ sai_object_id_t lag_member_oid,
        _Out_ uint32_t& bond_sw_if_index)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    attr.id = SAI_LAG_MEMBER_ATTR_LAG_ID;
    sai_status_t status = get(SAI_OBJECT_TYPE_LAG_MEMBER, lag_member_oid, 1, &attr);
    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_LAG_ID is not present");
        return SAI_STATUS_FAILURE;
    }

    sai_object_id_t lag_oid = attr.value.oid;
    if (objectTypeQuery(lag_oid) != SAI_OBJECT_TYPE_LAG)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_LAG_ID is not a valid LAG");
        return SAI_STATUS_FAILURE;
    }

    auto bond_rec = m_ifaceRegistry.findLag(lag_oid);

    if (!bond_rec)
    {
        SWSS_LOG_ERROR("no bond record for lag id: %s", sai_serialize_object_id(lag_oid).c_str());
        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    bond_sw_if_index = bond_rec->getSwIfIndex();

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_set_lag_member_egress_disable(
        _In_ sai_object_id_t lag_member_oid,
        _In_ bool egress_disable)
{
    SWSS_LOG_ENTER();

    // Egress-disable removes the member from the VPP bond's egress distribution by
    // detaching it from the bond, while leaving the member link administratively up.
    // The bond runs in XOR mode and LACP is handled by teamd in Linux over the
    // member's LCP tap, whose link state follows the VPP member link. The member
    // link must therefore stay up so LACP PDUs keep flowing and the PortChannel can
    // converge, so only the bond membership is toggled here. The member's own
    // SAI_PORT_ATTR_ADMIN_STATE is left untouched.
    sai_object_id_t port_oid;
    CHECK_STATUS(get_lag_member_port(lag_member_oid, port_oid));

    std::string hwif_str = m_ifaceRegistry.resolveHwIfName(port_oid, 0);

    if (hwif_str.empty())
    {
        SWSS_LOG_ERROR("No hwif found for lag member port id: %s", sai_serialize_object_id(port_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    const char *hwif_name = hwif_str.c_str();

    int ret;
    if (egress_disable)
    {
        ret = delete_bond_member(hwif_name);
    }
    else
    {
        uint32_t bond_sw_if_index;
        CHECK_STATUS(get_lag_member_bond_index(lag_member_oid, bond_sw_if_index));
        ret = create_bond_member(bond_sw_if_index, hwif_name, false, false);
    }

    if (ret != 0)
    {
        SWSS_LOG_ERROR("failed to %s VPP bond member %s",
                egress_disable ? "detach" : "re-attach", hwif_name);
        return SAI_STATUS_FAILURE;
    }

    if (egress_disable)
    {
        m_egress_disabled_lag_member_ports.insert(port_oid);
    }
    else
    {
        // Re-attaching enslaves the port again, which clears its promiscuous
        // flag in VPP, so re-apply it just like vpp_create_lag_member() does.
        interface_set_promiscuous(hwif_name, true);
        m_egress_disabled_lag_member_ports.erase(port_oid);
    }

    SWSS_LOG_NOTICE("%s VPP bond member %s for egress %s",
            egress_disable ? "Detached" : "Re-attached", hwif_name,
            egress_disable ? "disable" : "enable");

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::removeLagMember(
        _In_ sai_object_id_t lag_member_oid)
{
    SWSS_LOG_ENTER();

    // An egress-disabled member is already detached from the VPP bond, so skip the
    // detach to avoid acting on a non-member; otherwise detach it from the bond now.
    sai_object_id_t port_oid = SAI_NULL_OBJECT_ID;
    bool egress_disabled = false;

    if (get_lag_member_port(lag_member_oid, port_oid) == SAI_STATUS_SUCCESS)
    {
        egress_disabled = m_egress_disabled_lag_member_ports.count(port_oid) > 0;
    }

    if (egress_disabled)
    {
        m_egress_disabled_lag_member_ports.erase(port_oid);
    }
    else
    {
        CHECK_STATUS_QUIET(vpp_remove_lag_member(lag_member_oid));
    }

    // teamd restores the member tap's permanent MAC when the port leaves the PortChannel while
    // VPP keeps the switch MAC, so the routed port would drop L3 traffic sent to the tap MAC.
    if (port_oid != SAI_NULL_OBJECT_ID)
    {
        if (restorePortTapMac(port_oid) != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("failed to restore the tap MAC for port %s; continuing LAG member removal",
                    sai_serialize_object_id(port_oid).c_str());
        }

        // Undo the disable done in vpp_create_lag_member(), the port is a routed port
        // again and needs the link-local address that vs_create_hostif_tap_interface()
        // gave it. Done here rather than in vpp_remove_lag_member() so it also covers
        // an egress-disabled member, which skips the bond detach above.
        vpp_set_lag_member_ip6(port_oid, true);
    }
    else
    {
        SWSS_LOG_WARN("no port found for LAG member %s, tap MAC and IPv6 not restored",
                sai_serialize_object_id(lag_member_oid).c_str());
    }

    auto sid = sai_serialize_object_id(lag_member_oid);

    CHECK_STATUS(remove_internal(SAI_OBJECT_TYPE_LAG_MEMBER, sid));

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::restorePortTapMac(
        _In_ sai_object_id_t port_oid)
{
    SWSS_LOG_ENTER();

    const std::string if_name = m_ifaceRegistry.resolveTapName(port_oid);

    if (if_name.empty())
    {
        SWSS_LOG_ERROR("no tap found for port %s, switch MAC not restored",
                sai_serialize_object_id(port_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;

    sai_status_t status = get(SAI_OBJECT_TYPE_SWITCH, m_switch_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("failed to get SAI_SWITCH_ATTR_SRC_MAC_ADDRESS on switch %s: %s, "
                "switch MAC not restored on %s",
                sai_serialize_object_id(m_switch_id).c_str(),
                sai_serialize_status(status).c_str(),
                if_name.c_str());
        return status;
    }

    if (vs_set_dev_mac_address(if_name.c_str(), attr.value.mac) < 0)
    {
        SWSS_LOG_ERROR("failed to set MAC address %s on tap %s, the routed port will drop "
                "traffic addressed to its tap MAC",
                sai_serialize_mac(attr.value.mac).c_str(),
                if_name.c_str());
        return SAI_STATUS_FAILURE;
    }

    SWSS_LOG_NOTICE("restored switch MAC %s on tap %s",
            sai_serialize_mac(attr.value.mac).c_str(),
            if_name.c_str());

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_remove_lag_member(
        _In_ sai_object_id_t lag_member_oid)
{
    SWSS_LOG_ENTER();

    int ret;

    sai_attribute_t attr;

    attr.id = SAI_LAG_MEMBER_ATTR_LAG_ID;

    sai_status_t status = get(SAI_OBJECT_TYPE_LAG_MEMBER, lag_member_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_LAG_ID is not present");

        return SAI_STATUS_FAILURE;
    }
    sai_object_id_t lag_oid = attr.value.oid;

    sai_object_type_t obj_type = objectTypeQuery(lag_oid);

    if (obj_type != SAI_OBJECT_TYPE_LAG)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_LAG_ID is not valid");
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_LAG_MEMBER_ATTR_PORT_ID;

    status = get(SAI_OBJECT_TYPE_LAG_MEMBER, lag_member_oid, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_PORT_ID is not present");

        return SAI_STATUS_FAILURE;
    }
    sai_object_id_t port_oid = attr.value.oid;

    obj_type = objectTypeQuery(port_oid);

    if (obj_type != SAI_OBJECT_TYPE_PORT)
    {
        SWSS_LOG_ERROR("attr SAI_LAG_MEMBER_ATTR_PORT_ID is not valid");
        return SAI_STATUS_FAILURE;
    }

    std::string hwif_str = m_ifaceRegistry.resolveHwIfName(port_oid, 0);

    if (hwif_str.empty())
    {
        SWSS_LOG_NOTICE("No VPP interface found for lag port id :%s",
                sai_serialize_object_id(port_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    const char *lag_member_ifname = hwif_str.c_str();

    SWSS_LOG_NOTICE("hwif name for port is %s", lag_member_ifname);

    ret = delete_bond_member(lag_member_ifname);
    if (ret != 0)
    {
        SWSS_LOG_ERROR("failed to delete bond member in VPP for %s", sai_serialize_object_id(port_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::FdbEntryadd(
        _In_ const std::string &serializedObjectId,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    CHECK_STATUS(create_internal(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, switch_id, attr_count, attr_list));

    vpp_fdbentry_add(serializedObjectId, switch_id, attr_count, attr_list);

    return SAI_STATUS_SUCCESS;

}

sai_status_t SwitchVpp::FdbEntrydel(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    if (!remote_fdb_forget(serializedObjectId))
    {
        return SAI_STATUS_FAILURE;
    }

    if (m_local_fdb.count(serializedObjectId) != 0)
    {
        if (!local_fdb_forget(serializedObjectId))
        {
            return SAI_STATUS_FAILURE;
        }
    }
    else
    {
        CHECK_STATUS(vpp_fdbentry_del(serializedObjectId));
    }

    CHECK_STATUS(remove_internal(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId));

    m_pending_local_fdb.erase(serializedObjectId);

    /*
     * Forget the MAC if VPP learned it, or moved this entry
     * (generateFdbLearnedOrMoveEvent()): there is nothing left to age, and its
     * next learn has to be reported. Keyed by the entry's own VLAN, which is
     * also the bridge domain.
     */
    sai_fdb_entry_t fdb_entry;
    sai_deserialize_fdb_entry(serializedObjectId, fdb_entry);

    sai_attribute_t attr;
    attr.id = SAI_VLAN_ATTR_VLAN_ID;

    if (objectTypeQuery(fdb_entry.bv_id) == SAI_OBJECT_TYPE_VLAN &&
        get(SAI_OBJECT_TYPE_VLAN, fdb_entry.bv_id, 1, &attr) == SAI_STATUS_SUCCESS)
    {
        FdbInfo fi;
        fi.setVlanId(attr.value.u16);
        memcpy(fi.m_fdbEntry.mac_address, fdb_entry.mac_address, sizeof(sai_mac_t));
        m_fdb_info_set.erase(fi);

        VppFdbKey key = {};
        memcpy(key.mac, fdb_entry.mac_address, sizeof(key.mac));
        key.bd_id = attr.value.u16;
        m_vpp_fdb_entries.erase(key);
    }

    return SAI_STATUS_SUCCESS;

}

sai_status_t SwitchVpp::FdbEntryset(
        _In_ const std::string &serializedObjectId,
        _In_ const sai_attribute_t *attr)
{
    SWSS_LOG_ENTER();

    CHECK_STATUS(set_internal(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, attr));

    /*
     * orchagent moves a remote MAC address to another remote VTEP, turns a
     * learned MAC address into a remote one and back, by setting these one at
     * a time. Each step leaves the entry consistent enough to program.
     */
    switch (attr->id)
    {
        case SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID:
            if (objectTypeQuery(attr->value.oid) == SAI_OBJECT_TYPE_BRIDGE_PORT &&
                    is_tunnel_bridge_port(attr->value.oid))
            {
                remote_fdb_sync(serializedObjectId);
                local_fdb_sync(serializedObjectId);
            }
            else
            {
                local_fdb_sync(serializedObjectId);
                remote_fdb_sync(serializedObjectId);
            }
            break;

        case SAI_FDB_ENTRY_ATTR_ENDPOINT_IP:
            remote_fdb_sync(serializedObjectId);
            break;

        case SAI_FDB_ENTRY_ATTR_TYPE:
        case SAI_FDB_ENTRY_ATTR_ALLOW_MAC_MOVE:
            remote_fdb_sync(serializedObjectId);
            if (m_local_fdb.count(serializedObjectId) != 0)
            {
                local_fdb_sync(serializedObjectId);
            }
            break;

        default:
            break;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_fdbentry_add(
        _In_ const std::string &serializedObjectId,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto attr_type = sai_metadata_get_attr_by_id(SAI_FDB_ENTRY_ATTR_TYPE, attr_count, attr_list);

    if (attr_type == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_FDB_ENTRY_ATTR_TYPE was not passed");
        return SAI_STATUS_FAILURE;
    }

    auto attr_bp = sai_metadata_get_attr_by_id(SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID, attr_count, attr_list);

    if (attr_bp == NULL)
    {
        SWSS_LOG_ERROR("attr SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID was not passed");
        return SAI_STATUS_FAILURE;
    }

    sai_object_id_t br_port_id = attr_bp->value.oid;
    sai_object_type_t obj_type = objectTypeQuery(br_port_id);

    if (obj_type != SAI_OBJECT_TYPE_BRIDGE_PORT)
    {
        SWSS_LOG_ERROR("SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID=%s expected to be BRIDGE_PORT but is: %s",
                sai_serialize_object_id(br_port_id).c_str(),
                sai_serialize_object_type(obj_type).c_str());
        return SAI_STATUS_FAILURE;
    }

    if (is_tunnel_bridge_port(br_port_id))
    {
        remote_fdb_sync(serializedObjectId);
        return SAI_STATUS_SUCCESS;
    }

    local_fdb_sync(serializedObjectId);
    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_fdbentry_del(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_fdb_entry_t fdb_entry;
    sai_deserialize_fdb_entry(serializedObjectId, fdb_entry);

    sai_attribute_t attr;
    attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;

    if (get(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, 1, &attr) != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("Invalid Attribute ID passed for DELETE FDB_ENTRY");
        return SAI_STATUS_FAILURE;
    }

    sai_object_id_t br_port_id = attr.value.oid;
    sai_object_type_t obj_type = objectTypeQuery(br_port_id);

    if (obj_type != SAI_OBJECT_TYPE_BRIDGE_PORT)
    {
        SWSS_LOG_ERROR("SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID=%s expected to be BRIDGE_PORT but is: %s",
                sai_serialize_object_id(br_port_id).c_str(),
                sai_serialize_object_type(obj_type).c_str());
        return SAI_STATUS_FAILURE;
    }

    // a remote MAC address is deleted by remote_fdb_forget() in FdbEntrydel()
    if (is_tunnel_bridge_port(br_port_id))
    {
        return SAI_STATUS_SUCCESS;
    }

    uint16_t vlan_id = 0;
    std::string ifname;

    if (!resolve_bridge_port_vlan_hwif(br_port_id, fdb_entry.bv_id, vlan_id, ifname))
    {
        // never programmed: its VLAN member does not exist (yet, or any more)
        SWSS_LOG_INFO("FDB entry Delete: bridge port %s has no VPP member in the VLAN, nothing to delete",
                sai_serialize_object_id(br_port_id).c_str());
        return SAI_STATUS_SUCCESS;
    }

    uint32_t bd_id = vlan_id;

    auto ret = l2fib_add_del(ifname.c_str(), fdb_entry.mac_address, bd_id, false, false);
    if (ret != 0)
    {
        SWSS_LOG_ERROR("Failed to delete FDB_ENTRY on hwif_name %s bd %u ret_val: %d", ifname.c_str(), bd_id, ret);
        return SAI_STATUS_FAILURE;
    }

    SWSS_LOG_NOTICE("Delete FDB_ENTRY on hwif_name %s bd %u ret_val: %d", ifname.c_str(), bd_id, ret);

    VppFdbKey snap_key;
    memcpy(snap_key.mac, fdb_entry.mac_address, sizeof(snap_key.mac));
    snap_key.bd_id = bd_id;

    auto snap_it = m_vpp_fdb_entries.find(snap_key);
    if (snap_it != m_vpp_fdb_entries.end())
    {
        m_vpp_fdb_entries.erase(snap_it);
        SWSS_LOG_INFO("FDB: removed stale snapshot entry for MAC %s bd %u on delete",
                sai_serialize_mac(fdb_entry.mac_address).c_str(), bd_id);
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_fdbentry_flush(
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attribute;
    sai_object_id_t br_port_id = 0;
    sai_object_id_t port_id;
    uint32_t bd_id = 0;
    uint8_t mode = 0;
    bool is_static_entry = false;

    /*
     * The flush has already dropped the SAI entries it covers, static ones
     * included, without removing them one by one. Delete the remote MAC
     * addresses among them from VPP.
     */
    for (auto it = m_remote_fdb.begin(); it != m_remote_fdb.end();)
    {
        auto next = std::next(it);

        if (m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(it->first) == 0)
        {
            remote_fdb_forget(it->first);
        }

        it = next;
    }

    for (auto it = m_local_fdb.begin(); it != m_local_fdb.end();)
    {
        auto next = std::next(it);

        if (m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(it->first) == 0)
        {
            local_fdb_forget(it->first);
        }

        it = next;
    }

    for (auto it = m_pending_local_fdb.begin(); it != m_pending_local_fdb.end();)
    {
        if (m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(*it) == 0)
        {
            it = m_pending_local_fdb.erase(it);
        }
        else
        {
            ++it;
        }
    }

    for (uint32_t i = 0; i < attr_count; i++)
    {
        attribute = attr_list[i];
        switch (attribute.id)
        {
            case SAI_FDB_FLUSH_ATTR_BRIDGE_PORT_ID:
                {
                    mode |= FLUSH_BY_INTERFACE;
                    br_port_id = attribute.value.oid;
                    sai_object_type_t obj_type = objectTypeQuery(br_port_id);

                    if (obj_type != SAI_OBJECT_TYPE_BRIDGE_PORT)
                    {
                        SWSS_LOG_ERROR("SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID=%s expected to be PORT but is: %s",
                                sai_serialize_object_id(br_port_id).c_str(),
                                sai_serialize_object_type(obj_type).c_str());

                        return SAI_STATUS_FAILURE;
                    }
                }
                break;

            case SAI_FDB_FLUSH_ATTR_BV_ID:
                {
                    mode |= FLUSH_BY_BD_ID;
                    bd_id = attribute.value.u16;
                }
                break;

            case SAI_FDB_FLUSH_ATTR_ENTRY_TYPE:
                {
                    mode |= FLUSH_ALL;
                    is_static_entry = attribute.value.s32;
                    if ( is_static_entry == SAI_FDB_FLUSH_ENTRY_TYPE_STATIC)
                    {
                        SWSS_LOG_ERROR(" Cannot Flush STATIC FDB_ENTRY OBJECTS");
                        return SAI_STATUS_FAILURE;
                    }
                }
                break;

            default:
                SWSS_LOG_ERROR(" Invalid Attributes for fdb entry flush OBJECT");
                return SAI_STATUS_FAILURE;
                break;
        }
    }
    /*
       Here three cases are handled, the FDB_ENTRY's are flushed based on the Attributes set,
       1. If Interface and Type(DYNAMIC is expected here), FLUSH by Interface.
       2. If Bridge_ID(VLAN_ID for .1q) and Type(DYNAMIC is expected here), FLUSH by Bridge ID.
       3. If only Type (DYNAMIC) is set then SONiC FLUSH ALL the dynamic entries.
       */
    SWSS_LOG_NOTICE("VPP_FDB_FLUSH mode is : %d [1,5: Interface, 2,6: Bridge, 3,4,7: Flush ALL, 0: INVALID]", mode);

    /*
     * VPP's l2fib_flush_int/_bd/_all are lazy: they only bump the interface or
     * bridge domain sequence number and start one aging pass of the L2FIB
     * (SONiC's bridge domains don't age, so there is no other). That pass
     * walks the table in slices while the workers keep forwarding, and a frame
     * from a stale MAC before the pass reaches it takes l2learn's HIT_UPDATE
     * path (same sw_if_index, stale sequence number), which refreshes the
     * entry and raises no learn event. A MAC with steady traffic then survives
     * the flush and is never reported again, while SAI has already sent
     * FLUSHED for it. An ASIC removes the entry and the next frame is a fresh
     * learn, which is what orchagent expects.
     *
     * So a flush by bridge port, which orchagent sends when a port or LAG goes
     * operationally down, first deletes each MAC we know VPP holds on it. That
     * costs one VPP API call per MAC learned behind that one port or LAG,
     * under the API mutex. A flush of a VLAN or of the whole switch would cost
     * one per learned MAC on the switch, so those stay lazy only.
     */

    switch (mode)
    {
        case FLUSH_BY_INTERFACE:
        case FLUSH_BY_INTERFACE | FLUSH_ALL:/*flush by interface*/
            {
                /*
                 * L2 tunnels do not learn: the MAC addresses on a tunnel
                 * bridge port are the remote ones orchagent programs, and
                 * those the flush removed are gone from VPP already, above.
                 */
                if (is_tunnel_bridge_port(br_port_id))
                {
                    SWSS_LOG_NOTICE("Tunnel bridge port %s: no learned MACs to flush",
                            sai_serialize_object_id(br_port_id).c_str());
                    break;
                }

                if (!bridge_port_to_port_id(br_port_id, port_id))
                {
                    return SAI_STATUS_FAILURE;
                }

                sai_object_type_t obj_type = objectTypeQuery(port_id);

                /*
                 * orchagent flushes a LAG by its bridge port, e.g. when the
                 * LAG goes operationally down or a MAC is learned on it while
                 * it is down. The vslib layer above has already dropped the
                 * SAI entries and sent FLUSHED, so failing here would leave
                 * the MAC addresses in VPP's L2FIB and in m_vpp_fdb_entries:
                 * VPP never reports them again and SONiC never relearns them.
                 */
                if (obj_type != SAI_OBJECT_TYPE_PORT && obj_type != SAI_OBJECT_TYPE_LAG)
                {
                    SWSS_LOG_ERROR("SAI_BRIDGE_PORT_ATTR_PORT_ID=%s expected to be PORT or LAG but is: %s",
                            sai_serialize_object_id(port_id).c_str(),
                            sai_serialize_object_type(obj_type).c_str());
                    return SAI_STATUS_FAILURE;
                }
                std::string ifname = m_ifaceRegistry.resolveHwIfName(port_id, 0);

                if (!ifname.empty())
                {
                    const char *hwif_name = ifname.c_str();
                    vpp_fdb_entries_delete_from_l2fib("by interface " + ifname,
                            [this, port_id](const VppFdbKey&, uint32_t sw_if_index) {
                                return m_ifaceRegistry.resolveIfOid(sw_if_index) == port_id;
                            });
                    auto ret = l2fib_flush_int(hwif_name);
                    SWSS_LOG_NOTICE(" Flush by interface on hwif_name %s  Successful ret_val: %d", hwif_name, ret);
                    vpp_fdb_entries_invalidate_by_port(port_id);
                }
                else
                {
                    SWSS_LOG_ERROR("Flush Interface FDB: Invalid ObjectID for the hwif on this bridge");

                    return SAI_STATUS_FAILURE;
                }
            }
            break;

        case FLUSH_BY_BD_ID:
        case FLUSH_BY_BD_ID | FLUSH_ALL: /*flush by bd_id/vlan id*/
            {
                auto ret = l2fib_flush_bd(bd_id);
                SWSS_LOG_NOTICE(" Flush on bd_id %d Successfull ret_val: %d",bd_id, ret);
                vpp_fdb_entries_invalidate_by_bd(bd_id);
            }
            break;

        case FLUSH_BY_INTERFACE | FLUSH_BY_BD_ID:
        case FLUSH_ALL:
        case FLUSH_BY_INTERFACE| FLUSH_BY_BD_ID| FLUSH_ALL: /*flush all*/
            {
                auto ret = l2fib_flush_all();
                SWSS_LOG_NOTICE(" Flush ALL fdb entry ret_val: %d", ret);
                vpp_fdb_entries_invalidate_all();
            }
            break;

        default:
            SWSS_LOG_ERROR(" Unable to find attrs for FDB_FLUSH %d", mode);
            return SAI_STATUS_FAILURE;
            break;

    }

    return SAI_STATUS_SUCCESS;
}

bool SwitchVpp::generateFdbLearnedOrMoveEvent(const VppFdbKey &key, uint32_t sw_if_index, sai_fdb_event_t event_type)
{
    SWSS_LOG_ENTER();

    bool is_move = (event_type == SAI_FDB_EVENT_MOVE);

    /*
     * resolveIfOid() is the only lookup that can resolve a SUB-INTERFACE index.
     * VPP reports the sub-interface sw_if_index in FDB learn events and it
     * walks from the sub-interface record up to its parent's PORT/LAG oid --
     * which is what SAI_BRIDGE_PORT_ATTR_PORT_ID carries and what
     * findBridgeVlanForPortVlan() matches on below. A BVI never sources an FDB
     * event, so a VLAN oid cannot come back here.
     */
    sai_object_id_t port_id = m_ifaceRegistry.resolveIfOid(sw_if_index);
    if (port_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_ERROR("FDB: cannot resolve port OID for sw_if_index %u", sw_if_index);
        return false;
    }

    sai_object_id_t bv_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t bridge_port_id = SAI_NULL_OBJECT_ID;

    findBridgeVlanForPortVlan(port_id, (sai_vlan_id_t)key.bd_id, bv_id, bridge_port_id);

    if (bv_id == SAI_NULL_OBJECT_ID || bridge_port_id == SAI_NULL_OBJECT_ID)
    {
        SWSS_LOG_ERROR("FDB: bv_id or bridge_port not found for sw_if_index %u bd %u",
                       sw_if_index, key.bd_id);
        return false;
    }

    std::set<FdbInfo>::iterator existing_it = m_fdb_info_set.end();
    FdbInfo fi;

    fi.m_fdbEntry.switch_id = m_switch_id;
    fi.m_fdbEntry.bv_id = bv_id;
    memcpy(fi.m_fdbEntry.mac_address, key.mac, sizeof(sai_mac_t));

    /*
     * A MAC address SAI holds but VPP did not learn here, which VPP has just
     * moved to a local port, since it was not static:
     * - a remote one;
     * - an FDB entry orchagent created, which VPP doesn't age until it moves
     *   it, and from then on ages like a learned MAC.
     * That is a move for orchagent too, and the only event that updates an
     * existing entry (a LEARNED for it is ignored). The move tracks the MAC,
     * so that its aging is reported.
     */
    bool sai_has_entry = m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(
            sai_serialize_fdb_entry(fi.m_fdbEntry)) != 0;

    if (!is_move && sai_has_entry)
    {
        SWSS_LOG_NOTICE("FDB: MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u has a SAI entry already, reporting a move",
                        key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5], key.bd_id);
        is_move = true;
        event_type = SAI_FDB_EVENT_MOVE;
    }

    if (is_move)
    {
        FdbInfo fi_search;
        fi_search.setVlanId((sai_vlan_id_t)key.bd_id);
        memcpy(fi_search.m_fdbEntry.mac_address, key.mac, sizeof(sai_mac_t));

        existing_it = m_fdb_info_set.find(fi_search);
        if (existing_it != m_fdb_info_set.end())
        {
            fi = *existing_it;
        }
        else if (!sai_has_entry)
        {
            SWSS_LOG_WARN("FDB: entry not found in m_fdb_info_set for bd %u, treating as learn",
                          key.bd_id);
            return generateFdbLearnedOrMoveEvent(key, sw_if_index, SAI_FDB_EVENT_LEARNED);
        }
        else if (!vppMovesFdbEntry(sai_serialize_fdb_entry(fi.m_fdbEntry)))
        {
            /*
             * VPP doesn't move a static entry: the event was sent before
             * orchagent made the MAC's FDB entry static.
             */
            SWSS_LOG_INFO("FDB: MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u has a static FDB entry, not moved",
                          key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5], key.bd_id);
            return false;
        }
    }

    fi.setBridgePortId(bridge_port_id);
    fi.setPortId(port_id);
    fi.setVlanId((sai_vlan_id_t)key.bd_id);
    fi.setTimestamp((uint32_t)time(NULL));

    sai_attribute_t attrs[2];
    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_DYNAMIC;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attrs[1].value.oid = bridge_port_id;

    sai_fdb_event_notification_data_t data;
    data.event_type = event_type;
    data.fdb_entry = fi.getFdbEntry();
    data.attr_count = 2;
    data.attr = attrs;

    auto sid = sai_serialize_fdb_entry(data.fdb_entry);
    sai_status_t status;

    if (is_move)
    {
        status = set_internal(SAI_OBJECT_TYPE_FDB_ENTRY, sid, &attrs[0]);

        if (status == SAI_STATUS_SUCCESS)
            status = set_internal(SAI_OBJECT_TYPE_FDB_ENTRY, sid, &attrs[1]);
    }
    else
        status = create_internal(SAI_OBJECT_TYPE_FDB_ENTRY, sid, m_switch_id, 2, attrs);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("FDB: %s failed for %s: %s",
                       is_move ? "set_internal" : "create_internal",
                       sid.c_str(), sai_serialize_status(status).c_str());
        return false;
    }

    if (is_move && existing_it != m_fdb_info_set.end())
        m_fdb_info_set.erase(existing_it);
    m_fdb_info_set.insert(fi);

    // VPP moved it in data plane, so it is no longer held as a provisioned target
    m_remote_fdb.erase(sid);
    m_local_fdb.erase(sid);
    m_pending_local_fdb.erase(sid);

    send_fdb_event_notification(data);

    SWSS_LOG_NOTICE("FDB: notified %s for MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u sw_if_index %u",
                    is_move ? "MOVE" : "LEARNED",
                    key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5],
                    key.bd_id, sw_if_index);
    return true;
}

/*
 * The dynamic FDB entry orchagent created for a MAC VPP reports on
 * sw_if_index, if any. VPP reports the deletion of such an entry only once
 * traffic has moved it, as the move clears age-not (see
 * vpp_set_fdb_aging_time()). saivpp tracks the entry from its move, but misses
 * that if VPP moved it away and back while its events were lost: the resync
 * then finds it on its own port.
 */
bool SwitchVpp::findCreatedFdbEntry(const VppFdbKey &key, uint32_t sw_if_index, FdbInfo &fi)
{
    SWSS_LOG_ENTER();

    return findCreatedFdbEntryInBv(key, fdbBvIdOf(key, sw_if_index), fi);
}

sai_object_id_t SwitchVpp::fdbBvIdOf(const VppFdbKey &key, uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    sai_object_id_t bv_id = SAI_NULL_OBJECT_ID;
    sai_object_id_t bridge_port_id = SAI_NULL_OBJECT_ID;

    findBridgeVlanForPortVlan(m_ifaceRegistry.resolveIfOid(sw_if_index),
                              (sai_vlan_id_t)key.bd_id, bv_id, bridge_port_id);

    return bv_id;
}

// The same, in the VLAN or bridge bv_id the MAC was taken in
bool SwitchVpp::findCreatedFdbEntryInBv(const VppFdbKey &key, sai_object_id_t bv_id, FdbInfo &fi)
{
    SWSS_LOG_ENTER();

    if (bv_id == SAI_NULL_OBJECT_ID)
    {
        return false;
    }

    fi = FdbInfo();
    fi.m_fdbEntry.switch_id = m_switch_id;
    fi.m_fdbEntry.bv_id = bv_id;
    memcpy(fi.m_fdbEntry.mac_address, key.mac, sizeof(sai_mac_t));

    auto sid = sai_serialize_fdb_entry(fi.m_fdbEntry);
    auto &fdbs = m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY);

    if (fdbs.find(sid) == fdbs.end())
    {
        return false;
    }

    sai_attribute_t attrs[2];
    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;

    // VPP doesn't age a static entry
    if (get(SAI_OBJECT_TYPE_FDB_ENTRY, sid, 2, attrs) != SAI_STATUS_SUCCESS ||
        attrs[0].value.s32 != SAI_FDB_ENTRY_TYPE_DYNAMIC)
    {
        return false;
    }

    fi.setBridgePortId(attrs[1].value.oid);
    fi.setVlanId((sai_vlan_id_t)key.bd_id);
    fi.setTimestamp((uint32_t)time(NULL));

    return true;
}

/*
 * Whether VPP holds an FDB entry SAI has as an L2FIB entry it can move: VPP
 * doesn't move a static one. orchagent's static entries are static in VPP,
 * except a remote one it allows to move (remote_fdb_target()).
 */
bool SwitchVpp::vppMovesFdbEntry(const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    auto type = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_TYPE);

    if (type == nullptr || type->value.s32 != SAI_FDB_ENTRY_TYPE_STATIC)
    {
        return true;
    }

    auto allow_move = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_ALLOW_MAC_MOVE);

    if (allow_move && allow_move->value.booldata &&
            (m_remote_fdb.count(serializedObjectId) || m_local_fdb.count(serializedObjectId)))
    {
        return true;
    }

    return false;
}

/*
 * Whether a VPP L2FIB row is from a bridge domain its interface is in, and so
 * gated like MAC events. VPP keeps the row of an interface that left a bridge
 * domain -- flushed then -- only until its aging scan deletes it.
 */
bool SwitchVpp::isCurrentL2fibRow(const vpp_l2fib_entry_t &e)
{
    SWSS_LOG_ENTER();

    auto rec = m_ifaceRegistry.findBySwIfIndex(e.sw_if_index);

    return rec && rec->hasBdId() && rec->getBdId() == e.bd_id;
}

// VPP's L2FIB entry for a MAC, if it has a current one
SwitchVpp::L2fibLookup SwitchVpp::lookupL2fibMac(const VppFdbKey &key, vpp_l2fib_entry_t &entry)
{
    SWSS_LOG_ENTER();

    struct Lookup
    {
        const VppFdbKey *key;
        vpp_l2fib_entry_t *entry;
        bool found;
    } lookup = {&key, &entry, false};

    if (vpp_l2fib_dump(key.bd_id, [](const vpp_l2fib_entry_t *e, void *ctx)
                       {
                           auto l = static_cast<Lookup *>(ctx);

                           if (e->bd_id == l->key->bd_id && memcmp(e->mac, l->key->mac, sizeof(e->mac)) == 0)
                           {
                               *l->entry = *e;
                               l->found = true;
                           }
                       }, &lookup) != 0)
    {
        return L2fibLookup::FAILED;
    }

    return lookup.found && isCurrentL2fibRow(entry) ? L2fibLookup::PRESENT : L2fibLookup::ABSENT;
}

/*
 * Bring a MAC in line with VPP's L2FIB, for a MAC event that may be stale:
 *
 * - one for a MAC orchagent has a dynamic FDB entry for, which saivpp doesn't
 *   track: it may have waited in the queue while orchagent removed the entry
 *   and created it again;
 * - a MOVE for a MAC saivpp doesn't track, which may have waited while
 *   orchagent removed the entry;
 * - an event queued again after a failed L2FIB dump, behind the events VPP
 *   sent later.
 *
 * VPP's L2FIB as it is now decides, as in resyncFdbWithVpp(). A MAC VPP has
 * on the port of orchagent's entry is left alone: VPP doesn't age an entry
 * orchagent created, unless it moved it (vpp_set_fdb_aging_time()), and if it
 * moved it away and back, its DELETE comes here. The event is queued again
 * if the L2FIB can't be dumped, with the bridge domain and VLAN it is taken
 * in: its interface may leave them before the retry, which takes it all the
 * same.
 */
void SwitchVpp::reconcileFdbEntryWithVpp(const VppFdbKey &key, const VppMacEvent &ev)
{
    SWSS_LOG_ENTER();

    sai_object_id_t mac_bv_id = ev.retry ? ev.bv_id : fdbBvIdOf(key, ev.sw_if_index);

    vpp_l2fib_entry_t entry = {};
    L2fibLookup lookup = lookupL2fibMac(key, entry);

    if (lookup == L2fibLookup::FAILED)
    {
        SWSS_LOG_WARN("FDB: L2FIB dump failed, MAC event for %02x:%02x:%02x:%02x:%02x:%02x bd %u will be retried",
                      key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5], key.bd_id);

        // The next aging pass retries it, as for a failed resync
        VppMacEvent again = ev;
        again.retry = true;
        again.bd_id = key.bd_id;
        again.bv_id = mac_bv_id;

        std::lock_guard<std::mutex> lock(m_mac_event_queue_mutex);
        m_mac_event_queue.push(again);
        return;
    }

    bool present = lookup == L2fibLookup::PRESENT;
    auto it = m_vpp_fdb_entries.find(key);

    if (it != m_vpp_fdb_entries.end())
    {
        if (!present)
        {
            if (generateFdbAgedEvent(key))
                m_vpp_fdb_entries.erase(it);
        }
        else if (entry.sw_if_index != it->second &&
                 generateFdbLearnedOrMoveEvent(key, entry.sw_if_index, SAI_FDB_EVENT_MOVE))
        {
            it->second = entry.sw_if_index;
        }
        return;
    }

    FdbInfo created;

    if (findCreatedFdbEntryInBv(key, mac_bv_id, created))
    {
        if (!present)
        {
            SWSS_LOG_NOTICE("FDB: VPP deleted MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u of an FDB entry orchagent created",
                            key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5], key.bd_id);
            m_fdb_info_set.insert(created);
            generateFdbAgedEvent(key);
            return;
        }

        sai_object_id_t bv_id = SAI_NULL_OBJECT_ID;
        sai_object_id_t bridge_port_id = SAI_NULL_OBJECT_ID;

        findBridgeVlanForPortVlan(m_ifaceRegistry.resolveIfOid(entry.sw_if_index),
                                  (sai_vlan_id_t)key.bd_id, bv_id, bridge_port_id);

        if (!entry.is_static && bridge_port_id != created.getBridgePortId() &&
            generateFdbLearnedOrMoveEvent(key, entry.sw_if_index, SAI_FDB_EVENT_MOVE))
        {
            m_vpp_fdb_entries[key] = entry.sw_if_index;
        }
        return;
    }

    // Neither tracked nor orchagent's dynamic entry: a MAC VPP learned
    if (present && !entry.is_static &&
        generateFdbLearnedOrMoveEvent(key, entry.sw_if_index, SAI_FDB_EVENT_LEARNED))
    {
        m_vpp_fdb_entries[key] = entry.sw_if_index;
    }
}

bool SwitchVpp::generateFdbAgedEvent(const VppFdbKey &key)
{
    SWSS_LOG_ENTER();

    FdbInfo fi_search;
    fi_search.setVlanId((sai_vlan_id_t)key.bd_id);
    memcpy(fi_search.m_fdbEntry.mac_address, key.mac, sizeof(sai_mac_t));

    auto it = m_fdb_info_set.find(fi_search);
    if (it == m_fdb_info_set.end())
    {
        SWSS_LOG_ERROR("FDB: entry not found in m_fdb_info_set for bd %u", key.bd_id);
        return false;
    }

    FdbInfo fi = *it;

    sai_attribute_t attrs[2];
    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_DYNAMIC;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attrs[1].value.oid = fi.getBridgePortId();

    sai_fdb_event_notification_data_t data;
    data.event_type = SAI_FDB_EVENT_AGED;
    data.fdb_entry = fi.getFdbEntry();
    data.attr_count = 2;
    data.attr = attrs;

    auto sid = sai_serialize_fdb_entry(data.fdb_entry);
    remove_internal(SAI_OBJECT_TYPE_FDB_ENTRY, sid);
    m_pending_local_fdb.erase(sid);

    m_fdb_info_set.erase(it);

    send_fdb_event_notification(data);

    SWSS_LOG_NOTICE("FDB: notified AGED for MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u",
                    key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5], key.bd_id);
    return true;
}

/*
 * The VPP event connection was re-established, so MAC events VPP generated
 * meanwhile are lost: a lost DELETE leaves a stale entry, a lost MOVE a wrong
 * port, a lost ADD a missing one, and VPP re-learning the MAC does not repair
 * the first two (ADD for a known key is skipped). Bring m_vpp_fdb_entries and
 * the FDB notifications in line with VPP's L2FIB.
 *
 * Runs on the aging thread under MUTEX(). Events queued behind the RESYNC
 * marker are applied afterwards, in order, so a change VPP makes after the dump
 * still lands. Entries VPP ages out after its re-subscription flush are still
 * in the dump; their DELETE events follow.
 *
 * Returns false, changing nothing, if VPP's L2FIB cannot be dumped.
 */
bool SwitchVpp::resyncFdbWithVpp()
{
    SWSS_LOG_ENTER();

    std::vector<vpp_l2fib_entry_t> dump;

    if (vpp_l2fib_dump(~0u, [](const vpp_l2fib_entry_t *e, void *ctx)
                       { static_cast<std::vector<vpp_l2fib_entry_t> *>(ctx)->push_back(*e); }, &dump) != 0)
    {
        SWSS_LOG_ERROR("FDB: L2FIB dump failed, FDB resync with VPP will be retried");
        return false;
    }

    // VPP's learned MACs, keyed and gated like MAC events
    std::map<VppFdbKey, uint32_t> vpp_macs;

    for (const auto &e : dump)
    {
        if (e.is_static || !isCurrentL2fibRow(e))
            continue;

        VppFdbKey key;
        memcpy(key.mac, e.mac, sizeof(key.mac));
        key.bd_id = e.bd_id;
        vpp_macs[key] = e.sw_if_index;
    }

    size_t aged = 0, learned = 0, moved = 0;

    for (auto it = m_vpp_fdb_entries.begin(); it != m_vpp_fdb_entries.end(); )
    {
        if (vpp_macs.find(it->first) != vpp_macs.end())
        {
            ++it;
            continue;
        }

        generateFdbAgedEvent(it->first);
        SWSS_LOG_INFO("FDB: resync aged MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u sw_if_index %u (not in VPP L2FIB)",
                      it->first.mac[0], it->first.mac[1], it->first.mac[2],
                      it->first.mac[3], it->first.mac[4], it->first.mac[5],
                      it->first.bd_id, it->second);
        it = m_vpp_fdb_entries.erase(it);
        aged++;
    }

    auto &fdb_objects = m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY);

    for (const auto &m : vpp_macs)
    {
        auto it = m_vpp_fdb_entries.find(m.first);

        if (it == m_vpp_fdb_entries.end())
        {
            // VPP also holds the FDB entries orchagent programs: not learned MACs
            sai_object_id_t bv_id = SAI_NULL_OBJECT_ID;
            sai_object_id_t bridge_port_id = SAI_NULL_OBJECT_ID;

            findBridgeVlanForPortVlan(m_ifaceRegistry.resolveIfOid(m.second),
                                      (sai_vlan_id_t)m.first.bd_id, bv_id, bridge_port_id);

            sai_fdb_entry_t fdb_entry = {};
            fdb_entry.switch_id = m_switch_id;
            fdb_entry.bv_id = bv_id;
            memcpy(fdb_entry.mac_address, m.first.mac, sizeof(sai_mac_t));

            if (fdb_objects.find(sai_serialize_fdb_entry(fdb_entry)) != fdb_objects.end())
            {
                /*
                 * An FDB entry orchagent created: VPP doesn't age it, unless
                 * it moved it to another port, as it may have while its MOVE
                 * event was lost. Take that move, so the entry is tracked.
                 */
                FdbInfo created;

                if (findCreatedFdbEntry(m.first, m.second, created) &&
                    created.getBridgePortId() != bridge_port_id &&
                    generateFdbLearnedOrMoveEvent(m.first, m.second, SAI_FDB_EVENT_MOVE))
                {
                    m_vpp_fdb_entries[m.first] = m.second;
                    moved++;
                    SWSS_LOG_INFO("FDB: resync moved MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u to sw_if_index %u (FDB entry orchagent created)",
                                  m.first.mac[0], m.first.mac[1], m.first.mac[2],
                                  m.first.mac[3], m.first.mac[4], m.first.mac[5],
                                  m.first.bd_id, m.second);
                }
                continue;
            }

            if (generateFdbLearnedOrMoveEvent(m.first, m.second, SAI_FDB_EVENT_LEARNED))
            {
                m_vpp_fdb_entries[m.first] = m.second;
                learned++;
                SWSS_LOG_INFO("FDB: resync learned MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u sw_if_index %u (not in FDB)",
                              m.first.mac[0], m.first.mac[1], m.first.mac[2],
                              m.first.mac[3], m.first.mac[4], m.first.mac[5],
                              m.first.bd_id, m.second);
            }
        }
        else if (it->second != m.second &&
                 generateFdbLearnedOrMoveEvent(m.first, m.second, SAI_FDB_EVENT_MOVE))
        {
            SWSS_LOG_INFO("FDB: resync moved MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u sw_if_index %u -> %u",
                          m.first.mac[0], m.first.mac[1], m.first.mac[2],
                          m.first.mac[3], m.first.mac[4], m.first.mac[5],
                          m.first.bd_id, it->second, m.second);
            it->second = m.second;
            moved++;
        }
    }

    SWSS_LOG_NOTICE("FDB: resynced with VPP L2FIB (%zu learned MACs): %zu aged, %zu learned, %zu moved",
                    vpp_macs.size(), aged, learned, moved);
    return true;
}

void SwitchVpp::swif_bdid_track(const char *hwif_name, uint32_t bd_id)
{
    SWSS_LOG_ENTER();
    uint32_t swif = vpp_get_swif_idx_by_name(hwif_name);
    if (swif != (uint32_t)~0u)
    {
        /*
         * bd_id is the FDB drop gate, so it has to be attached to the interface
         * it describes and torn down with it.
         */
         //@todo: can this be moved to when the subif is created, add to the bd?
        m_ifaceRegistry.bindSwIfIndex(hwif_name, swif);
        m_ifaceRegistry.setBdId(hwif_name, bd_id);

        SWSS_LOG_NOTICE("FDB: tracking sw_if_index %u -> bd %u for %s",
                        swif, bd_id, hwif_name);
    }
    else
    {
        // vpp_get_swif_idx_by_name() resolves against a locally cached
        // interface table populated by sw_interface_dump. A miss here means
        // every MAC learn/age event VPP reports for this interface will be
        // dropped (its sw_if_index carries no bd_id), silently
        // desyncing the VPP L2FIB from ASIC_DB/STATE_DB.
        SWSS_LOG_ERROR("FDB: cannot resolve sw_if_index for %s (bd %u); "
                       "MAC events for this interface will be dropped",
                       hwif_name, bd_id);
    }
}

void SwitchVpp::swif_bdid_untrack(const char *hwif_name)
{
    SWSS_LOG_ENTER();

    /*
     * Keyed by name, so this still works when a sw_if_index lookup would miss --
     * which is exactly the leak the old code had, since it derived the index
     * from the name at teardown and silently did nothing on a miss.
     * The record survives: leaving a bridge domain is not the end of the
     * interface.
     */
    m_ifaceRegistry.clearBdId(hwif_name);
}

/*
 * VPP ages in whole minutes, so round up, which also keeps a short aging time
 * from turning aging off. VPP keeps an entry's last-seen time to the minute
 * and scans every 60 s, so an entry ages between mac_age - 1 and mac_age + 1
 * minutes after the last frame from its MAC. mac_age is a u8: longer aging
 * times age after 255 minutes.
 */
uint8_t SwitchVpp::fdb_aging_time_to_mac_age(uint32_t aging_time)
{
    SWSS_LOG_ENTER();

    if (aging_time == 0)
    {
        return 0;
    }

    uint64_t minutes = ((uint64_t)aging_time + 59) / 60;

    return (uint8_t)std::min<uint64_t>(minutes, UINT8_MAX);
}

uint32_t SwitchVpp::switch_fdb_aging_time()
{
    SWSS_LOG_ENTER();

    // Read the stored attribute directly: get() logs every switch attribute read
    auto &switches = m_objectHash.at(SAI_OBJECT_TYPE_SWITCH);
    auto sw = switches.find(sai_serialize_object_id(m_switch_id));

    if (sw == switches.end())
    {
        return 0;
    }

    auto md = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_FDB_AGING_TIME);
    auto attr = sw->second.find(md->attridname);

    return attr == sw->second.end() ? 0 : attr->second->getAttr()->value.u32;
}

std::set<uint32_t> SwitchVpp::vpp_vlan_bridge_domains()
{
    SWSS_LOG_ENTER();

    // Not from the VLAN_MEMBER objects: the default VLAN's members, which
    // SwitchStateBase creates with the switch, never reach VPP, so VPP has no
    // bridge domain for them. Not a bridge domain with only a BVI either: VPP
    // doesn't learn on a BVI, and the first member to join sets it.
    return m_ifaceRegistry.collectMemberBdIds();
}

/*
 * Only learned MACs age. VPP never ages an entry added over its API
 * (l2fib_add_entry() marks it age-not), so an FDB entry SAI creates, even a
 * dynamic one, stays until SAI removes it, and no DELETE event comes for it.
 * If traffic moves it to another port, VPP reports the move and from then on
 * ages it like a learned MAC; generateFdbLearnedOrMoveEvent() tracks it then,
 * or, if its moves were missed, its DELETE finds it (findCreatedFdbEntry()).
 */
sai_status_t SwitchVpp::vpp_set_fdb_aging_time(uint32_t aging_time)
{
    SWSS_LOG_ENTER();

    uint8_t mac_age = fdb_aging_time_to_mac_age(aging_time);

    // set() runs before the attribute is stored: this compares with the
    // previous aging time, which the bridge domains have unless VPP failed to
    // set one since
    if (m_fdb_mac_age_applied && mac_age == fdb_aging_time_to_mac_age(switch_fdb_aging_time()))
    {
        SWSS_LOG_INFO("FDB: aging time %u s keeps MAC age %u min", aging_time, mac_age);
        return SAI_STATUS_SUCCESS;
    }

    if (aging_time > UINT8_MAX * 60u)
    {
        SWSS_LOG_WARN("FDB: aging time %u s is longer than VPP supports, aging after %u minutes",
                      aging_time, mac_age);
    }

    auto bd_ids = vpp_vlan_bridge_domains();
    size_t failed = 0;

    for (auto bd_id: bd_ids)
    {
        if (vpp_bridge_domain_set_mac_age(bd_id, mac_age) != 0)
        {
            SWSS_LOG_ERROR("FDB: failed to set MAC age %u min on bridge domain %u", mac_age, bd_id);
            failed++;
        }
    }

    // After a failure, the bridge domains don't all have the stored aging
    // time anymore, so the next one is set on all of them
    m_fdb_mac_age_applied = (failed == 0);

    if (failed != 0)
    {
        SWSS_LOG_ERROR("FDB: aging time %u s not set: MAC age %u min failed on %zu of %zu VLAN bridge domains",
                       aging_time, mac_age, failed, bd_ids.size());
        return SAI_STATUS_FAILURE;
    }

    SWSS_LOG_NOTICE("FDB: aging time %u s: MAC age %u min on %zu VLAN bridge domains",
                    aging_time, mac_age, bd_ids.size());

    return SAI_STATUS_SUCCESS;
}

void SwitchVpp::vpp_apply_fdb_aging_time(uint32_t bd_id, bool bd_has_member)
{
    SWSS_LOG_ENTER();

    // A bridge domain with a member has the MAC age of the stored aging time,
    // unless VPP failed to set one since
    if (bd_has_member && m_fdb_mac_age_applied)
    {
        return;
    }

    uint8_t mac_age = fdb_aging_time_to_mac_age(switch_fdb_aging_time());

    /*
     * Also 0: a bridge domain without a member can have any MAC age. VPP
     * keeps the bridge domain of a VLAN with a router interface when its last
     * member leaves, as the BVI is still in it, with its MAC age, which an
     * aging time set since skipped. And VPP creates a bridge domain in the
     * slot of a deleted one without resetting its MAC age.
     */
    if (vpp_bridge_domain_set_mac_age(bd_id, mac_age) != 0)
    {
        // The member still comes up; the next aging time set reaches this bridge domain
        SWSS_LOG_ERROR("FDB: failed to set MAC age %u min on bridge domain %u", mac_age, bd_id);
        m_fdb_mac_age_applied = false;
    }
}

size_t SwitchVpp::vpp_fdb_entries_delete_from_l2fib(
        _In_ const std::string& scope,
        _In_ const std::function<bool(const VppFdbKey&, uint32_t)>& inScope)
{
    SWSS_LOG_ENTER();

    /*
     * The flush covers dynamic entries only, so leave a MAC that SAI holds as
     * static to orchagent, like VPP's own flush leaves a static L2FIB entry.
     * The vslib layer has already dropped the dynamic SAI entries in scope.
     */
    std::set<VppFdbKey> staticKeys;

    for (const auto& kv: m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY))
    {
        auto type = kv.second.find("SAI_FDB_ENTRY_ATTR_TYPE");

        if (type == kv.second.end() || type->second->getAttr()->value.s32 != SAI_FDB_ENTRY_TYPE_STATIC)
        {
            continue;
        }

        sai_fdb_entry_t fdb;
        sai_deserialize_fdb_entry(kv.first, fdb);

        sai_attribute_t attr;
        attr.id = SAI_VLAN_ATTR_VLAN_ID;

        if (objectTypeQuery(fdb.bv_id) != SAI_OBJECT_TYPE_VLAN ||
                get(SAI_OBJECT_TYPE_VLAN, fdb.bv_id, 1, &attr) != SAI_STATUS_SUCCESS)
        {
            continue;
        }

        VppFdbKey key;
        memcpy(key.mac, fdb.mac_address, sizeof(key.mac));
        key.bd_id = attr.value.u16;

        staticKeys.insert(key);
    }

    size_t selected = 0;
    size_t deleted = 0;

    for (const auto& kv: m_vpp_fdb_entries)
    {
        const VppFdbKey& key = kv.first;
        uint32_t sw_if_index = kv.second;

        if (!inScope(key, sw_if_index))
        {
            continue;
        }

        if (staticKeys.count(key))
        {
            SWSS_LOG_INFO("FDB flush %s: MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u is static in SAI, left in the L2FIB",
                          scope.c_str(),
                          key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5], key.bd_id);
            continue;
        }

        selected++;

        /*
         * l2fib_add_del() takes the interface by name and VPP deletes the
         * entry only while it still sits on that interface, so use the
         * interface VPP reported the MAC on: a sub-interface for a tagged
         * member, the port or bond itself for an untagged one.
         */
        auto intf = m_ifaceRegistry.findBySwIfIndex(sw_if_index);

        if (!intf)
        {
            SWSS_LOG_WARN("FDB flush %s: no interface for sw_if_index %u of MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u, left to the lazy flush",
                          scope.c_str(), sw_if_index,
                          key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5], key.bd_id);
            continue;
        }

        int ret = l2fib_add_del(intf->getHwifName().c_str(), key.mac, key.bd_id, false, false);

        if (ret == 0)
        {
            deleted++;
        }
        else
        {
            // e.g. VPP aged the MAC out or moved it since it was reported
            SWSS_LOG_INFO("FDB flush %s: L2FIB delete of MAC %02x:%02x:%02x:%02x:%02x:%02x bd %u on %s returned %d",
                          scope.c_str(),
                          key.mac[0], key.mac[1], key.mac[2], key.mac[3], key.mac[4], key.mac[5], key.bd_id,
                          intf->getHwifName().c_str(), ret);
        }
    }

    SWSS_LOG_NOTICE("FDB flush %s: deleted %zu of %zu tracked MACs from the L2FIB before the lazy flush",
                    scope.c_str(), deleted, selected);

    return deleted;
}

void SwitchVpp::vpp_fdb_entries_invalidate_all()
{
    SWSS_LOG_ENTER();
    SWSS_LOG_INFO("FDB: invalidating all %zu m_vpp_fdb_entries", m_vpp_fdb_entries.size());
    m_vpp_fdb_entries.clear();
}

void SwitchVpp::vpp_fdb_entries_invalidate_by_bd(uint32_t bd_id)
{
    SWSS_LOG_ENTER();
    size_t before = m_vpp_fdb_entries.size();
    for (auto it = m_vpp_fdb_entries.begin(); it != m_vpp_fdb_entries.end(); )
    {
        if (it->first.bd_id == bd_id)
            it = m_vpp_fdb_entries.erase(it);
        else
            ++it;
    }
    SWSS_LOG_INFO("FDB: invalidated by bd_id=%u, removed %zu entries, %zu remain",
                  bd_id, before - m_vpp_fdb_entries.size(), m_vpp_fdb_entries.size());
}

void SwitchVpp::vpp_fdb_entries_invalidate_by_port(sai_object_id_t port_id)
{
    SWSS_LOG_ENTER();
    size_t before = m_vpp_fdb_entries.size();
    for (auto it = m_vpp_fdb_entries.begin(); it != m_vpp_fdb_entries.end(); )
    {
        if (m_ifaceRegistry.resolveIfOid(it->second) == port_id)
            it = m_vpp_fdb_entries.erase(it);
        else
            ++it;
    }
    SWSS_LOG_INFO("FDB: invalidated by port_id=%s, removed %zu entries, %zu remain",
                  sai_serialize_object_id(port_id).c_str(),
                  before - m_vpp_fdb_entries.size(), m_vpp_fdb_entries.size());
}

const sai_attribute_t* SwitchVpp::stored_attr(
        _In_ sai_object_type_t object_type,
        _In_ const std::string &serializedObjectId,
        _In_ sai_attr_id_t attr_id)
{
    SWSS_LOG_ENTER();

    auto meta = sai_metadata_get_attr_metadata(object_type, attr_id);

    if (meta == NULL)
    {
        return nullptr;
    }

    auto &objects = m_objectHash.at(object_type);

    auto oit = objects.find(serializedObjectId);

    if (oit == objects.end())
    {
        return nullptr;
    }

    auto ait = oit->second.find(meta->attridname);

    return ait == oit->second.end() ? nullptr : ait->second->getAttr();
}

bool SwitchVpp::vlan_id_of_bv(
        _In_ sai_object_id_t bv_id,
        _Out_ uint16_t& vlan_id)
{
    SWSS_LOG_ENTER();

    vlan_id = 0;

    if (objectTypeQuery(bv_id) != SAI_OBJECT_TYPE_VLAN)
    {
        return false;
    }

    auto attr = stored_attr(SAI_OBJECT_TYPE_VLAN, sai_serialize_object_id(bv_id), SAI_VLAN_ATTR_VLAN_ID);

    if (attr == nullptr)
    {
        return false;
    }

    vlan_id = attr->value.u16;

    return true;
}

bool SwitchVpp::is_vlan_router_mac(
        _In_ sai_object_id_t vlan_oid,
        _In_ const sai_mac_t mac)
{
    SWSS_LOG_ENTER();

    for (auto& kv: m_objectHash.at(SAI_OBJECT_TYPE_ROUTER_INTERFACE))
    {
        auto type = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first, SAI_ROUTER_INTERFACE_ATTR_TYPE);
        auto vlan = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first, SAI_ROUTER_INTERFACE_ATTR_VLAN_ID);

        if (type == nullptr || type->value.s32 != SAI_ROUTER_INTERFACE_TYPE_VLAN ||
                vlan == nullptr || vlan->value.oid != vlan_oid)
        {
            continue;
        }

        // the BVI's MAC: the router interface's, else the switch's (see vpp_create_bvi_interface())
        auto src_mac = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first, SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS);

        if (src_mac == nullptr)
        {
            src_mac = stored_attr(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switch_id), SAI_SWITCH_ATTR_SRC_MAC_ADDRESS);
        }

        if (src_mac && memcmp(src_mac->value.mac, mac, sizeof(sai_mac_t)) == 0)
        {
            return true;
        }
    }

    return false;
}

static bool is_zero_ip(
        _In_ const sai_ip_address_t& ip)
{
    SWSS_LOG_ENTER();

    if (ip.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
        return ip.addr.ip4 == 0;
    }

    for (auto b: ip.addr.ip6)
    {
        if (b != 0)
        {
            return false;
        }
    }

    return true;
}

bool SwitchVpp::remote_fdb_target(
        _In_ const std::string &serializedObjectId,
        _Out_ RemoteFdbTarget& target)
{
    SWSS_LOG_ENTER();

    auto bp = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID);

    if (bp == nullptr || objectTypeQuery(bp->value.oid) != SAI_OBJECT_TYPE_BRIDGE_PORT ||
            !is_tunnel_bridge_port(bp->value.oid))
    {
        return false;
    }

    auto tunnel = stored_attr(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bp->value.oid),
            SAI_BRIDGE_PORT_ATTR_TUNNEL_ID);

    if (tunnel == nullptr)
    {
        SWSS_LOG_ERROR("tunnel bridge port %s has no tunnel",
                sai_serialize_object_id(bp->value.oid).c_str());
        return false;
    }

    auto tunnel_sid = sai_serialize_object_id(tunnel->value.oid);

    auto src = stored_attr(SAI_OBJECT_TYPE_TUNNEL, tunnel_sid, SAI_TUNNEL_ATTR_ENCAP_SRC_IP);

    // the remote VTEP: the entry's endpoint, else the P2P tunnel's
    auto dst = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_ENDPOINT_IP);

    if (dst == nullptr || is_zero_ip(dst->value.ipaddr))
    {
        dst = stored_attr(SAI_OBJECT_TYPE_TUNNEL, tunnel_sid, SAI_TUNNEL_ATTR_ENCAP_DST_IP);
    }

    if (src == nullptr || dst == nullptr)
    {
        SWSS_LOG_NOTICE("FDB entry %s: no remote VTEP on its entry or tunnel %s, not programmed",
                serializedObjectId.c_str(), tunnel_sid.c_str());
        return false;
    }

    sai_fdb_entry_t fdb_entry;
    sai_deserialize_fdb_entry(serializedObjectId, fdb_entry);

    uint16_t vlan_id;

    if (!vlan_id_of_bv(fdb_entry.bv_id, vlan_id))
    {
        SWSS_LOG_NOTICE("FDB entry %s: bv_id is not a VLAN, not programmed", serializedObjectId.c_str());
        return false;
    }

    /*
     * Every VTEP with a gateway on the VLAN advertises the gateway MAC (an
     * anycast one is the same everywhere). VPP terminates frames to it with
     * the BVI's own L2FIB entry, which an entry on a tunnel would replace.
     */
    if (is_vlan_router_mac(fdb_entry.bv_id, fdb_entry.mac_address))
    {
        SWSS_LOG_NOTICE("FDB entry %s: the MAC of the VLAN's router interface stays on its BVI, not programmed",
                serializedObjectId.c_str());
        return false;
    }

    uint32_t sw_if_index;

    if (!m_tunnel_mgr.find_l2_vxlan_tunnel(src->value.ipaddr, dst->value.ipaddr, vlan_id, sw_if_index))
    {
        SWSS_LOG_NOTICE("FDB entry %s: no L2 tunnel to %s in VLAN %u yet, programmed when it is created",
                serializedObjectId.c_str(), sai_serialize_ip_address(dst->value.ipaddr).c_str(), vlan_id);
        return false;
    }

    /*
     * orchagent programs every remote MAC address as STATIC, and allows a
     * move unless the remote VTEP advertised it sticky. VPP does not move a
     * static L2FIB entry: a frame from that MAC on a local port is dropped.
     * A non-static one moves to the local port and VPP reports the move, so
     * a host that moves here is learned. Neither ages or goes with a lazy
     * flush, since VPP never ages a provisioned entry.
     */
    auto type = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_TYPE);
    auto allow_move = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_ALLOW_MAC_MOVE);

    target.sw_if_index = sw_if_index;
    target.bd_id = vlan_id;
    target.is_static = type && type->value.s32 == SAI_FDB_ENTRY_TYPE_STATIC &&
        !(allow_move && allow_move->value.booldata);

    return true;
}

void SwitchVpp::remote_fdb_sync(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    RemoteFdbTarget want;

    bool wanted = remote_fdb_target(serializedObjectId, want);

    auto it = m_remote_fdb.find(serializedObjectId);

    if (!wanted)
    {
        remote_fdb_forget(serializedObjectId);
        return;
    }

    if (it != m_remote_fdb.end() && it->second == want)
    {
        return;
    }

    sai_fdb_entry_t fdb_entry;
    sai_deserialize_fdb_entry(serializedObjectId, fdb_entry);

    auto mac = sai_serialize_mac(fdb_entry.mac_address);

    int ret = l2fib_add_del_by_index(want.sw_if_index, fdb_entry.mac_address, want.bd_id, true, want.is_static);

    if (ret != 0)
    {
        SWSS_LOG_ERROR("FDB: failed to add remote MAC %s bd %u on tunnel sw_if_index %u: %d",
                mac.c_str(), want.bd_id, want.sw_if_index, ret);
        return;
    }

    SWSS_LOG_NOTICE("FDB: remote MAC %s bd %u on tunnel sw_if_index %u%s%s",
            mac.c_str(), want.bd_id, want.sw_if_index, want.is_static ? " (static)" : "",
            it != m_remote_fdb.end() ? " (moved)" : "");

    // the add replaced the entry in its bridge domain; one in another goes
    if (it != m_remote_fdb.end() && it->second.bd_id != want.bd_id)
    {
        ret = l2fib_add_del_by_index(it->second.sw_if_index, fdb_entry.mac_address, it->second.bd_id, false, false);

        if (ret != 0)
        {
            SWSS_LOG_ERROR("FDB: failed to delete remote MAC %s from previous bd %u on tunnel sw_if_index %u: %d",
                    mac.c_str(), it->second.bd_id, it->second.sw_if_index, ret);
            return;
        }
    }

    m_remote_fdb[serializedObjectId] = want;
    m_pending_local_fdb.erase(serializedObjectId);

    auto lit = m_local_fdb.find(serializedObjectId);
    if (lit != m_local_fdb.end())
    {
        if (lit->second.bd_id == want.bd_id)
        {
            m_local_fdb.erase(lit);
        }
        else
        {
            local_fdb_forget(serializedObjectId);
        }
    }

    /*
     * VPP no longer holds a MAC address it learned here, so forget it was
     * learned: a flush must not delete or report it, and if the host comes
     * back, VPP reports the move.
     */
    VppFdbKey key;
    memcpy(key.mac, fdb_entry.mac_address, sizeof(key.mac));
    key.bd_id = want.bd_id;
    m_vpp_fdb_entries.erase(key);

    FdbInfo fi;
    fi.setVlanId((sai_vlan_id_t)want.bd_id);
    memcpy(fi.m_fdbEntry.mac_address, fdb_entry.mac_address, sizeof(sai_mac_t));
    m_fdb_info_set.erase(fi);
}

bool SwitchVpp::remote_fdb_forget(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    auto it = m_remote_fdb.find(serializedObjectId);

    if (it == m_remote_fdb.end())
    {
        return true;
    }

    sai_fdb_entry_t fdb_entry;

    try
    {
        sai_deserialize_fdb_entry(serializedObjectId, fdb_entry);
    }
    catch (const std::exception& e)
    {
        SWSS_LOG_ERROR("FDB: failed to deserialize remote FDB entry %s: %s",
                serializedObjectId.c_str(), e.what());
        return false;
    }

    auto mac = sai_serialize_mac(fdb_entry.mac_address);

    // VPP deletes it only while it is still on the tunnel, not after a move
    int ret = l2fib_add_del_by_index(it->second.sw_if_index, fdb_entry.mac_address, it->second.bd_id, false, false);

    if (ret != 0)
    {
        SWSS_LOG_ERROR("FDB: failed to delete remote MAC %s bd %u on tunnel sw_if_index %u: %d",
                mac.c_str(), it->second.bd_id, it->second.sw_if_index, ret);
        return false;
    }

    SWSS_LOG_NOTICE("FDB: deleted remote MAC %s bd %u on tunnel sw_if_index %u: %d",
            mac.c_str(), it->second.bd_id, it->second.sw_if_index, ret);

    m_remote_fdb.erase(it);
    return true;
}

void SwitchVpp::remote_fdb_resync(
        _In_ uint16_t vlan_id)
{
    SWSS_LOG_ENTER();

    std::vector<std::string> sids;

    /*
     * A cached MAC address is synced too: its tunnel may be gone, the cache
     * entry left by a delete that failed. VPP keeps that provisioned entry,
     * and the add on the new tunnel replaces it.
     */
    for (auto& kv: m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY))
    {
        sai_fdb_entry_t fdb_entry;
        sai_deserialize_fdb_entry(kv.first, fdb_entry);

        uint16_t entry_vlan_id;

        if (vlan_id_of_bv(fdb_entry.bv_id, entry_vlan_id) && entry_vlan_id == vlan_id)
        {
            sids.push_back(kv.first);
        }
    }

    for (auto& sid: sids)
    {
        remote_fdb_sync(sid);
    }
}

bool SwitchVpp::remote_fdb_drop_tunnel(
        _In_ uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    bool ok = true;

    for (auto it = m_remote_fdb.begin(); it != m_remote_fdb.end();)
    {
        auto next = std::next(it);

        if (it->second.sw_if_index == sw_if_index)
        {
            if (!remote_fdb_forget(it->first))
            {
                ok = false;
            }
        }

        it = next;
    }

    return ok;
}

bool SwitchVpp::resolve_bridge_port_vlan_hwif(
        _In_ sai_object_id_t br_port_id,
        _In_ sai_object_id_t bv_id,
        _Out_ uint16_t& vlan_id,
        _Out_ std::string& hwif_name)
{
    SWSS_LOG_ENTER();

    vlan_id = 0;
    hwif_name.clear();

    if (objectTypeQuery(br_port_id) != SAI_OBJECT_TYPE_BRIDGE_PORT ||
            is_tunnel_bridge_port(br_port_id))
    {
        return false;
    }

    sai_object_id_t port_id = SAI_NULL_OBJECT_ID;

    if (!bridge_port_to_port_id(br_port_id, port_id))
    {
        return false;
    }

    sai_object_type_t obj_type = objectTypeQuery(port_id);

    if (obj_type != SAI_OBJECT_TYPE_PORT && obj_type != SAI_OBJECT_TYPE_LAG)
    {
        return false;
    }

    std::string base_hwif = m_ifaceRegistry.resolveHwIfName(port_id, 0);

    if (base_hwif.empty())
    {
        return false;
    }

    if (!vlan_id_of_bv(bv_id, vlan_id))
    {
        if (objectTypeQuery(bv_id) != SAI_OBJECT_TYPE_BRIDGE)
        {
            return false;
        }

        sai_attr_id_t pvid_attr_id = (obj_type == SAI_OBJECT_TYPE_PORT)
            ? static_cast<sai_attr_id_t>(SAI_PORT_ATTR_PORT_VLAN_ID)
            : static_cast<sai_attr_id_t>(SAI_LAG_ATTR_PORT_VLAN_ID);
        auto pvid = stored_attr(obj_type, sai_serialize_object_id(port_id), pvid_attr_id);

        if (pvid == nullptr || pvid->value.u16 == 0)
        {
            return false;
        }

        vlan_id = pvid->value.u16;
        hwif_name = base_hwif;
        return true;
    }

    for (const auto& kv : m_objectHash.at(SAI_OBJECT_TYPE_VLAN_MEMBER))
    {
        auto mbr_bp = stored_attr(SAI_OBJECT_TYPE_VLAN_MEMBER, kv.first, SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID);
        auto mbr_vlan = stored_attr(SAI_OBJECT_TYPE_VLAN_MEMBER, kv.first, SAI_VLAN_MEMBER_ATTR_VLAN_ID);

        if (mbr_bp == nullptr || mbr_bp->value.oid != br_port_id ||
                mbr_vlan == nullptr || mbr_vlan->value.oid != bv_id)
        {
            continue;
        }

        auto tag_mode = stored_attr(SAI_OBJECT_TYPE_VLAN_MEMBER, kv.first, SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE);

        if (tag_mode == nullptr)
        {
            return false;
        }

        if (tag_mode->value.s32 == SAI_VLAN_TAGGING_MODE_TAGGED)
        {
            std::string sub_hwif = base_hwif + "." + std::to_string(vlan_id);

            if (!m_ifaceRegistry.findByHwif(sub_hwif))
            {
                return false;
            }

            hwif_name = sub_hwif;
            return true;
        }

        if (tag_mode->value.s32 == SAI_VLAN_TAGGING_MODE_UNTAGGED)
        {
            hwif_name = base_hwif;
            return true;
        }

        return false;
    }

    std::string sub_hwif = base_hwif + "." + std::to_string(vlan_id);
    auto sub_rec = m_ifaceRegistry.findByHwif(sub_hwif);

    if (sub_rec && sub_rec->hasBdId() && sub_rec->getBdId() == vlan_id)
    {
        hwif_name = sub_hwif;
        return true;
    }

    auto base_rec = m_ifaceRegistry.findByHwif(base_hwif);

    if (base_rec && base_rec->hasBdId() && base_rec->getBdId() == vlan_id)
    {
        hwif_name = base_hwif;
        return true;
    }

    sai_attr_id_t pvid_attr_id = (obj_type == SAI_OBJECT_TYPE_PORT)
        ? static_cast<sai_attr_id_t>(SAI_PORT_ATTR_PORT_VLAN_ID)
        : static_cast<sai_attr_id_t>(SAI_LAG_ATTR_PORT_VLAN_ID);
    auto pvid = stored_attr(obj_type, sai_serialize_object_id(port_id), pvid_attr_id);

    if (pvid != nullptr && pvid->value.u16 == vlan_id)
    {
        hwif_name = base_hwif;
        return true;
    }

    return false;
}

bool SwitchVpp::local_fdb_target(
        _In_ const std::string &serializedObjectId,
        _Out_ LocalFdbTarget& target,
        _Out_ bool *deferred)
{
    SWSS_LOG_ENTER();

    if (deferred)
    {
        *deferred = false;
    }

    auto bp = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID);

    if (bp == nullptr || objectTypeQuery(bp->value.oid) != SAI_OBJECT_TYPE_BRIDGE_PORT ||
            is_tunnel_bridge_port(bp->value.oid))
    {
        return false;
    }

    sai_fdb_entry_t fdb_entry;
    sai_deserialize_fdb_entry(serializedObjectId, fdb_entry);

    if (objectTypeQuery(fdb_entry.bv_id) == SAI_OBJECT_TYPE_VLAN &&
            is_vlan_router_mac(fdb_entry.bv_id, fdb_entry.mac_address))
    {
        SWSS_LOG_NOTICE("FDB entry %s: the MAC of the VLAN's router interface stays on its BVI, not programmed",
                serializedObjectId.c_str());
        return false;
    }

    uint16_t vlan_id = 0;
    std::string hwif_name;

    if (!resolve_bridge_port_vlan_hwif(bp->value.oid, fdb_entry.bv_id, vlan_id, hwif_name))
    {
        SWSS_LOG_NOTICE("FDB entry %s: bridge port %s has no VPP member in VLAN yet, programmed when it joins",
                serializedObjectId.c_str(), sai_serialize_object_id(bp->value.oid).c_str());
        if (deferred)
        {
            *deferred = true;
        }
        return false;
    }

    auto type = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_TYPE);
    auto allow_move = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_ALLOW_MAC_MOVE);

    target.hwif_name = hwif_name;
    target.bd_id = vlan_id;
    target.is_static = type && type->value.s32 == SAI_FDB_ENTRY_TYPE_STATIC &&
        !(allow_move && allow_move->value.booldata);

    return true;
}

void SwitchVpp::local_fdb_sync(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    LocalFdbTarget want;

    bool deferred = false;
    bool wanted = local_fdb_target(serializedObjectId, want, &deferred);

    auto it = m_local_fdb.find(serializedObjectId);

    if (!wanted)
    {
        local_fdb_forget(serializedObjectId);
        if (deferred)
        {
            m_pending_local_fdb.insert(serializedObjectId);
        }
        else
        {
            m_pending_local_fdb.erase(serializedObjectId);
        }
        return;
    }

    if (it != m_local_fdb.end() && it->second == want)
    {
        m_pending_local_fdb.erase(serializedObjectId);
        return;
    }

    sai_fdb_entry_t fdb_entry;
    sai_deserialize_fdb_entry(serializedObjectId, fdb_entry);

    auto mac = sai_serialize_mac(fdb_entry.mac_address);

    /*
     * orchagent writes back the bridge port of a MAC VPP learned or moved
     * (generateFdbLearnedOrMoveEvent()). VPP already has that MAC on that
     * port as a learned row it ages; adding it through the API would mark
     * it age-not and pin it.
     */
    if (it == m_local_fdb.end() && m_remote_fdb.count(serializedObjectId) == 0 &&
            m_pending_local_fdb.count(serializedObjectId) == 0)
    {
        auto type = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_TYPE);
        auto bp = stored_attr(SAI_OBJECT_TYPE_FDB_ENTRY, serializedObjectId, SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID);

        FdbInfo learned;
        learned.setVlanId(static_cast<sai_vlan_id_t>(want.bd_id));
        memcpy(learned.m_fdbEntry.mac_address, fdb_entry.mac_address, sizeof(sai_mac_t));
        auto fit = m_fdb_info_set.find(learned);

        if ((type == nullptr || type->value.s32 == SAI_FDB_ENTRY_TYPE_DYNAMIC) &&
                bp != nullptr && fit != m_fdb_info_set.end() &&
                fit->getBridgePortId() == bp->value.oid)
        {
            SWSS_LOG_INFO("FDB: MAC %s bd %u on %s is the one VPP learned there, left to age",
                    mac.c_str(), want.bd_id, want.hwif_name.c_str());
            return;
        }
    }

    int ret = l2fib_add_del(want.hwif_name.c_str(), fdb_entry.mac_address, want.bd_id, true, want.is_static);

    if (ret != 0)
    {
        SWSS_LOG_ERROR("FDB: failed to add local MAC %s bd %u on %s: %d",
                mac.c_str(), want.bd_id, want.hwif_name.c_str(), ret);
        return;
    }

    SWSS_LOG_NOTICE("FDB: local MAC %s bd %u on %s%s%s",
            mac.c_str(), want.bd_id, want.hwif_name.c_str(), want.is_static ? " (static)" : "",
            (it != m_local_fdb.end() || m_remote_fdb.count(serializedObjectId)) ? " (moved)" : "");

    // the add replaced the entry in its bridge domain; one in another goes
    if (it != m_local_fdb.end() && it->second.bd_id != want.bd_id)
    {
        ret = l2fib_add_del(it->second.hwif_name.c_str(), fdb_entry.mac_address, it->second.bd_id, false, false);

        if (ret != 0)
        {
            SWSS_LOG_ERROR("FDB: failed to delete local MAC %s from previous bd %u on %s: %d",
                    mac.c_str(), it->second.bd_id, it->second.hwif_name.c_str(), ret);
        }
    }

    m_local_fdb[serializedObjectId] = want;
    m_pending_local_fdb.erase(serializedObjectId);

    auto rit = m_remote_fdb.find(serializedObjectId);
    if (rit != m_remote_fdb.end())
    {
        if (rit->second.bd_id == want.bd_id)
        {
            m_remote_fdb.erase(rit);
        }
        else
        {
            remote_fdb_forget(serializedObjectId);
        }
    }

    VppFdbKey key;
    memcpy(key.mac, fdb_entry.mac_address, sizeof(key.mac));
    key.bd_id = want.bd_id;
    m_vpp_fdb_entries.erase(key);

    FdbInfo fi;
    fi.setVlanId(static_cast<sai_vlan_id_t>(want.bd_id));
    memcpy(fi.m_fdbEntry.mac_address, fdb_entry.mac_address, sizeof(sai_mac_t));
    m_fdb_info_set.erase(fi);
}

bool SwitchVpp::local_fdb_forget(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    auto it = m_local_fdb.find(serializedObjectId);

    if (it == m_local_fdb.end())
    {
        return true;
    }

    sai_fdb_entry_t fdb_entry;

    try
    {
        sai_deserialize_fdb_entry(serializedObjectId, fdb_entry);
    }
    catch (const std::exception& e)
    {
        SWSS_LOG_ERROR("FDB: failed to deserialize local FDB entry %s: %s",
                serializedObjectId.c_str(), e.what());
        return false;
    }

    auto mac = sai_serialize_mac(fdb_entry.mac_address);

    int ret = l2fib_add_del(it->second.hwif_name.c_str(), fdb_entry.mac_address, it->second.bd_id, false, false);

    if (ret != 0)
    {
        SWSS_LOG_ERROR("FDB: failed to delete local MAC %s bd %u on %s: %d",
                mac.c_str(), it->second.bd_id, it->second.hwif_name.c_str(), ret);
        return false;
    }

    SWSS_LOG_NOTICE("FDB: deleted local MAC %s bd %u on %s",
            mac.c_str(), it->second.bd_id, it->second.hwif_name.c_str());

    m_local_fdb.erase(it);
    return true;
}

void SwitchVpp::local_fdb_resync(
        _In_ uint16_t vlan_id)
{
    SWSS_LOG_ENTER();

    std::vector<std::string> sids;

    for (const auto& sid : m_pending_local_fdb)
    {
        sai_fdb_entry_t fdb_entry;
        sai_deserialize_fdb_entry(sid, fdb_entry);

        uint16_t entry_vlan_id = 0;

        if (vlan_id_of_bv(fdb_entry.bv_id, entry_vlan_id) && entry_vlan_id == vlan_id)
        {
            sids.push_back(sid);
        }
    }

    for (const auto& sid : sids)
    {
        local_fdb_sync(sid);
    }
}

void SwitchVpp::local_fdb_drop_hwif(
        _In_ const std::string &hwif_name,
        _In_ uint32_t bd_id)
{
    SWSS_LOG_ENTER();

    for (auto it = m_local_fdb.begin(); it != m_local_fdb.end();)
    {
        auto next = std::next(it);

        if (it->second.hwif_name == hwif_name && it->second.bd_id == bd_id)
        {
            auto sid = it->first;

            // programmed again if the member comes back
            if (local_fdb_forget(sid) &&
                    m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(sid) != 0)
            {
                m_pending_local_fdb.insert(sid);
            }
        }

        it = next;
    }
}
