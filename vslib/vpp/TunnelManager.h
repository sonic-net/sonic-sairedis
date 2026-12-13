#pragma once

#include <array>
#include <functional>
#include <vector>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include "SwitchVpp.h"
#include "vppxlate/SaiVppXlate.h"

namespace saivs
{
    class SwitchVpp;
    class VppTransaction;
    enum class Action {
        CREATE,
        UPDATE,
        DELETE
    };
    /**
     * @brief The TunnelVPPData class represents the VPP data associated with a tunnel.
     */
    class TunnelVPPData {
    public:
        TunnelVPPData() {
            SWSS_LOG_ENTER();
            memset(&src_ip, 0, sizeof(src_ip));
            memset(&dst_ip, 0, sizeof(dst_ip));
            memset(&bvi_addr, 0, sizeof(bvi_addr));
        }
        // Common fields
        u_int32_t sw_if_index = 0;
        std::shared_ptr<IpVrfInfo> ip_vrf;

        u_int32_t encap_vrf_id = 0;
        u_int32_t bd_id = 0;
        vpp_ip_addr_t bvi_addr;
        bool owns_local_receive = false;

        // Host tap of the linux-cp pair giving the decap BVI a path to the
        // kernel; empty when the BVI has none.
        std::string decap_host_if;

        // Local router MAC programmed on the VPP tunnel interface (inner source
        // MAC) and decap BVI; tracked so refresh_l3_vni_router_mac only calls
        // VPP when the resolved router MAC actually changes.
        bool has_encap_router_mac = false;
        std::array<uint8_t, 6> encap_router_mac = {};
        bool has_decap_router_mac = false;
        std::array<uint8_t, 6> decap_router_mac = {};

        // The VRF's other local router MAC addresses the decap BVI also
        // accepts, as secondary MAC addresses with a BVI L2FIB entry each, so
        // decap never depends on which of them the remote VTEP uses as the
        // inner destination.
        std::set<std::array<uint8_t, 6>> bvi_secondary_macs;

        // L2 VXLAN fields
        u_int32_t vni = 0;
        u_int16_t vlan_id = 0;
        sai_ip_address_t src_ip;
        sai_ip_address_t dst_ip;
        sai_object_id_t tunnel_term_oid = SAI_NULL_OBJECT_ID;
        sai_object_id_t tunnel_map_entry_oid = SAI_NULL_OBJECT_ID;
        uint32_t l2_output_drop_table_index = ~0u;
        uint8_t l2_shg = 0;   // split horizon group in the VLAN's bridge domain
        // UDP port the VPP tunnel of a decap term or an L2 tunnel has. VPP
        // keys tunnels on it, and SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT can
        // change it since.
        u_int16_t vxlan_port = 0;
    };

    /**
     * @brief VPP data associated with an IPIP tunnel.
     */
    class IpIpTunnelVPPData {
    public:
        enum tunnel_mode : u_int8_t {
            /** point-to-point */
            TUNNEL_API_MODE_P2P = 0,
            /** multi-point */
            TUNNEL_API_MODE_MP,
            /** multi-point to point (decap-only) */
            TUNNEL_API_MODE_MP2P,
        };

        IpIpTunnelVPPData() {
            SWSS_LOG_ENTER();
            memset(&src_ip, 0, sizeof(src_ip));
            memset(&dst_ip, 0, sizeof(dst_ip));
            memset(&subnet_dst, 0, sizeof(subnet_dst));
            memset(&subnet_src, 0, sizeof(subnet_src));
        }

        u_int32_t sw_if_index = 0;
        sai_ip_address_t src_ip;                            // outer src (local endpoint)
        sai_ip_address_t dst_ip;                            // outer dst (remote endpoint; 0.0.0.0 for P2MP)
        tunnel_mode mode = TUNNEL_API_MODE_MP2P;            // IPIP tunnel mode
        u_int8_t flags = 0;                                 // tunnel_encap_decap_flags
        sai_object_id_t tunnel_oid = SAI_NULL_OBJECT_ID;    // referenced SAI tunnel object
        uint32_t vrf_id = 0;                                // vrf
        // MP2MP term: a sonic_ext subnet decap entry, on the shared decap tunnel
        bool is_subnet_decap = false;
        vpp_ip_addr_t subnet_dst;                           // outer dst prefix
        uint8_t subnet_dst_len = 0;
        vpp_ip_addr_t subnet_src;                           // outer src prefix
        uint8_t subnet_src_len = 0;
    };

    class TunnelManager {
    public:
        TunnelManager(SwitchVpp* switch_db);

        // sai_status_t create_tunnel_map_entry(
        //                 _In_ const std::string &serializedObjectId,
        //                 _In_ sai_object_id_t switch_id,
        //                 _In_ uint32_t attr_count,
        //                 _In_ const sai_attribute_t *attr_list);

        /**
         * @brief Create a tunnel encap nexthop entry.
         *
         * This function creates a tunnel encap nexthop entry with the specified attributes.
         *
         * @param serializedObjectId The serialized object ID of the tunnel encap nexthop entry.
         * @param switch_id The switch ID.
         * @param attr_count The number of attributes in the attribute list.
         * @param attr_list The attribute list.
         * @return The status of the operation.
         */
        sai_status_t create_tunnel_encap_nexthop(
                _In_ const std::string& serializedObjectId,
                _In_ sai_object_id_t switch_id,
                _In_ uint32_t attr_count,
                _In_ const sai_attribute_t *attr_list);


        /**
         * @brief Remove a tunnel encap nexthop entry.
         *
         * This function removes the tunnel encap nexthop entry with the specified serialized object ID.
         *
         * @param serializedObjectId The serialized object ID of the tunnel encap nexthop entry to be removed.
         * @return The status of the operation.
         */
        sai_status_t remove_tunnel_encap_nexthop(
                _In_ const std::string& serializedObjectId);

        // whether a tunnel of the next hop decapsulates into a VRF for it
        bool nexthop_has_vxlan_decap(
                _In_ sai_object_id_t nexthop_oid) const;

        // Whether a VXLAN tunnel with a key a tunnel add failed on went since
        // the last call, and may_retry. If both, forgets the keys: what still
        // fails on one when tried again waits for it again. If only the
        // first, the retry stays due. Each call starts a new request or retry
        // pass for the keys tunnels take.
        bool take_vxlan_key_retry(
            _In_ bool may_retry = true);

        // Install the decap terms and the decapsulation of next hops whose
        // tunnel adds failed on a key, each decap mapper once. Each is
        // skipped where it is installed.
        void retry_vxlan_decaps();

        // Join the decap BVIs VPP may have left out of their bridge domain,
        // around a host tap pairing, to it again
        void retry_unbridged_bvis();

        /**
         * @brief Get the tunnel interface index based on the given nexthop OID.
         *
         * This method returns the tunnel interface associated with the given nexthop OID.
         * A VXLAN next hop without an explicit VNI uses the route VRF to select
         * the tunnel map entry. A missing profile is created from the current
         * mapper when allow_create is true.
         *
         * @param nexthop_oid The nexthop OID.
         * @param vrf_oid The route's virtual router OID.
         * @param sw_if_index The output parameter to store the tunnel interface index.
         * @param allow_create Allow a late VRF profile to be created on route addition.
         * @return The status of the operation.
         */
        sai_status_t get_tunnel_if(
            _In_  sai_object_id_t nexthop_oid,
            _In_  sai_object_id_t vrf_oid,
            _Out_ u_int32_t &sw_if_index,
            _In_  bool allow_create = false,
            _Inout_ sai_ip_address_t *nh_addr = nullptr);
        /**
         * @brief Set VxLAN router default MAC address.
         */
        void set_router_mac(const sai_attribute_t* attr);

        /**
         * @brief Get VxLAN router default MAC address.
         */
        const std::array<uint8_t, 6>& get_router_mac() const;

        /**
         * @brief Set VxLAN port.
         */
        void set_vxlan_port(const sai_attribute_t* attr);

        /**
         * @brief Create L2 VXLAN tunnel for EVPN.
         *
         * This function is called when a SAI P2P tunnel object is created,
         * typically triggered by EVPN discovering a remote VTEP via BGP IMET routes.
         *
         * @param tunnel_oid The SAI tunnel object ID.
         * @param sw_if_index Output parameter for the VPP interface index.
         * @return SAI_STATUS_SUCCESS on success or when creation is deferred to
         *         the tunnel termination entry, error status on failure.
         */
        sai_status_t create_l2_vxlan_tunnel(
            _In_ sai_object_id_t tunnel_oid,
            _Out_ uint32_t& sw_if_index);

        /**
         * @brief An L2 VXLAN tunnel: (local VTEP, remote VTEP, VNI), which is
         *        also how VPP tells VXLAN tunnels apart.
         */
        struct L2TunnelKey {
            std::string src;    // address family and address bytes
            std::string dst;
            uint32_t vni;

            bool operator<(const L2TunnelKey& other) const {
                return std::tie(vni, dst, src) < std::tie(other.vni, other.dst, other.src);
            }

            bool operator==(const L2TunnelKey& other) const {
                return vni == other.vni && dst == other.dst && src == other.src;
            }
        };

        /**
         * @brief Key of a shared VPP VXLAN encap tunnel: VPP identifies one by
         * its endpoints, VNI and UDP ports.
         */
        struct SharedEncapKey {
            L2TunnelKey endpoint;
            uint16_t src_port = 0;
            uint16_t dst_port = 0;

            bool operator<(const SharedEncapKey& other) const
            {
                return std::tie(endpoint, src_port, dst_port) <
                       std::tie(other.endpoint, other.src_port, other.dst_port);
            }

            bool operator==(const SharedEncapKey& other) const
            {
                return !(*this < other) && !(other < *this);
            }
        };

        /**
         * @brief Create L2 VXLAN decap from a SAI tunnel termination entry.
         *
         * Static L2 tunnels without SAI_TUNNEL_ATTR_ENCAP_DST_IP derive their
         * exact outer-source match from a P2P termination entry. Other term
         * shapes remain stored in SAI but are not programmed by this path.
         * Existing ENCAP_DST_IP/EVPN tunnels remain object-owned.
         * Reads the pending term from the request, before SAI publication.
         * The tunnels it creates are undone if the request fails.
         */
        sai_status_t create_l2_vxlan_tunnel_term(
            _In_ const std::string& serializedObjectId,
            _In_ uint32_t attr_count,
            _In_ const sai_attribute_t *attr_list);

        /**
         * @brief Remove L2 VXLAN decap objects owned by a termination entry.
         */
        sai_status_t remove_l2_vxlan_tunnel_term(
            _In_ const std::string& serializedObjectId);

        /**
         * @brief Install L3 (VNI_TO_VIRTUAL_ROUTER_ID) VTEP decap on
         *        tunnel create (late-tunnel hook).
         *
         * A TUNNEL_MAP_ENTRY of type VNI_TO_VIRTUAL_ROUTER_ID can be created
         * before the TUNNEL that references its mapper, in which case the
         * map-entry handler saw no tunnels and installed nothing. Called after
         * the tunnel is created to (re)scan the tunnel's L3 decap mappers and
         * install any still-missing decap terms. Idempotent.
         *
         * @param tunnel_oid The tunnel object ID just created.
         * @return SAI_STATUS_SUCCESS on success or if not applicable.
         */
        sai_status_t handle_l3_vxlan_tunnel_create(
            _In_ sai_object_id_t tunnel_oid);

        /**
         * @brief Symmetric teardown for L3 VXLAN VNET decap terms (defense in depth).
         *
         * Called before a TUNNEL is removed from the SAI DB. Normal VNET teardown
         * deletes the TUNNEL_MAP_ENTRYs first, and handle_l2_vxlan_tunnel_map_entry_removal
         * frees the decap terms then. If instead a TUNNEL is deleted while its
         * TUNNEL_MAP_ENTRYs are kept, nothing would sweep the terms this tunnel's
         * VTEP owns, leaking them. This hook runs before remove_internal, so the
         * tunnel and its DECAP_MAPPERS links are still resolvable. It is refcount
         * aware: a term is freed only once no surviving VXLAN tunnel still
         * references the same decap mapper with the same VTEP source IP.
         *
         * @param tunnel_oid The tunnel object ID about to be removed.
         * @return SAI_STATUS_SUCCESS on success or if not applicable.
         */
        sai_status_t handle_l3_vxlan_tunnel_removal(
            _In_ sai_object_id_t tunnel_oid);

        /**
         * @brief Remove the L2 VXLAN tunnels a SAI P2P tunnel created.
         *
         * Called before a TUNNEL is removed from the SAI DB. A VPP tunnel
         * that another SAI tunnel with the same source, destination and VNI
         * still uses is kept.
         *
         * @param tunnel_oid The tunnel object ID about to be removed.
         * @return SAI_STATUS_SUCCESS on success, error status on failure.
         */
        sai_status_t handle_l2_vxlan_tunnel_removal(
            _In_ sai_object_id_t tunnel_oid);

        /**
         * @brief Find the L2 VXLAN tunnel to a remote VTEP that carries a VLAN.
         *
         * @param src_ip Local VTEP IP.
         * @param dst_ip Remote VTEP IP.
         * @param vlan_id VLAN (bridge domain) the tunnel is a member of.
         * @param sw_if_index Output VPP interface index of the tunnel.
         * @return true if there is one.
         */
        bool find_l2_vxlan_tunnel(
            _In_ const sai_ip_address_t& src_ip,
            _In_ const sai_ip_address_t& dst_ip,
            _In_ uint16_t vlan_id,
            _Out_ uint32_t& sw_if_index) const;

        /**
         * @brief Handle late tunnel map entry for L2 VXLAN.
         *
         * Called when a VNI-to-VLAN mapper entry is created after a P2P tunnel
         * already exists. Creates the VPP tunnel for the new VNI on the spot,
         * eliminating the race between mapper entry creation and BGP IMET.
         *
         * @param serializedObjectId The serialized tunnel map entry object ID.
         * @param attr_count Number of attributes.
         * @param attr_list Attribute list.
         * @return SAI_STATUS_SUCCESS on success or if not applicable.
         */
        sai_status_t handle_l2_vxlan_tunnel_map_entry(
            _In_ const std::string& serializedObjectId,
            _In_ uint32_t attr_count,
            _In_ const sai_attribute_t *attr_list);

        /**
         * @brief Handle tunnel map entry removal for L2 VXLAN.
         *
         * Called before a VNI-to-VLAN mapper entry is removed from the SAI DB.
         * Removes the VPP tunnels of that VNI to every remote VTEP whose SAI
         * tunnel uses the mapper, allowing individual map entries to be
         * deleted without tearing down the SAI tunnels.
         *
         * @param serializedObjectId The serialized tunnel map entry object ID.
         * @return SAI_STATUS_SUCCESS on success or if not applicable.
         */
        sai_status_t handle_l2_vxlan_tunnel_map_entry_removal(
            _In_ const std::string& serializedObjectId);

        /**
         * @brief Install decap host paths for any decap BVIs in @p vr_oid that
         * were created before the virtual router had an enslaved kernel netdev.
         */
        void install_pending_decap_host_paths(
            _In_ sai_object_id_t vr_oid);

        /**
         * @brief Recompute and apply the local EVPN router MAC on existing L3
         * VXLAN tunnels and their decap BVIs for @p vr_oid (or all virtual
         * routers when @p vr_oid is SAI_NULL_OBJECT_ID).
         *
         * @return SAI_STATUS_SUCCESS if every affected tunnel and decap BVI
         * updated cleanly, or SAI_STATUS_FAILURE if any VPP MAC update failed.
         */
        sai_status_t refresh_l3_vni_router_mac(
            _In_ sai_object_id_t vr_oid);

        /**
         * @brief The VPP VXLAN tunnel a bridge-port protection member uses.
         */
        struct ProtectionTunnel {
            SharedEncapKey key;
            uint32_t sw_if_index = 0;
            // inner destination MAC: the peer's router MAC
            std::array<uint8_t, 6> dst_mac = {};
            // the VPP IP table of the VRF the tunnel carries
            uint32_t table_id = 0;
        };

        /**
         * @brief Take a reference on the L3 VXLAN tunnel of a bridge-port
         * protection next hop (TYPE BRIDGE_PORT, IP and TUNNEL_ID).
         *
         * The VNI is the L3VNI that the tunnel's VR->VNI encap map gives
         * @p vr_oid, a VRF of the protected bridge port, and the tunnel
         * decapsulates into that VRF. The tunnel is the one an EVPN route
         * next hop to the same peer and VNI uses, shared with it; protection
         * never changes the neighbor such a next hop set on it.
         *
         * @return SAI_STATUS_ITEM_NOT_FOUND when the tunnel's maps do not yet
         *         take the VRF to a VNI and that VNI back to the VRF, or the
         *         VRF has no VPP table yet; SAI_STATUS_ITEM_ALREADY_EXISTS
         *         when another VPP tunnel holds a key the tunnel needs, which
         *         is waited for; SAI_STATUS_OBJECT_IN_USE when the tunnel
         *         already decapsulates into another VRF, or an L2VNI holds
         *         it, which only a SAI change clears (@p out.key is then the
         *         tunnel's key), or when it has no decap and protection paths
         *         decapsulate the tunnel to that peer and VNI at another VXLAN
         *         port into another VRF, which waits for their syncs to
         *         release it (@p out.key is then that tunnel's key); another
         *         error status on failure.
         */
        sai_status_t acquire_protection_vxlan_tunnel(
            _In_ sai_object_id_t nexthop_oid,
            _In_ sai_object_id_t vr_oid,
            _Out_ ProtectionTunnel& out);

        /**
         * @brief Drop a reference acquire_protection_vxlan_tunnel took; the
         * VPP tunnel goes once nothing uses it. @p decap_freed is set when
         * the release took the tunnel's decapsulation into a VRF away, or
         * took the last protection path from a tunnel at a VXLAN port other
         * than the current one, which no longer holds paths off.
         */
        sai_status_t release_protection_vxlan_tunnel(
            _In_ sai_object_id_t nexthop_oid,
            _In_ const SharedEncapKey& key,
            _Out_ bool* decap_freed = nullptr);

        /**
         * @brief Whether acquire_protection_vxlan_tunnel refuses the tunnel
         * to the endpoint of @p key, at the current VXLAN port, in @p vr_oid
         * as SAI_STATUS_OBJECT_IN_USE: it decapsulates into another VRF, is
         * an L2VNI's, or waits for the protection paths that decapsulate it
         * into another VRF at another port.
         */
        bool protection_decap_refused(
            _In_ const SharedEncapKey& key,
            _In_ sai_object_id_t vr_oid) const;

        /**
         * @brief Whether a tunnel to the endpoint of @p key at another VXLAN
         * port decapsulates into a VRF other than @p vr_oid for protection
         * paths, whatever route next hops share it; @p other, if given, is
         * set to its key.
         */
        bool protection_decap_at_another_port(
            _In_ const SharedEncapKey& key,
            _In_ sai_object_id_t vr_oid,
            _Out_ SharedEncapKey* other) const;

        /**
         * @brief Inner source MAC of VXLAN traffic routed in @p vr_oid: the
         * VRF's router MAC, else the switch source MAC.
         */
        sai_status_t get_vxlan_inner_src_mac(
            _In_ sai_object_id_t vr_oid,
            _Out_ std::array<uint8_t, 6>& mac);

    private:
        SwitchVpp* m_switch_db;
        std::array<uint8_t, 6> m_router_mac;
        u_int16_t m_vxlan_port;

        bool get_vr_router_mac(
            _In_ sai_object_id_t vr_oid,
            _Out_ std::array<uint8_t, 6>& mac);

        // Every non-zero local router MAC of @p vr_oid except @p primary_mac:
        // its router interfaces' MAC addresses, its own, the switch's, and
        // the VXLAN default router MAC.
        void collect_vr_router_macs(
            _In_ sai_object_id_t vr_oid,
            _In_ const std::array<uint8_t, 6>& primary_mac,
            _Out_ std::set<std::array<uint8_t, 6>>& secondary_macs);

        // Bring a decap BVI's primary and secondary router MAC addresses in
        // line with @p primary_mac and @p secondary_macs. A MAC is tracked in
        // td.bvi_secondary_macs only while VPP holds both its secondary MAC
        // and its BVI L2FIB entry, so a failed step is retried by the next
        // call.
        sai_status_t sync_decap_bvi_macs(
            _Inout_ TunnelVPPData& td,
            _In_ const std::string& bvi_name,
            _In_ const std::array<uint8_t, 6>& primary_mac,
            _In_ const std::set<std::array<uint8_t, 6>>& secondary_macs);

        // Delete a decap BVI's secondary router MAC addresses before the BVI
        // goes: VPP removes only the primary MAC's L2FIB entry when a BVI
        // leaves its bridge domain.
        void remove_decap_bvi_secondary_macs(
            _Inout_ TunnelVPPData& td,
            _In_ const std::string& bvi_name);

        // Give a new decap BVI, already in its bridge domain, its VRF's
        // secondary router MAC addresses, recording their undo in @p txn.
        sai_status_t install_decap_bvi_secondary_macs(
            _In_ VppTransaction& txn,
            _Inout_ TunnelVPPData& td,
            _In_ const std::string& bvi_name,
            _In_ const std::array<uint8_t, 6>& primary_mac);

        /**
         * @brief Kernel-side hooks of the decap host path. The constructor
         * points them at the sysfs lookup, IPv6 sysctl, and tc redirect; unit
         * tests replace them.
         */
        std::function<std::string(const std::string&)> m_netdev_master;
        std::function<sai_status_t(const std::string&)> m_disable_ipv6;
        std::function<sai_status_t(const std::string&, const std::string&)> m_add_tc_redirect;
        std::function<void(const std::string&)> m_del_tc_redirect;

        static std::string read_netdev_master(
            _In_ const std::string& netdev);

        static sai_status_t disable_netdev_ipv6(
            _In_ const std::string& netdev);

        /**
         * @brief Kernel VRF device of a virtual router, found through the
         * kernel netdev of one of its VLAN, port, or sub-port router
         * interfaces; empty if none.
         */
        std::string get_kernel_vrf(
            _In_ sai_object_id_t vr_oid);

        sai_status_t create_decap_host_path(
            _Inout_ TunnelVPPData& tunnel_data,
            _In_ const char* hw_bvi_ifname);

        void remove_decap_host_path(
            _Inout_ TunnelVPPData& tunnel_data,
            _In_ const char* hw_bvi_ifname);
        struct VxlanEncapEntry {
            SharedEncapKey key;
            vpp_vxlan_tunnel_t req;
            TunnelVPPData tunnel_data;
            sai_ip_address_t nbr_ip{};
            std::array<uint8_t, 6> dst_mac;
            bool has_decap = false;
            // The next hop names its VNI, so a route in any VRF uses this
            // tunnel; tunnel_data.ip_vrf only says where its decap BVI routes.
            bool any_vrf = false;
        };
        sai_status_t recreate_vpp_vxlan_encap_with_decap_any(
            _Inout_ VxlanEncapEntry& entry,
            _In_ bool decap_any);
        // Moves every next hop entry on one VXLAN tunnel to another
        void repoint_vxlan_encap_entries(
            _In_ uint32_t from_sw_if_index,
            _In_ uint32_t to_sw_if_index,
            _In_ bool decap_any,
            _In_ bool has_encap_router_mac,
            _In_ const std::array<uint8_t, 6>& encap_router_mac);
        /*
         * Shared VPP VXLAN encap tunnels keyed by (local VTEP, remote VTEP,
         * src/dst UDP port, VNI). Multiple SAI TUNNEL_ENCAP nexthops (e.g.
         * make-before-break inner router MAC updates, peer ToR router MACs
         * behind an EVPN anycast VTEP, or a mapper-derived and explicit-VNI
         * next hop for the same VNI) can target the same outer VTEP, port,
         * and VNI; VPP identifies a VXLAN tunnel by that 5-tuple and rejects
         * duplicate creates with TUNNEL_EXIST. Each owning SAI next hop gets
         * its own no-fib-entry neighbor IP on the shared tunnel so distinct
         * MAC rewrites never collide and ECMP members keep distinct VPP path
         * identities.
         */
        struct SharedEncapOwner {
            sai_ip_address_t nbr_ip{};
            std::array<uint8_t, 6> dst_mac{};
        };
        struct SharedVxlanEncapTunnel {
            vpp_vxlan_tunnel_t req{};
            TunnelVPPData tunnel_data;
            std::map<sai_object_id_t, SharedEncapOwner> owner_neighbors;
            std::set<sai_object_id_t> decap_owners;
            // Bridge-port protection next hops using the tunnel, each with
            // the number of references taken on it. They keep the tunnel
            // and own its decap, but never set its neighbor: the protection
            // node writes its own inner Ethernet header.
            std::map<sai_object_id_t, uint32_t> protection_owners;
        };
        std::map<SharedEncapKey, SharedVxlanEncapTunnel> m_shared_encap_tunnels;
        // One next hop can select a different mapped VNI for each route VRF.
        std::unordered_map<sai_object_id_t, std::vector<VxlanEncapEntry>> m_tunnel_encap_nexthop_map;
        /*
         * L2 VXLAN tunnels, one per (local VTEP, remote VTEP, VNI). An EVPN
         * one is a member of the VNI's VLAN bridge domain in split horizon
         * group L2_TUNNEL_SHG, so BUM traffic from one remote VTEP is not
         * flooded back out to the others: every VTEP replicates to all of its
         * peers itself (head-end replication). A term-owned (static) one is
         * decap-only and stays in group 0.
         */
        struct L2Tunnel {
            TunnelVPPData data;
            // SAI P2P tunnels that use this VPP tunnel (EVPN only; a
            // term-owned tunnel is owned by data.tunnel_term_oid)
            std::set<sai_object_id_t> owners;
        };

        static const uint8_t L2_TUNNEL_SHG = 1;

        static L2TunnelKey l2_tunnel_key(
            _In_ const sai_ip_address_t& src_ip,
            _In_ const sai_ip_address_t& dst_ip,
            _In_ uint32_t vni);

        std::map<L2TunnelKey, L2Tunnel> m_l2_tunnel_map;

        // The L2 tunnel that is the VPP tunnel of a shared encap key: VPP
        // keys a tunnel by its endpoints, VNI and destination port
        L2Tunnel* l2_tunnel_of(
            _In_ const SharedEncapKey& key);

        // Whether a VXLAN tunnel of an L3 next hop, an L2VNI or a decap term
        // has the key VPP gives a tunnel from src_ip to dst_ip with vni on
        // the UDP port: VPP's IPv4 key has the local address, its IPv6 key
        // does not. An IPv6 decap_any tunnel also has the key of a tunnel to
        // its local address, that of its source-independent decap entry,
        // unless exact_only.
        bool vxlan_tunnel_key_held(
            _In_ const sai_ip_address_t& src_ip,
            _In_ const sai_ip_address_t& dst_ip,
            _In_ uint32_t vni,
            _In_ uint16_t port,
            _In_ bool exact_only = false) const;

        // Whether the source-independent decap entry of an IPv6 decap_any
        // tunnel from local would take the key of a tunnel held here to
        // local: VPP adds that entry over the tunnel's, and deleting either
        // tunnel would then delete the other's. Logs and waits for that key.
        bool decap_any_would_replace_held_key(
            _In_ const vpp_ip_addr_t& local,
            _In_ uint32_t vni,
            _In_ uint16_t port);

        // VPP's key of a VXLAN tunnel: the local address (IPv4 only), the
        // remote, the VNI and the UDP port. The source-independent decap
        // entry of a decap_any tunnel has the key of a tunnel to its local
        // address (IPv6) or from it to 0.0.0.0 (IPv4).
        using VxlanVppKey = std::tuple<std::string, std::string, uint32_t, uint16_t>;

        static VxlanVppKey vxlan_vpp_key(
            _In_ const vpp_ip_addr_t& local,
            _In_ const vpp_ip_addr_t& remote,
            _In_ uint32_t vni,
            _In_ uint16_t port);

        // The key of the source-independent decap entry of a decap_any tunnel
        // from local with vni on the UDP port
        static VxlanVppKey vxlan_decap_any_key(
            _In_ const vpp_ip_addr_t& local,
            _In_ uint32_t vni,
            _In_ uint16_t port);

        // Whether a decap_any tunnel VPP has for a next hop or a decap term,
        // other than the one with sw_if_index, has the key of the
        // source-independent decap entry of req's: VPP hands the entry from
        // one to the other when either comes or goes.
        bool decap_any_entry_shared(
            _In_ const vpp_vxlan_tunnel_t& req,
            _In_ uint32_t sw_if_index) const;

        // A tunnel add that failed on the key a tunnel of req has waits for it
        void want_vxlan_key(
            _In_ const vpp_vxlan_tunnel_t& req);

        // A tunnel took or gave up key. Only a key that a tunnel had before
        // the request, or the retry pass, makes a retry due when it goes: a
        // key a failed request or pass takes and gives back frees nothing.
        void note_vxlan_key_added(
            _In_ const VxlanVppKey& key);
        void note_vxlan_key_freed(
            _In_ const VxlanVppKey& key);

        // The tunnel of req with sw_if_index came or went: its key, and that
        // of its source-independent decap entry unless another tunnel has it
        void note_vxlan_keys_added(
            _In_ const vpp_vxlan_tunnel_t& req,
            _In_ uint32_t sw_if_index);
        void note_vxlan_keys_freed(
            _In_ const vpp_vxlan_tunnel_t& req,
            _In_ uint32_t sw_if_index);

        // The keys tunnel adds failed on, whether a tunnel with one went, and
        // the keys tunnels took in this request or retry pass. A recreate
        // keeps its tunnel's key, so its delete and add are not noted.
        std::set<VxlanVppKey> m_vxlan_keys_wanted;
        bool m_vxlan_key_retry_due = false;

        // The bridge domain IDs of decap BVIs VPP may have left out of their
        // bridge domain, which then decapsulates nothing into the VRF
        std::set<uint32_t> m_unbridged_bvis;
        std::set<VxlanVppKey> m_vxlan_keys_added;
        bool m_vxlan_key_notes_paused = false;

        // Pauses the key notes while it lives, as for a recreate that keeps
        // its tunnel's key
        class VxlanKeyNotesPause {
        public:
            explicit VxlanKeyNotesPause(TunnelManager& tm):
                m_tm(tm), m_was_paused(tm.m_vxlan_key_notes_paused)
            {
                SWSS_LOG_ENTER();
                m_tm.m_vxlan_key_notes_paused = true;
            }
            ~VxlanKeyNotesPause()
            {
                SWSS_LOG_ENTER();
                resume();
            }
            void resume()
            {
                SWSS_LOG_ENTER();
                m_tm.m_vxlan_key_notes_paused = m_was_paused;
            }
            VxlanKeyNotesPause(const VxlanKeyNotesPause&) = delete;
            VxlanKeyNotesPause& operator=(const VxlanKeyNotesPause&) = delete;
        private:
            TunnelManager& m_tm;
            bool m_was_paused;
        };

        // After a failed add of a tunnel no next hop, L2VNI or term holds,
        // delete the tunnel by its key: VPP may have created it if only the
        // reply was lost.
        void remove_vxlan_tunnel_after_failed_add(
            _In_ const sai_ip_address_t& src_ip,
            _In_ const sai_ip_address_t& dst_ip,
            _In_ vpp_vxlan_tunnel_t& req);

        // Drop one SAI tunnel's use of an L2 tunnel, and remove the VPP
        // tunnel once no SAI tunnel uses it.
        sai_status_t release_l2_vxlan_tunnel(
            _In_ std::map<L2TunnelKey, L2Tunnel>::iterator it,
            _In_ sai_object_id_t tunnel_oid);

        // Remove the VPP tunnel. On failure the tunnel is left in place.
        sai_status_t remove_l2_vxlan_tunnel(
            _In_ std::map<L2TunnelKey, L2Tunnel>::iterator it);

        // Map from an L3 VNET decap map-entry (VNI -> Virtual Router) OID to the
        // VPP decap objects installed for each VXLAN VTEP.
        std::unordered_map<sai_object_id_t, std::vector<TunnelVPPData>> m_vxlan_decap_term_map;

        // Refcount for the VRF0 local-receive route of a secondary VTEP IP,
        // keyed by the VTEP address. Multiple decap terms (different VNIs) can
        // share one secondary VTEP IP; the underlay local-receive must be added
        // on the first term and removed only on the last (see H1 review fix).
        std::map<std::string, uint32_t> m_vtep_local_receive_refcount;

        // Install decap for one VTEP/VNI: a BD/BVI bound to the mapper VRF
        // and a source-independent VXLAN tunnel. Non-local VTEPs also need a
        // VRF0 local-receive route; local interface addresses already have one.
        // SAI_STATUS_ITEM_ALREADY_EXISTS when a next hop or an L2VNI has a
        // tunnel to the term's placeholder, or VPP has another tunnel with
        // its key: the placeholder's ID then stays out of use.
        sai_status_t create_vxlan_decap_term(
                        _In_  const sai_ip_address_t& vtep_ip,
                        _In_  uint32_t vni,
                        _In_  std::shared_ptr<IpVrfInfo> ip_vrf,
                        _Out_ TunnelVPPData& tunnel_data);

        // Install L3 (VNI_TO_VIRTUAL_ROUTER_ID) decap terms for a
        // single TUNNEL_MAP_ENTRY. Shared by the map-entry create handler and the
        // tunnel-create late hook so a TUNNEL created after its MAP_ENTRY still
        // gets its decap term programmed. Idempotent via m_vxlan_decap_term_map.
        sai_status_t install_l3_vxlan_decap_terms(
                        _In_ const std::string& map_entry_serialized_oid,
                        _In_ uint32_t vni,
                        _In_ sai_object_id_t tunnel_map_oid,
                        _In_ const SaiObject* map_entry_obj);

        // install_l3_vxlan_decap_terms for each entry of a decap mapper
        void install_l3_vxlan_decap_terms_of_mapper(
                        _In_ const SaiDBObject* mapper);

        // Tear down one VTEP decap installed by create_vxlan_decap_term.
        sai_status_t remove_vxlan_decap_term(_In_ TunnelVPPData& tunnel_data);

        // Unbind and delete a decap term's output guard, then delete its
        // tunnel. tunnel_kept is set when VPP may still have the tunnel.
        void remove_output_guard_and_tunnel(
                        _In_ vpp_vxlan_tunnel_t& req,
                        _Inout_ TunnelVPPData& tunnel_data,
                        _Out_ bool& tunnel_kept);

        // Add/remove a VRF0 (underlay) local-receive route for a secondary VTEP
        // IP so outer VXLAN packets to it are punted to vxlan-input.
        sai_status_t vxlan_secondary_vtep_local_receive(
                        _In_ const sai_ip_address_t& vtep_ip, _In_ bool is_add);

        sai_status_t tunnel_encap_nexthop_action(
                        _In_ const SaiObject* tunnel_nh_obj,
                        _In_ Action action,
                        _In_ sai_object_id_t vrf_oid = SAI_NULL_OBJECT_ID);

        std::shared_ptr<IpVrfInfo> find_l3_vxlan_vrf_for_vni(
                        _In_ const SaiObject* tunnel_obj,
                        _In_ uint32_t vni,
                        _In_ sai_object_id_t exclude_entry_oid = SAI_NULL_OBJECT_ID);

        sai_status_t install_nexthop_vxlan_decap_for_vni(
                        _In_ sai_object_id_t tunnel_map_oid,
                        _In_ uint32_t vni,
                        _In_ sai_object_id_t vr_oid);

        /*
         * Decapsulate into ip_vrf from the tunnel of one next hop's entry
         * that names its VNI, enabling decap_any first on a P2MP one. A
         * failure leaves the entry and its tunnel as they were.
         */
        sai_status_t attach_nexthop_vxlan_decap(
                        _In_ sai_object_id_t nexthop_oid,
                        _Inout_ VxlanEncapEntry& entry,
                        _In_ const std::shared_ptr<IpVrfInfo>& ip_vrf,
                        _In_ bool tunnel_is_p2mp);

        /*
         * Give the next hops that name the VNI of the tunnel at key the decap
         * their VRF map asks for, held back while an L2 tunnel had the
         * tunnel in a VLAN's bridge domain, or while the tunnel decapsulated
         * into another VRF. exclude_entry_oid is a map entry being removed.
         */
        void install_nexthop_vxlan_decap_for_key(
                        _In_ const SharedEncapKey& key,
                        _In_ sai_object_id_t exclude_entry_oid = SAI_NULL_OBJECT_ID);

        /*
         * Once nothing decapsulates from the shared tunnel at key, recreate
         * it without decap_any: VPP reads decap_any only when it creates a
         * tunnel, and an L2VNI can share one only without it.
         */
        void clear_shared_vxlan_decap_any(
                        _In_ const SharedEncapKey& key);

        void remove_nexthop_vxlan_decap_for_map_entry(
                        _In_ const std::string& serializedObjectId);

        sai_status_t acquire_shared_vxlan_encap(
                        _In_ sai_object_id_t nexthop_oid,
                        _In_ const sai_ip_address_t& src_ip,
                        _In_ const sai_ip_address_t& dst_ip,
                        _In_ vpp_vxlan_tunnel_t& req,
                        _In_ const std::shared_ptr<IpVrfInfo>& vrf,
                        _In_ const std::array<uint8_t, 6>& dst_mac,
                        _Out_ VxlanEncapEntry& out_entry);

        sai_status_t release_shared_vxlan_encap(
                        _In_ sai_object_id_t nexthop_oid,
                        _In_ VxlanEncapEntry& entry);

        static bool allocate_shared_encap_nbr_ip(
                        _In_ const SharedVxlanEncapTunnel& shared,
                        _In_ const sai_ip_address_t& default_dst_ip,
                        _Out_ sai_ip_address_t& out_ip);

        sai_status_t set_vpp_vxlan_encap_neighbor(
                        _In_ const vpp_ip_addr_t& nbr_addr,
                        _In_ uint32_t sw_if_index,
                        _In_ const std::array<uint8_t, 6>& dst_mac,
                        _In_ bool is_add);

        sai_status_t remove_vxlan_encap_entries(
                        _In_ sai_object_id_t nexthop_oid,
                        _Inout_ std::vector<VxlanEncapEntry>& entries);

        /**
         * @brief Create VPP VXLAN tunnel encapsulation.
         *
         * @param req VPP VXLAN tunnel request parameters.
         * @param tunnel_data Output tunnel data with sw_if_index set on success.
         * @param skip_neighbor When true, skip adding IP neighbor entries.
         *        Set to true for L2 VXLAN tunnels that don't need L3 neighbor
         *        entries for inner-ether forwarding.
         * @return SAI_STATUS_SUCCESS on success; SAI_STATUS_ITEM_ALREADY_EXISTS
         *         when VPP already has a tunnel with the key of req, and
         *         created nothing; another error status on other failures.
         */
        // On failure, *vpp_may_hold says whether VPP may have the tunnel: its
        // add reply was lost, or the delete after a later step failed.
        // undo_guard, when given, lets a caller keep the tunnel through a
        // rollback and learn whether the rollback's delete failed.
        struct EncapUndoGuard {
            bool keep = false;
            bool delete_failed = false;
        };
        sai_status_t create_vpp_vxlan_encap(
                        _In_  vpp_vxlan_tunnel_t& req,
                        _Out_ TunnelVPPData& tunnel_data,
                        _In_  bool skip_neighbor = false,
                        _In_  const uint8_t* inner_dst_mac = nullptr,
                        _In_  const vpp_ip_addr_t* neighbor_addr = nullptr,
                        _Out_ bool* vpp_may_hold = nullptr,
                        _In_  std::shared_ptr<EncapUndoGuard> undo_guard = nullptr);

        /**
         * @brief Remove VPP VXLAN tunnel encapsulation.
         *
         * @param req VPP VXLAN tunnel request parameters.
         * @param tunnel_data Tunnel data with sw_if_index of tunnel to remove.
         * @param skip_neighbor When true, skip removing IP neighbor entries.
         *        Must match the value used during creation.
         * @return SAI_STATUS_SUCCESS on success, error status on failure.
         */
        sai_status_t remove_vpp_vxlan_encap(
                        _In_  vpp_vxlan_tunnel_t& req,
                        _In_ TunnelVPPData& tunnel_data,
                        _In_  bool skip_neighbor = false,
                        _In_  const uint8_t* inner_dst_mac = nullptr,
                        _In_  const vpp_ip_addr_t* neighbor_addr = nullptr);

        sai_status_t create_vpp_vxlan_decap(
                        _Out_ TunnelVPPData& tunnel_data);

        sai_status_t remove_vpp_vxlan_decap(
                        _In_ TunnelVPPData& tunnel_data);

        /**
         * @brief Record that a decap create failed: VPP has no decap, and
         * the bridge domain ID went back to the pool.
         */
        void clear_failed_decap(
                        _Inout_ TunnelVPPData& tunnel_data);

        /**
         * @brief Create all VNI-to-VLAN tunnels attached to one SAI tunnel.
         */
        sai_status_t create_l2_vxlan_tunnels_for_object(
            _In_ const SaiObject* tunnel_obj,
            _In_ sai_ip_address_t local_ip,
            _In_ sai_ip_address_t remote_ip,
            _In_ sai_object_id_t tunnel_term_oid,
            _Out_ uint32_t& sw_if_index);

         /**
         * @brief Create a single VPP VXLAN tunnel for one VNI.
         *
         * Shared helper used by both create_l2_vxlan_tunnel (BGP IMET trigger)
         * and handle_l2_vxlan_tunnel_map_entry (late mapper trigger). If the
         * (source, destination, VNI) tunnel exists already, it reuses it: an
         * EVPN tunnel records tunnel_oid as one more user of it, and a
         * term-owned one only when term and map entry are the same. Once an
         * EVPN tunnel is created, the FDB entries already waiting for it are
         * programmed on it.
         *
         * Records its undo in the current transaction and leaves a failed
         * attempt to it, so every caller must fail its request on failure.
         *
         * @param tunnel_oid The SAI P2P tunnel the VPP tunnel is created for.
         * @param src_ip Source VTEP IP.
         * @param dst_ip Destination VTEP IP.
         * @param vni VXLAN Network Identifier.
         * @param vlan_id VLAN ID for bridge domain binding.
         * @param sw_if_index Output VPP interface index.
         * @param tunnel_term_oid Owning SAI termination entry, or NULL for an
         *        object-owned EVPN tunnel.
         * @param tunnel_map_entry_oid Owning SAI decap map entry.
         * @return SAI_STATUS_SUCCESS on success or for a compatible existing tunnel.
         */
        sai_status_t create_l2_vxlan_tunnel_for_vni(
            _In_ sai_object_id_t tunnel_oid,
            _In_ sai_ip_address_t src_ip,
            _In_ sai_ip_address_t dst_ip,
            _In_ uint32_t vni,
            _In_ uint16_t vlan_id,
            _Out_ uint32_t& sw_if_index,
            _In_ sai_object_id_t tunnel_term_oid,
            _In_ sai_object_id_t tunnel_map_entry_oid);
    };

    class TunnelManagerSRv6 {
    public:
        TunnelManagerSRv6(SwitchVpp* switch_db);
        /**
         * @brief Creates a new MySID (Segment Identifier) entry.
         *
         * @param[in] serializedObjectId The serialized object ID.
         * @param[in] switch_id The switch object ID.
         * @param[in] attr_count The number of attributes in the attribute list.
         * @param[in] attr_list The list of attributes for the SID entry.
         * @return SAI_STATUS_SUCCESS on success, or an appropriate error code on failure.
         */
        sai_status_t create_my_sid_entry(
            _In_ const std::string &serializedObjectId,
            _In_ sai_object_id_t switch_id,
            _In_ uint32_t attr_count,
            _In_ const sai_attribute_t *attr_list);

        /**
         * @brief Removes a MySID (Segment Identifier) entry.
         *
         * @param[in] serializedObjectId The serialized object ID of the SID entry to be removed.
         * @return SAI_STATUS_SUCCESS on success, or an appropriate error code on failure.
         */
        sai_status_t remove_my_sid_entry(
            _In_ const std::string &serializedObjectId);

        /**
         * @brief Creates a SID list.
         *
         * @param[in] serializedObjectId The serialized object ID.
         * @param[in] switch_id The switch object ID.
         * @param[in] attr_count The number of attributes in the attribute list.
         * @param[in] attr_list The list of attributes.
         * @return SAI_STATUS_SUCCESS on success, or an appropriate error code on failure.
         */
        sai_status_t create_sidlist(
            _In_ const std::string &serializedObjectId,
            _In_ sai_object_id_t switch_id,
            _In_ uint32_t attr_count,
            _In_ const sai_attribute_t *attr_list);

        /**
         * @brief Removes a SID list based on the serialized object ID.
         *
         * @param[in] serializedObjectId The serialized object ID of the SID list to be removed.
         * @return SAI_STATUS_SUCCESS on success, or an appropriate error code on failure.
         */
        sai_status_t remove_sidlist(
            _In_ const std::string &serializedObjectId);

        /**
         * @brief Creates a SID list route entry.
         *
         * @param[in] serializedObjectId The serialized object ID.
         * @param[in] switch_id The SAI object ID of the switch.
         * @param[in] attr_count The number of attributes in the attribute list.
         * @param[in] attr_list The list of attributes.
         * @return SAI_STATUS_SUCCESS on success, or an appropriate error code on failure.
         */
        sai_status_t create_sidlist_route_entry(
            _In_ const std::string &serializedObjectId,
            _In_ sai_object_id_t switch_id,
            _In_ uint32_t attr_count,
            _In_ const sai_attribute_t *attr_list);

        /**
         * @brief Removes a SID list route entry.
         *
         * @param[in] serializedObjectId The serialized object ID of the SID list route entry to be removed.
         * @param[in] next_hop_oid The object ID of the next hop associated with the SID list route entry.
         * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
         */
        sai_status_t remove_sidlist_route_entry(
            _In_ const std::string &serializedObjectId,
            _In_ sai_object_id_t next_hop_oid);

    private:
        SwitchVpp* m_switch_db;

        sai_status_t add_remove_my_sid_entry(
                        _In_ const SaiObject* my_sid_obj,
                        _In_ bool is_del);

        sai_status_t fill_my_sid_entry(
                        _In_ const SaiObject* my_sid_obj,
                        _Out_ vpp_my_sid_entry_t &my_sid);

        sai_status_t fill_next_hop(
                        _In_ sai_object_id_t next_hop_oid,
                        _Out_ vpp_ip_addr_t &nh_ip,
                        _Out_ uint32_t &vlan_idx,
                        _Out_ char (&if_name)[64]);

        sai_status_t create_sidlist_internal(
                        _In_ const std::string &serializedObjectId,
                        _In_ uint32_t attr_count,
                        _In_ const sai_attribute_t *attr_list);

        sai_status_t fill_sidlist(
                        _In_ const std::string &sidlist_id,
                        _In_ uint32_t attr_count,
                        _In_ const sai_attribute_t *attr_list,
                        _Out_ vpp_sidlist_t &sidlist);

        vpp_ip_addr_t generate_bsid(
                        _In_ sai_object_id_t sid_list_oid);

        sai_status_t remove_sidlist_internal(
                        _In_ const std::string &serializedObjectId);

        sai_status_t sr_steer_add_remove(
                        _In_ const std::string &serializedObjectId,
                        _In_ sai_object_id_t next_hop_oid,
                        _In_ bool is_del);

        sai_status_t fill_sr_steer(
                        _In_ const std::string &serializedObjectId,
                        _In_ sai_object_id_t next_hop_oid,
                        _Out_ vpp_sr_steer_t  &sr_steer);

        sai_status_t fill_bsid_set_src_addr(
                        _In_ sai_object_id_t nexthop_oid,
                        _Out_ vpp_ip_addr_t &bsid);
    };

    class TunnelManagerIpIp {
    public:
        TunnelManagerIpIp(SwitchVpp *switch_db);
        ~TunnelManagerIpIp() = default;

        /**
         * @brief Create an IPIP encap tunnel triggered by a TUNNEL_ENCAP nexthop.
         *
         * Called from TunnelManager::tunnel_encap_nexthop_action() when the tunnel type is IPINIP.
         *
         * @param tunnel_nh_obj The nexthop SAI object.
         * @param tunnel_obj The referenced SAI tunnel object.
         * @param action CREATE or DELETE.
         * @return SAI_STATUS_SUCCESS on success, error status on failure.
         */
        sai_status_t ipip_encap_nexthop_action(
            _In_ const SaiObject *tunnel_nh_obj,
            _In_ const SaiObject *tunnel_obj,
            _In_ Action action);

        /**
         * @brief Get the IPIP tunnel interface index for a given nexthop OID.
         */
        sai_status_t get_tunnel_if(
            _In_ sai_object_id_t nexthop_oid,
            _Out_ u_int32_t &sw_if_index) {
            SWSS_LOG_ENTER();

            auto it = m_ipip_encap_nh_map.find(nexthop_oid);
            if (it != m_ipip_encap_nh_map.end()) {
                sw_if_index = it->second.sw_if_index;
                return SAI_STATUS_SUCCESS;
            }
            return SAI_STATUS_ITEM_NOT_FOUND;
        }

        /**
         * @brief Create an IPIP decap tunnel triggered by a tunnel decap term entry.
         *
         * Reads DST_IP, SRC_IP, TYPE from the term entry and TTL/DSCP/ECN modes
         * from the referenced tunnel object. An MP2MP term, which also has
         * DST_IP_MASK and SRC_IP_MASK, is a sonic_ext subnet decap entry (see
         * create_ipip_subnet_decap_term()).
         *
         * @param serializedObjectId The serialized tunnel decap term entry ID.
         * @param switch_id The switch ID.
         * @param attr_count Number of attributes.
         * @param attr_list Attribute list.
         * @return SAI_STATUS_SUCCESS on success, error status on failure.
         */
        sai_status_t create_ipip_tunnel_term(
            _In_ const std::string &serializedObjectId,
            _In_ sai_object_id_t switch_id,
            _In_ uint32_t attr_count,
            _In_ const sai_attribute_t *attr_list);

        /**
         * @brief Remove an IPIP decap tunnel.
         *
         * @param serializedObjectId The serialized tunnel decap term entry ID.
         * @return SAI_STATUS_SUCCESS on success, error status on failure.
         */
        sai_status_t remove_ipip_tunnel_term(
            _In_ const std::string &serializedObjectId);

        /**
         * @brief Retry pending unnumbered operations matching the given RIF IP.
         *
         * Called after a rif address is successfully programmed.
         * Only processes ipip tunnels whose source IP matches the rif ip.
         *
         * @param rif_ip The IP address just programmed on a RIF.
         */
        void retry_pending_unnumbered(_In_ const vpp_ip_addr_t &rif_ip);

        /**
         * @brief Apply SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION, just set on a tunnel,
         * to the VPP IPIP tunnels its encap nexthops use.
         *
         * @param tunnel_oid The SAI tunnel object ID.
         * @return SAI_STATUS_SUCCESS, or the status of the first VPP tunnel the
         *         action could not be applied to.
         */
        sai_status_t update_tunnel_loopback_action(_In_ sai_object_id_t tunnel_oid);

        /**
         * @brief Apply the encap TTL of a tunnel, just set, to the VPP IPIP
         * tunnels its encap nexthops use.
         *
         * @param tunnel_oid The SAI tunnel object ID.
         * @return SAI_STATUS_SUCCESS, or the status of the first VPP tunnel the
         *         TTL could not be applied to.
         */
        sai_status_t update_tunnel_encap_ttl(_In_ sai_object_id_t tunnel_oid);

        /**
         * @brief Check that the encap nexthops of a tunnel can take a new
         * SAI_TUNNEL_ATTR_ENCAP_TTL_VAL: not if a VPP IPIP tunnel they use
         * carries an encap nexthop of another tunnel, with another encap TTL
         * (see has_other_encap_ttl()).
         *
         * @param tunnel_oid The SAI tunnel object ID.
         * @param ttl_val The new SAI_TUNNEL_ATTR_ENCAP_TTL_VAL.
         * @return SAI_STATUS_SUCCESS, or SAI_STATUS_NOT_SUPPORTED.
         */
        sai_status_t validate_encap_ttl_val(
            _In_ sai_object_id_t tunnel_oid,
            _In_ uint8_t ttl_val);

    private:
        /**
         * @brief Map SAI tunnel TTL/DSCP/ECN modes to VPP tunnel_encap_decap_flags.
         */
        uint8_t map_sai_to_vpp_flags(const SaiObject *tunnel_obj);

        /**
         * @brief Program an MP2MP tunnel term: decapsulate the IP-in-IP
         * packets whose outer destination and source fall in its prefixes.
         *
         * VPP's ipip decapsulates only packets to a local address, so the
         * term is a sonic_ext subnet decap entry instead, which decapsulates
         * on an ingress feature node. Its inner packet is received on a
         * decap-only MP2P tunnel with no address, one per address family
         * that all the MP2MP terms share; the entry carries the decap flags
         * of the term's tunnel. The steps are undone if the request fails.
         */
        sai_status_t create_ipip_subnet_decap_term(
            _In_ sai_object_id_t term_oid,
            _In_ const std::string &serializedObjectId,
            _In_ sai_object_id_t tunnel_oid,
            _In_ const SaiObject *tunnel_obj,
            _In_ sai_object_id_t vr_oid,
            _In_ const sai_ip_prefix_t &dst,
            _In_ const sai_ip_prefix_t &src);

        /**
         * @brief Remove the subnet decap entry of an MP2MP term, then release
         * the shared decap tunnel.
         */
        sai_status_t remove_ipip_subnet_decap_term(
            _In_ const std::string &serializedObjectId,
            _In_ const IpIpTunnelVPPData &data);

        /**
         * @brief Let a P2P or P2MP term win over an MP2MP term whose prefixes
         * it overlaps.
         *
         * The subnet decap node runs before the IP lookup that takes a
         * packet to a P2P or P2MP term's tunnel, so the overlap is a subnet
         * decap entry too: the term's own address, then its peer for P2P or
         * the MP2MP term's source prefix for P2MP, on the term's tunnel. The
         * node prefers it, of the longer destination prefix. Entries the same
         * overlap of several MP2MP terms yields are shared. The steps are
         * undone if the request fails.
         */
        sai_status_t add_subnet_decap_overlap(
            _In_ sai_object_id_t exact_oid,
            _In_ const IpIpTunnelVPPData &exact,
            _In_ sai_object_id_t mp2mp_oid,
            _In_ const IpIpTunnelVPPData &mp2mp);

        /**
         * @brief Remove the overlap entries of a P2P, P2MP or MP2MP term (see
         * add_subnet_decap_overlap()).
         */
        sai_status_t remove_subnet_decap_overlaps(_In_ sai_object_id_t term_oid);

        bool has_subnet_decap_terms() const
        {
            SWSS_LOG_ENTER();

            for (const auto &term : m_ipip_term_map) {
                if (term.second.is_subnet_decap) {
                    return true;
                }
            }
            return false;
        }

        /**
         * @brief The VPP IPIP tunnels the encap nexthops of a tunnel use.
         */
        std::set<uint32_t> get_encap_vpp_tunnels(_In_ sai_object_id_t tunnel_oid) const;

        /**
         * @brief The fixed outer TTL of a tunnel's encap: SAI_TUNNEL_ATTR_ENCAP_TTL_VAL,
         * 255 by default, in the pipe model; 0, none, in the uniform model, the
         * SAI default, which the VPP tunnel flags give.
         */
        uint8_t get_encap_ttl(_In_ sai_object_id_t tunnel_oid);

        /**
         * @brief Whether a VPP IPIP tunnel carries an encap nexthop of a tunnel
         * other than tunnel_oid, with an encap TTL other than ttl.
         *
         * The encap nexthops with the same endpoints share a VPP tunnel, and
         * the sonic_ext plugin gives the whole VPP tunnel the encap TTL, so
         * they must agree on it: a nexthop or a SET of
         * SAI_TUNNEL_ATTR_ENCAP_TTL_VAL that would make them differ, as a pipe
         * nexthop with a uniform one, is not supported. A uniform nexthop also
         * needs the VPP tunnel to copy the inner TTL (get_vpp_tunnel_flags()).
         */
        bool has_other_encap_ttl(
            _In_ uint32_t sw_if_index,
            _In_ sai_object_id_t tunnel_oid,
            _In_ uint8_t ttl);

        /**
         * @brief The tunnel_encap_decap_flags a VPP IPIP tunnel was created
         * with, 0 for a tunnel this does not track. They come from the SAI
         * object that created it, a decap term or an encap nexthop, as VPP
         * takes them only then: the uniform TTL model's copy of the inner TTL
         * (TUNNEL_API_ENCAP_DECAP_FLAG_ENCAP_COPY_HOP_LIMIT) among them.
         */
        uint8_t get_vpp_tunnel_flags(_In_ uint32_t sw_if_index) const;

        /**
         * @brief Apply the encap TTL to a VPP IPIP tunnel.
         *
         * VPP builds the outer header of an IPIP tunnel with TTL 64, and the
         * underlay decrements an IPv4 one, so without the copy flag of the
         * uniform model the outer TTL is 63: the pipe model needs the
         * sonic_ext plugin, which sets the TTL on the tunnel's output arcs and
         * keeps the underlay from decrementing it. The TTL is the one the
         * tunnels of the encap nexthops on the VPP tunnel agree on (see
         * has_other_encap_ttl()): none in the uniform model, or with no encap
         * nexthop.
         *
         * @param sw_if_index VPP sw_if_index of the tunnel.
         * @return SAI_STATUS_SUCCESS if the TTL is in place.
         */
        sai_status_t sync_encap_ttl(_In_ uint32_t sw_if_index);

        /**
         * @brief SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION of a tunnel: FORWARD, the
         * SAI default, if it is not set.
         */
        int32_t get_loopback_action(_In_ sai_object_id_t tunnel_oid);

        /**
         * @brief Apply the loopback packet action to a VPP IPIP tunnel.
         *
         * The action is for a packet that came in from the tunnel's remote
         * endpoint and is routed back to it, whichever SAI tunnel decapsulates
         * it: on a dual ToR, orchagent sets it on the tunnel of the encap
         * nexthop to the peer, which has no decap term, while the P2MP terms
         * of the decap tunnels take in the peer's packets. VPP decapsulates a
         * peer's packets on the P2P tunnel to that peer, though, when there is
         * one (an exact match comes before an MP2P one), and that is the
         * tunnel the encap nexthops to the peer use. So a packet from the peer
         * routed back to it has the VPP tunnel as both its ingress and egress
         * interface, which the sonic_ext plugin drops on the tunnel's output
         * arcs. The action is DROP if the tunnel of any encap nexthop on the
         * VPP tunnel has DROP, else FORWARD.
         *
         * @param sw_if_index VPP sw_if_index of the tunnel.
         * @return SAI_STATUS_SUCCESS if the action is in place.
         */
        sai_status_t sync_loopback_action(_In_ uint32_t sw_if_index);

        /**
         * @brief Resolve a VR OID to a VPP VRF table ID.
         * @return VRF ID, or 0 if not found / NULL OID.
         */
        uint32_t resolve_vrf_id(_In_ sai_object_id_t vr_oid);

        /**
         * @brief Resolve a RIF OID to a VPP VRF table ID via its virtual router.
         * @return VRF ID, or 0 if not found.
         */
        uint32_t resolve_vrf_from_rif(_In_ sai_object_id_t rif_oid);

        /**
         * @brief Create a VPP IPIP tunnel, assign VRF, bring it up, and set unnumbered.
         *
         * Shared by both decap (tunnel_term) and encap (nexthop) paths.
         * Sequence: tunnel_add → UP → set_interface_vrf → unnumbered.
         *
         * @param req VPP IPIP tunnel request (src, dst, mode, flags filled in by caller).
         *            req.src_address is also used for the unnumbered IP search.
         * @param vrf_id VRF to assign the tunnel interface to and scope the unnumbered IP search.
         * @param sw_if_index Output: VPP sw_if_index of the created tunnel.
         * @param unnumbered Whether to borrow the IP of the interface owning
         *            req.src_address; a tunnel with no source has none.
         * @return SAI_STATUS_SUCCESS on success, error on failure (tunnel cleaned up).
         */
        sai_status_t create_ipip_vpp_tunnel(
            _Inout_ vpp_ipip_tunnel_t &req,
            _In_ uint32_t vrf_id,
            _Out_ uint32_t &sw_if_index,
            _In_ bool unnumbered = true);

        /**
         * @brief Tear down and delete a VPP IPIP tunnel.
         *
         * Sets the interface down and calls vpp_ipip_tunnel_del.
         *
         * @param sw_if_index VPP sw_if_index of the tunnel to remove.
         * @return SAI_STATUS_SUCCESS on success, error on failure.
         */
        sai_status_t remove_ipip_vpp_tunnel(_In_ uint32_t sw_if_index);

    private:

        /**
         * @brief Record for a deferred set-unnumbered attempt.
         */
        struct PendingUnnumbered {
            uint32_t sw_if_index;       ///< tunnel sw_if_index
            vpp_ip_addr_t src_address;  ///< tunnel source IP
            uint32_t vrf_id;            ///< VRF for the lookup
        };



        /**
         * @brief Key for deduplicating VPP IPIP tunnels.
         *
         * Multiple SAI objects (decap term + encap nexthop) may map to the same
         * underlying VPP tunnel (same src, dst, mode).  We reference-count to
         * avoid creating duplicates or deleting a tunnel still in use.
         */
        struct IpIpTunnelKey {
            sai_ip_address_t src;
            sai_ip_address_t dst;
            uint8_t mode;

            bool operator==(const IpIpTunnelKey &o) const;
        };

        struct IpIpTunnelKeyHash {
            std::size_t operator()(const IpIpTunnelKey &k) const;
        };

        struct IpIpTunnelRef {
            uint32_t sw_if_index;
            uint32_t refcount;
            // tunnel_encap_decap_flags VPP created the tunnel with, which it
            // keeps for the tunnel's lifetime, whoever uses it
            uint8_t flags;
            // VRF of the tunnel interface
            uint32_t vrf_id;
        };


        SwitchVpp *m_switch_db;

        // Pending unnumbered tunnels
        std::unordered_multimap<std::string, PendingUnnumbered> m_pending_unnumbered;

        // Encap: nexthop OID -> IPIP tunnel data
        std::unordered_map<sai_object_id_t, IpIpTunnelVPPData> m_ipip_encap_nh_map;
        // Decap: tunnel term OID -> IPIP tunnel data
        std::unordered_map<sai_object_id_t, IpIpTunnelVPPData> m_ipip_term_map;

        // IPIP tunnel ref count map
        std::unordered_map<IpIpTunnelKey, IpIpTunnelRef, IpIpTunnelKeyHash> m_ipip_tunnel_refcount;

        // Subnet decap entry of a P2P or P2MP term overlapping MP2MP terms
        struct SubnetDecapOverlap {
            uint32_t vrf_id;
            vpp_ip_addr_t dst;
            uint8_t dst_len;
            vpp_ip_addr_t src;
            uint8_t src_len;
            uint32_t sw_if_index;
            uint8_t flags;
            uint32_t refcount;
        };
        // "vrf dst/len src/len" -> entry
        std::map<std::string, SubnetDecapOverlap> m_subnet_decap_overlaps;
        // (P2P or P2MP term, MP2MP term) -> the key of their entry
        std::map<std::pair<sai_object_id_t, sai_object_id_t>, std::string> m_subnet_decap_overlap_owners;

        // VPP IPIP tunnels with loopback packet action DROP. VPP resets the
        // action of a tunnel it deletes.
        std::set<uint32_t> m_ipip_loopback_drop;

        // Encap TTL of the VPP IPIP tunnels that have one. VPP resets the TTL
        // of a tunnel it deletes.
        std::map<uint32_t, uint8_t> m_ipip_encap_ttl;
    };
}
