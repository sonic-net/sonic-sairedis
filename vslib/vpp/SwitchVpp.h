#pragma once

#include "SwitchStateBase.h"

#include "swss/logger.h"

#include "IpVrfInfo.h"
#include "SaiObjectDB.h"
#include "BitResourcePool.h"
#include "TunnelManager.h"
#include "SwitchVppNexthop.h"
#include "SwitchVppAcl.h"
#include "VppAclInterfacePolicy.h"
#include "SwitchVppPbh.h"
#include "SwitchVppTrim.h"
#include "SwitchVppPolicer.h"
#include "SwitchVppHostifTrap.h"
#include "SwitchVppNat.h"
#include "CRMTracker.h"
#include "PortConfigMap.h"
#include "VppInterfaceRegistry.h"
#include "VppTransaction.h"

#include "vppxlate/SaiVppXlate.h"
#include "vppxlate/SaiRouteStats.h"

#include <list>
#include <set>
#include <vector>
#include <map>
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <chrono>
#include <functional>
#include <queue>
#include <set>
#include <string>
#include <tuple>

#define BFD_MUTEX std::lock_guard<std::mutex> lock(bfdMapMutex);

namespace saivs
{
    /**
     * @brief Value one stored attribute held before it was overwritten.
     *
     * Produced by SwitchVpp::backupAttr() and consumed by
     * SwitchVpp::restoreAttr(). A null m_value means the attribute had no value
     * at the time, in which case restoring removes it again.
     */
    struct SaiAttrBackup
    {
        sai_object_type_t m_objectType = SAI_OBJECT_TYPE_NULL;

        std::string m_serializedObjectId;

        const sai_attr_metadata_t *m_meta = nullptr;

        std::shared_ptr<SaiAttrWrap> m_value;
    };

    class SwitchVpp:
        public SwitchStateBase
    {
        public:

            // name hidding

            using saivs::SwitchStateBase::create;
            using saivs::SwitchStateBase::get;
            using saivs::SwitchStateBase::set;

        public:

            SwitchVpp(
                    _In_ sai_object_id_t switch_id,
                    _In_ std::shared_ptr<RealObjectIdManager> manager,
                    _In_ std::shared_ptr<SwitchConfig> config);

            SwitchVpp(
                    _In_ sai_object_id_t switch_id,
                    _In_ std::shared_ptr<RealObjectIdManager> manager,
                    _In_ std::shared_ptr<SwitchConfig> config,
                    _In_ std::shared_ptr<WarmBootState> warmBootState);

            virtual ~SwitchVpp();

            // This switch performs packet sampling directly in its data plane.
            // Skip the base virtual switch kernel sampler to avoid duplicate ingress samples.
            bool hasNativePacketSampling() const override { return true; }

        protected:

            virtual sai_status_t create_cpu_qos_queues(
                    _In_ sai_object_id_t port_id) override;

            virtual sai_status_t create_qos_queues_per_port(
                    _In_ sai_object_id_t port_id) override;

            virtual sai_status_t create_qos_queues() override;

            virtual sai_status_t create_default_hash() override;

            virtual sai_status_t create_scheduler_group_tree(
                    _In_ const std::vector<sai_object_id_t>& sgs,
                    _In_ sai_object_id_t port_id) override;

            virtual sai_status_t create_scheduler_groups_per_port(
                    _In_ sai_object_id_t port_id) override;

            virtual sai_status_t set_maximum_number_of_childs_per_scheduler_group() override;

            virtual sai_status_t refresh_bridge_port_list(
                    _In_ const sai_attr_metadata_t *meta,
                    _In_ sai_object_id_t bridge_id) override;

            virtual sai_status_t warm_update_queues() override;

            virtual sai_status_t create_port_serdes() override;

            virtual sai_status_t create_port_serdes_per_port(
                    _In_ sai_object_id_t port_id) override;

            virtual sai_status_t refresh_read_only(
                    _In_ const sai_attr_metadata_t *meta,
                    _In_ sai_object_id_t object_id) override;

            virtual sai_status_t refresh_port_oper_speed(
                    _In_ sai_object_id_t port_id) override;

        protected:

            virtual sai_status_t queryDebugCounterCapability(
                    _In_ sai_attr_id_t attr_id,
                    _Inout_ sai_s32_list_t *enum_values_capability) override;

            virtual sai_status_t queryPortStatsCapability(
                    _Inout_ sai_stat_capability_list_t *stats_capability) override;

        private: // debug (configurable drop) counters, SwitchVppDebugCounter.cpp

            struct VppDebugCounter
            {
                uint32_t index;

                int32_t type;

                // Stats segment leaf names under /sonic-ext/drop-reason/.
                std::set<std::string> reasons;

                // Raw VPP count per reason and sw_if_index when the reason was
                // added or the counter last cleared, so that each reason counts
                // only its drops since.
                std::map<std::string, std::map<uint32_t, uint64_t>> base;

                // Per sw_if_index, what reasons since removed had counted, so
                // that removing a reason does not lower the count.
                std::map<uint32_t, uint64_t> removed;
            };

            sai_status_t debugCounterCreate(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t debugCounterSet(
                    _In_ sai_object_id_t object_id,
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t *attr);

            sai_status_t debugCounterRemove(
                    _In_ sai_object_id_t object_id);

            void refreshDropReasonStats(
                    _In_ bool force);

            uint64_t dropReasonRawCount(
                    _In_ const std::string &reason,
                    _In_ uint32_t sw_if_index) const;

            uint64_t debugCounterReasonValue(
                    _Inout_ VppDebugCounter &counter,
                    _In_ const std::string &reason,
                    _In_ uint32_t sw_if_index);

            uint64_t debugCounterValue(
                    _Inout_ VppDebugCounter &counter,
                    _In_ uint32_t sw_if_index);

            std::set<uint32_t> debugCounterIndices(
                    _In_ const VppDebugCounter &counter,
                    _In_ const std::string &reason) const;

            void rebaseDebugCounter(
                    _Inout_ VppDebugCounter &counter);

            void setDebugCounterReasons(
                    _Inout_ VppDebugCounter &counter,
                    _In_ const std::set<std::string> &reasons);

            void addPortDebugCounterStats(
                    _In_ const std::string &if_name,
                    _Inout_ std::map<sai_stat_id_t, uint64_t> &stats);

            void setSwitchDebugCounterStats(
                    _In_ sai_object_id_t switch_id);

            void clearDebugCounterStats(
                    _In_ sai_object_type_t object_type,
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t number_of_counters,
                    _In_ const sai_stat_id_t *counter_ids);

            std::map<sai_object_id_t, VppDebugCounter> m_debugCounters;

            // reason -> sw_if_index -> drops, summed over VPP threads.
            std::map<std::string, std::map<uint32_t, uint64_t>> m_dropReasonStats;
            std::chrono::steady_clock::time_point m_dropReasonStatsTime;
            bool m_dropReasonStatsValid = false;

        private: // from vpp VirtualSwitchSaiInterface

            void setPortStats(
                    _In_ sai_object_id_t oid);

            sai_status_t getRouteStatsExt(
                    _In_ sai_object_id_t oid,
                    _In_ uint32_t number_of_counters,
                    _In_ const sai_stat_id_t *counter_ids,
                    _In_ sai_stats_mode_t mode,
                    _Out_ uint64_t *counters);

            // RIF counters are relative to creation or the last explicit clear.
            static sai_status_t queryRifStats(
                    _In_ const std::string& ifname,
                    _Out_ std::map<sai_stat_id_t, uint64_t>& stats);

            sai_status_t initializeRifStats(
                    _In_ sai_object_id_t oid);

            sai_status_t getRifStatsExt(
                    _In_ sai_object_id_t oid,
                    _In_ uint32_t number_of_counters,
                    _In_ const sai_stat_id_t *counter_ids,
                    _In_ sai_stats_mode_t mode,
                    _Out_ uint64_t *counters);

            /* Translate SAI_ROUTER_INTERFACE_ATTR_LOOPBACK_PACKET_ACTION, or the
             * SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION of an IPINIP tunnel, into
             * the sonic_ext plugin call. Returns SAI_STATUS_NOT_SUPPORTED for
             * any action other than FORWARD/DROP, SAI_STATUS_FAILURE if the
             * feature query or action call fails. */
            static sai_status_t vpp_apply_loopback_action(
                    _In_ const std::string& hwif_name,
                    _In_ int32_t packet_action);

            static sai_status_t validateLoopbackAction(
                    _In_ int32_t packet_action);

            /* Set SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION and apply it to the
             * VPP IPIP tunnels of the tunnel's encap nexthops. The attribute
             * keeps its previous value if VPP does not take the new one. */
            sai_status_t setTunnelLoopbackAction(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t* attr);

            /* Set SAI_TUNNEL_ATTR_ENCAP_TTL_VAL, the outer TTL of the pipe
             * model, of an IPINIP tunnel, and apply it to the VPP IPIP tunnels
             * of the tunnel's encap nexthops. The attribute keeps its previous
             * value if VPP does not take the new one, and a value a VPP tunnel
             * the tunnel shares with another one can't take is not supported.
             * A SET of SAI_TUNNEL_ATTR_ENCAP_TTL_MODE is only taken for the
             * model the tunnel has. */
            sai_status_t setTunnelEncapTtl(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t* attr);

            /* SAI_STATUS_NOT_SUPPORTED for an encap TTL of 0, which the
             * sonic-ext plugin takes as none. */
            static sai_status_t validateEncapTtl(
                    _In_ const std::string &serializedObjectId,
                    _In_ uint8_t ttl);

            bool isIpInIpTunnel(
                    _In_ const std::string &serializedObjectId);

            /* Store a tunnel attribute and apply it to the VPP IPIP tunnels
             * of the tunnel's encap nexthops with apply. If that fails, the
             * previous value is stored again and applied. */
            sai_status_t setTunnelAttrOfVppTunnels(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t* attr,
                    _In_ const std::function<sai_status_t(sai_object_id_t)>& apply);

            /*
             * What a RIF CREATE programs on. The undo actions of its steps are
             * in the request's transaction: only an interface the CREATE made
             * itself is deleted, and settings it changed on an existing one are
             * restored.
             */
            struct RifCreateState
            {
                std::string hwif;
                bool interface_created = false;
                bool resync_children = false;
            };

            sai_status_t vpp_register_router_interface(
                    _In_ sai_object_id_t rif_oid,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t getRouteCounterStats(
                    _In_ sai_object_id_t oid,
                    _Out_ std::map<sai_stat_id_t, uint64_t>& stats,
                    _In_ bool allow_cache = false);

            // Resolve the counter currently bound to a route via the SaiObjectDB
            // relationship (route's SAI_ROUTE_ENTRY_ATTR_COUNTER_ID). Returns
            // SAI_NULL_OBJECT_ID when the route is unbound or absent.
            sai_object_id_t getRouteBoundCounter(
                    _In_ const std::string& serializedRouteId);

            // Overload for callers that already hold the committed route object,
            // avoiding a redundant SaiObjectDB lookup. The object must be the
            // committed SaiObjectDB object (e.g. from get_sai_object), not an
            // in-flight cached object, so the bound counter reflects DB state.
            sai_object_id_t getRouteBoundCounter(
                    _In_ const SaiObject* route_obj);

            // Resolve the single route bound to a counter via the SaiObjectDB
            // child relationship. The counter<->route binding is kept 1:1, so at
            // most one route is expected. Returns false when no route is bound.
            bool getCounterBoundRoute(
                    _In_ sai_object_id_t counter_oid,
                    _Out_ std::string& route);

            // Read VPP route stats for a stats index and fill packets/bytes into
            // the stats map. Returns SAI_STATUS_SUCCESS or SAI_STATUS_FAILURE.
            sai_status_t readRouteStatsByIndex(
                    _In_ uint32_t stats_index,
                    _Out_ std::map<sai_stat_id_t, uint64_t>& stats,
                    _In_ bool allow_cache = false);

            // Read VPP route stats for a single stats index. When allow_cache is
            // true the value is served from a short-lived full-dump cache so a
            // FlexCounter polling cycle does one VPP dump instead of one per
            // counter. Returns 0 on success, -ENOENT if the index is absent from
            // a fresh dump, or -EIO on dump failure.
            int getRouteStatsFromCache(
                    _In_ uint32_t stats_index,
                    _Out_ vpp_route_stats_t *stats);

            uint64_t getRouteCounterDelta(
                    _In_ sai_object_id_t oid,
                    _In_ sai_stat_id_t id,
                    _In_ uint64_t current,
                    _In_ uint64_t base);

            void carryRouteCounterStatsDelta(
                    _In_ sai_object_id_t oid,
                    _In_ const std::map<sai_stat_id_t, uint64_t>& stats);

            void recordRouteStatsIndexAndResetBase(
                    _In_ const std::string& route,
                    _In_ uint32_t stats_index,
                    _In_ bool has_old_counter_stats,
                    _In_ const std::map<sai_stat_id_t, uint64_t>& old_counter_stats);

            sai_status_t buildNhgMember(
                    _In_ const SaiObject& nhg_mbr_obj,
                    _Out_ nexthop_grp_member_t& member);

            void updateRoutesForNhgMember(
                    _In_ const std::unordered_map<std::string, std::shared_ptr<SaiObject>>& routes,
                    _Inout_ nexthop_grp_member_t& member,
                    _In_ bool isAdd);

            struct DetachedNexthopRoutes
            {
                struct SavedCounterStats
                {
                    bool has_old_stats = false;
                    std::map<sai_stat_id_t, uint64_t> old_stats;
                };

                std::vector<std::shared_ptr<SaiObject>> direct_routes;
                std::vector<std::pair<std::shared_ptr<SaiObject>, std::shared_ptr<SaiDBObject>>> nhg_members;
                std::map<std::string, SavedCounterStats> counter_stats;
            };

            void detachRoutesForNexthops(
                    _In_ const std::vector<sai_object_id_t>& nh_oids,
                    _Out_ DetachedNexthopRoutes& state);

            void reattachRoutesForNexthops(
                    _In_ const DetachedNexthopRoutes& state);

            sai_status_t setRouteCounterBinding(
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t counter_oid);

            void removeRouteCounterBinding(
                    _In_ const std::string &serializedObjectId);

        public: // from VirtualSwitchSaiInterface changed functions

            virtual sai_status_t queryAttributeCapability(
                    _In_ sai_object_id_t switch_id,
                    _In_ sai_object_type_t object_type,
                    _In_ sai_attr_id_t attr_id,
                    _Out_ sai_attr_capability_t *capability) override;

            virtual sai_status_t queryAttrEnumValuesCapability(
                    _In_ sai_object_id_t switch_id,
                    _In_ sai_object_type_t object_type,
                    _In_ sai_attr_id_t attr_id,
                    _Inout_ sai_s32_list_t *enum_values_capability) override;

            virtual sai_status_t queryStatsCapability(
                    _In_ sai_object_id_t switch_id,
                    _In_ sai_object_type_t object_type,
                    _Inout_ sai_stat_capability_list_t *stats_capability) override;

            virtual sai_status_t queryStatsStCapability(
                    _In_ sai_object_id_t switch_id,
                    _In_ sai_object_type_t object_type,
                    _Inout_ sai_stat_st_capability_list_t *stats_capability) override;

            virtual uint64_t getObjectTypeAvailability(
                    _In_ sai_object_type_t object_type) override;

            virtual sai_status_t getStatsExt(
                    _In_ sai_object_type_t object_type,
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t number_of_counters,
                    _In_ const sai_stat_id_t *counter_ids,
                    _In_ sai_stats_mode_t mode,
                    _Out_ uint64_t *counters) override;

            virtual void processFdbEntriesForAging() override;

            // Applies a link or BFD state event that vppProcessEvents() posted
            // (EventPayloadVppEvent): called from the vslib event queue thread
            // with m_apimutex held, so it never runs concurrently with an API
            // call, e.g. the create of the BFD session the event reports on.
            virtual void syncOnPlatformEvent(
                    _In_ std::shared_ptr<EventPayloadPlatformEvent> payload) override;

        public:

            // Key for the m_vpp_fdb_entries snapshot map.
            // Uniquely identifies an L2FIB entry within VPP: a MAC address
            // learned on a specific bridge domain (bd_id == SAI VLAN ID).
            // Used to detect LEARNED/AGED/MOVE events by diffing VPP push
            // notifications against the previously-known state.
            struct VppFdbKey {
                uint8_t mac[6];   // source MAC address
                uint32_t bd_id;   // VPP bridge domain ID (equals SAI VLAN ID)
                bool operator<(const VppFdbKey &o) const {
                    int r = memcmp(mac, o.mac, 6);
                    if (r != 0) return r < 0;
                    return bd_id < o.bd_id;
                }
            };

        public:

            virtual sai_status_t create(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list) override;

            virtual sai_status_t remove(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serializedObjectId) override;

            virtual sai_status_t set(
                    _In_ sai_object_type_t objectType,
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t* attr) override;

            virtual sai_status_t get(
                    _In_ sai_object_type_t objectType,
                    _In_ const std::string &serializedObjectId,
                    _In_ uint32_t attr_count,
                    _Out_ sai_attribute_t *attr_list) override;

        private:

            // Bodies of create/remove/set, run inside the request's transaction
            sai_status_t create_dispatch(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t remove_dispatch(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serializedObjectId);

            sai_status_t set_dispatch(
                    _In_ sai_object_type_t objectType,
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t* attr);

        protected:

            sai_status_t check_create_internal(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serializedObjectId) const;

            virtual sai_status_t create_internal(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list) override;

            virtual sai_status_t remove_internal(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serializedObjectId) override;

            virtual sai_status_t set_internal(
                    _In_ sai_object_type_t objectType,
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t* attr) override;

            /**
             * @brief Take a copy of what an attribute holds right now.
             *
             * Some set paths have to commit to the state before VPP is
             * programmed, because the programming is built out of the state.
             * The copy taken here is what lets a rejected programming attempt
             * be undone, so the state keeps describing what VPP enforces.
             *
             * Fails only if the object or the attribute id is unknown. An
             * attribute that merely has no value yet backs up successfully and
             * is removed again by restoreAttr().
             */
            sai_status_t backupAttr(
                    _In_ sai_object_type_t objectType,
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_attr_id_t attrId,
                    _Out_ SaiAttrBackup &backup);

            /**
             * @brief Put an attribute back the way backupAttr() found it.
             */
            sai_status_t restoreAttr(
                    _In_ const SaiAttrBackup &backup);

            virtual sai_status_t createPort(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list) override;

            sai_status_t create_port_dependencies(
                    _In_ sai_object_id_t port_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            /*
             * Overridden purely to deregister the port from m_ifaceRegistry.
             * The base class knows nothing about the registry, so without this
             * a removed physical port would leave its record behind -- and
             * because addPhysicalPort() refuses a hwif that is already
             * registered, a later re-add of the same hwif would silently get no
             * record at all. LAG and sub-port teardown already do this.
             */
            virtual sai_status_t removePort(
                    _In_ sai_object_id_t objectId) override;

            virtual sai_status_t setPort(
                    _In_ sai_object_id_t portId,
                    _In_ const sai_attribute_t* attr) override;

            virtual sai_status_t setAclEntry(
                    _In_ sai_object_id_t entry_id,
                    _In_ const sai_attribute_t* attr) override;

            virtual sai_status_t bulkCreate(
                    _In_ sai_object_id_t switch_id,
                    _In_ sai_object_type_t object_type,
                    _In_ const std::vector<std::string> &serialized_object_ids,
                    _In_ const uint32_t *attr_count,
                    _In_ const sai_attribute_t **attr_list,
                    _In_ sai_bulk_op_error_mode_t mode,
                    _Out_ sai_status_t *object_statuses) override;

            virtual sai_status_t bulkRemove(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::vector<std::string> &serialized_object_ids,
                    _In_ sai_bulk_op_error_mode_t mode,
                    _Out_ sai_status_t *object_statuses) override;

            virtual sai_status_t bulkSet(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::vector<std::string> &serialized_object_ids,
                    _In_ const sai_attribute_t *attr_list,
                    _In_ sai_bulk_op_error_mode_t mode,
                    _Out_ sai_status_t *object_statuses) override;

            virtual sai_status_t bulkGet(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::vector<std::string> &serialized_object_ids,
                    _In_ const uint32_t *attr_count,
                    _Inout_ sai_attribute_t **attr_list,
                    _In_ sai_bulk_op_error_mode_t mode,
                    _Out_ sai_status_t *object_statuses) override;

        protected: // hostif

            static int vs_create_tap_device(
                    _In_ const char *dev,
                    _In_ int flags);

            static int vs_set_dev_mac_address(
                    _In_ const char *dev,
                    _In_ const sai_mac_t& mac);

            virtual int vs_set_dev_admin_up(
                    _In_ const char *dev,
                    _In_ bool up);

            virtual int exec(const std::string& command, std::string& output);

            static int promisc(
                    _In_ const char *dev);

            static sai_status_t add_tc_filter_redirect(
                    _In_ const std::string& tap,
                    _In_ const std::string& hostIfname);

            sai_status_t add_tc_filter_redirect_to_vrf(
                    _In_ const std::string& tap,
                    _In_ const std::string& vrf);

            void del_tc_filter_redirect(
                    _In_ const std::string& tap);

            virtual bool hostif_create_tap_veth_forwarding(
                    _In_ const std::string &tapname,
                    _In_ int tapfd,
                    _In_ sai_object_id_t port_id) override;

            bool register_hostif_info(
                    _In_ const std::string &tapname,
                    _In_ int tapfd,
                    _In_ sai_object_id_t port_id);

            virtual sai_status_t vs_create_hostif_tap_interface(
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list) override;

            virtual sai_status_t vs_remove_hostif_tap_interface(
                    _In_ sai_object_id_t hostif_id) override;

            virtual bool hasIfIndex(
                    _In_ int ifIndex) const override;

        private:

            // std::map<sai_object_id_t, std::string> phMap; // TODO to be removed

        public: // VPP (SwitchStateBase.h)

            sai_status_t vpp_dp_initialize();

            sai_status_t vpp_create_default_1q_bridge();

            sai_status_t createVlanMember(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t vpp_create_vlan_member(
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeVlanMember(
                    _In_ sai_object_id_t objectId);

            sai_status_t vpp_remove_vlan_member(
                    _In_ sai_object_id_t vlan_member_oid);

            // Handles SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE and
            // SAI_VLAN_ATTR_UNKNOWN_MULTICAST_FLOOD_CONTROL_TYPE, which
            // orchagent sets when proxy ARP is toggled on a VLAN interface.
            sai_status_t vpp_set_vlan_attribute(
                    _In_ sai_object_id_t vlan_oid,
                    _In_ const sai_attribute_t *attr);

            // True if the given VLAN flood-control attribute is currently
            // stored as SAI_VLAN_FLOOD_CONTROL_TYPE_NONE, i.e. the matching
            // classify punt should be installed. The stored VLAN object is the
            // single source of truth; an attribute that was never set falls
            // back to the SAI default of ALL (no punt).
            bool vlan_flood_punt_enabled(
                    _In_ sai_object_id_t vlan_oid,
                    _In_ sai_attr_id_t attr_id);

            // Resolves SAI_BRIDGE_PORT_ATTR_PORT_ID on a bridge port. Returns
            // false, rather than throwing or dereferencing a null attribute,
            // if the bridge port or the attribute is not in the object store.
            bool bridge_port_to_port_id(
                    _In_ sai_object_id_t br_port_oid,
                    _Out_ sai_object_id_t &port_id);

            // Resolves a VLAN member to the VPP interface that actually is the
            // bridge domain member (the parent for an untagged member,
            // <parent>.<vid> for a tagged one) and its tagging mode. Returns
            // false for members with no VPP interface, e.g. tunnel bridge
            // ports, or if the interface name cannot be resolved.
            bool vlan_member_hwif(
                    _In_ const SaiObject &vlan_member,
                    _In_ uint16_t vlan_id,
                    _Out_ std::string &hwif_name,
                    _Out_ bool &is_tagged);

            sai_status_t vpp_create_bvi_interface(
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list,
                    _Inout_ RifCreateState& state);

            sai_status_t vpp_delete_bvi_interface(
                    _In_ sai_object_id_t bvi_obj_id);

            sai_status_t vpp_update_bvi_interface(
                    _In_ sai_object_id_t rif_obj_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t vpp_set_bvi_admin_state(
                    _In_ const char *hwif_name,
                    _In_ const sai_attribute_t *attr_admin,
                    _In_ bool was_up);

            sai_status_t createLag(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            virtual sai_status_t setLag(
                    _In_ sai_object_id_t lagId,
                    _In_ const sai_attribute_t* attr);
            virtual sai_status_t setLagMember(
                    _In_ sai_object_id_t lagMemberId,
                    _In_ const sai_attribute_t* attr);

            enum class LagMemberEgressDisableAction
            {
                NONE,
                DISABLE,
                ENABLE,
            };

            static LagMemberEgressDisableAction getLagMemberEgressDisableAction(
                    _In_ bool requested_egress_disable,
                    _In_ bool current_attr_found,
                    _In_ bool current_egress_disable);

            sai_status_t vpp_create_lag(
                    _In_ sai_object_id_t lag_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);
            sai_status_t removeLag(
                    _In_ sai_object_id_t lag_oid);
            sai_status_t vpp_remove_lag(
                    _In_ sai_object_id_t lag_oid);
	    sai_status_t createLagMember(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);
	    sai_status_t vpp_create_lag_member(
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);
	    sai_status_t removeLagMember(
                    _In_ sai_object_id_t lag_member_oid);
	    sai_status_t vpp_remove_lag_member(
                    _In_ sai_object_id_t lag_member_oid);
	    sai_status_t restorePortTapMac(
                    _In_ sai_object_id_t port_oid);
	    void vpp_set_lag_member_ip6(
                    _In_ sai_object_id_t port_oid,
                    _In_ bool enable);
	    sai_status_t vpp_ensure_lag_lcp(
                    _In_ sai_object_id_t lag_oid);
	    sai_status_t vpp_set_lag_member_egress_disable(
                    _In_ sai_object_id_t lag_member_oid,
                    _In_ bool egress_disable);
	    sai_status_t get_lag_member_port(
                    _In_ sai_object_id_t lag_member_oid,
                    _Out_ sai_object_id_t& port_oid);
	    sai_status_t get_lag_member_bond_index(
                    _In_ sai_object_id_t lag_member_oid,
                    _Out_ uint32_t& bond_sw_if_index);

            /* FDB Entry and Flush SAI Objects */
            sai_status_t FdbEntryadd(
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t vpp_fdbentry_add(
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t FdbEntrydel(
                    _In_ const std::string &serializedObjectId);

            sai_status_t vpp_fdbentry_del(
                    _In_ const std::string &serializedObjectId);

            sai_status_t FdbEntryset(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t *attr);

            sai_status_t vpp_fdbentry_flush(
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            /**
             * @brief Check if a bridge port is of type TUNNEL.
             *
             * Tunnel bridge ports carry SAI_BRIDGE_PORT_ATTR_TUNNEL_ID instead of
             * SAI_BRIDGE_PORT_ATTR_PORT_ID.  VPP functions that dereference PORT_ID
             * must call this first to avoid null-pointer crashes.
             *
             * @param[in] br_port_id The bridge port object ID to check.
             * @return true if the bridge port type is SAI_BRIDGE_PORT_TYPE_TUNNEL.
             */
            bool is_tunnel_bridge_port(
                    _In_ sai_object_id_t br_port_id);

            /* BFD Session */
            sai_status_t bfd_session_add(
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t vpp_bfd_session_add(
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t bfd_session_del(
                    _In_ const std::string &serializedObjectId);

            sai_status_t vpp_bfd_session_del(
                    _In_ const std::string &serializedObjectId);

        private: // VPP // BFD related

            typedef struct _vpp_bfd_info_t // TODO to separate file
            {
                //uint32_t sw_if_index;
                bool multihop; sai_ip_address_t local_addr;
                sai_ip_address_t peer_addr;

                // Define the < operator for comparison
                bool operator<(const _vpp_bfd_info_t& other) const
                {
                    // compare local IP address first
                    int cmp = std::memcmp(&local_addr, &other.local_addr, sizeof(sai_ip_address_t));

                    if (cmp != 0)
                    {
                        return cmp < 0;
                    }

                    // compare peer IP address
                    cmp = std::memcmp(&peer_addr, &other.peer_addr, sizeof(sai_ip_address_t));

                    if (cmp != 0)
                    {
                        return cmp < 0;
                    }

                    // compare multihop flag
                    return multihop < other.multihop;
                }
            } vpp_bfd_info_t;

            std::map<vpp_bfd_info_t, sai_object_id_t> m_bfd_info_map;
            std::mutex bfdMapMutex; // TODO fix naming

            void send_bfd_state_change_notification(
                    _In_ sai_object_id_t bfd_oid,
                    _In_ sai_bfd_session_state_t state,
                    _In_ bool force);

            void update_bfd_session_state(
                    _In_ sai_object_id_t bfd_oid,
                    _In_ sai_bfd_session_state_t state);

            sai_status_t asyncBfdStateUpdate(vpp_bfd_state_notif_t *bfd_notif);

        public: // VPP

            // TODO wiird function, max attr_count

            sai_status_t get_max(
                    _In_ sai_object_type_t objectType,
                    _In_ const std::string &serializedObjectId,
                    _In_ const uint32_t max_attr_count,
                    _Out_ uint32_t *attr_count,
                    _Out_ sai_attribute_t *attr_list);

        public: // VPP

            std::shared_ptr<SaiDBObject> get_sai_object(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serialized_object_id);

            static int vpp_promisc(
                    _In_ const char *dev);

            static int vpp_create_tap_device(
                    _In_ const char *dev,
                    _In_ int flags);

        public: // VPP

            friend class TunnelManager;
            friend class SwitchVppPbh;
            friend class SwitchVppTrim;

        private: // VPP

            SaiObjectDB m_object_db;
            TunnelManager m_tunnel_mgr;
            SwitchVppPbh m_pbh;

            SwitchVppTrim m_trim;

        private: // VPP

            std::map<sai_object_id_t, std::shared_ptr<IpVrfInfo>> vrf_objMap;
            bool nbr_env_read = false;
            // nbr_active is true by default, can be set to false by env var NO_LINUX_NL = n.
            // If false, it will rely on linux_nl_plugin to sync ip to VPP.
            // no neighbor entries will be added to vpp from SAI
            bool nbr_active = true;
            std::map<std::string, std::string> m_intf_prefix_map;
            std::unordered_map<std::string, uint32_t> lpbInstMap;
            std::unordered_map<std::string, std::string> lpbIpToHostIfMap;
            std::unordered_map<std::string, std::string> lpbIpToIfMap;
            std::unordered_map<std::string, std::string> lpbHostIfToVppIfMap;

        protected: // VPP

            sai_status_t fillNHGrpMember(
                    nexthop_grp_member_t *nxt_grp_member,
                    sai_object_id_t next_hop_oid,
                    uint32_t next_hop_weight,
                    uint32_t next_hop_sequence);

            sai_status_t IpRouteNexthopGroupEntry(
                    _In_ sai_object_id_t next_hop_grp_oid,
                    _Out_ nexthop_grp_config_t **nxthop_group);

            sai_status_t IpRouteNexthopEntry(
                    _In_ sai_object_id_t next_hop_oid,
                    _Out_ nexthop_grp_config_t **nxthop_group_cfg);

            sai_status_t createNexthop(
                    _In_ const std::string& serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeNexthop(
                    _In_ const std::string &serializedObjectId);

            sai_status_t createNexthopGroupMember(
                    _In_ const std::string& serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeNexthopGroupMember(
                    _In_ const std::string& serializedObjectId);

        protected: // VPP

            sai_status_t createRouterif(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeRouterif(
                    _In_ sai_object_id_t objectId);

            sai_status_t vpp_create_router_interface(
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list,
                    _Inout_ RifCreateState& state);

            sai_status_t vpp_rif_ip6_enable_disable(
                    _In_ const std::string& hwif_name,
                    _In_ bool enable);

            sai_status_t vpp_update_router_interface(
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t vpp_remove_router_interface(
                    _In_ sai_object_id_t objectId);

            sai_status_t vpp_router_interface_set_vrf(
                    _In_ sai_object_id_t vr_oid,
                    _In_ const char *hwif_name,
                    _In_ uint32_t sub_id,
                    _In_ const char *linux_ifname,
                    _Inout_ RifCreateState *state = nullptr);

            sai_status_t vpp_add_del_intf_ip_addr_norif (
                    _In_ const std::string& ip_prefix_key,
                    _In_ sai_route_entry_t& route_entry,
                    _In_ bool is_add);

            sai_status_t vpp_interface_ip_address_update (
                    _In_ const char *hw_ifname,
                    _In_ const std::string &serializedObjectId,
                    _In_ bool is_add);

            sai_status_t process_interface_loopback (
                    _In_ const std::string &serializedObjectId,
                    _In_ bool &isLoopback,
                    _In_ bool is_add);

            sai_status_t vpp_add_lpb_intf_ip_addr (
                    _In_ const std::string &serializedObjectId);

            sai_status_t vpp_del_lpb_intf_ip_addr (
                    _In_ const std::string &serializedObjectId);

            int getNextLoopbackInstance();

            void markLoopbackInstanceDeleted(
                    _In_ int instance);

            bool vpp_intf_get_prefix_entry(
                    _In_ const std::string& intf_name,
                    _In_ std::string& ip_prefix);

            void vpp_intf_remove_prefix_entry(
                    _Inout_ const std::string& intf_name);

            sai_status_t asyncIntfStateUpdate(
                    _In_ const char *hwif_name,
                    _In_ bool link_up);

            sai_status_t vpp_set_interface_state (
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t vlan_id,
                    _In_ bool is_up,
                    _In_ uint32_t attr_count = 0,
                    _In_ const sai_attribute_t *attr_list = nullptr);

            /*
             * Sets the admin state of a VPP sub-interface (<parent>.<vlan>).
             * VPP refuses admin up on a sub-interface whose parent is admin
             * down, and doesn't bring it up when the parent comes up later, so
             * a refused admin up is kept in m_sub_if_admin_up_pending and
             * applied by vpp_resync_sub_interface_admin_state() once the
             * parent goes admin up.
             */
            int vpp_set_sub_interface_state(
                    _In_ const std::string& sub_hwif,
                    _In_ bool is_up);

            /*
             * Applies the deferred admin ups of a parent's sub-interfaces and
             * takes them off m_sub_if_admin_up_pending. Returns each one with
             * whether VPP took the admin up, so a caller that undoes its own
             * parent admin up can defer them again (deferSubInterfaceAdminUp).
             */
            std::vector<std::pair<std::string, bool>> vpp_resync_sub_interface_admin_state(
                    _In_ const std::string& parent_hwif);

            /*
             * Records the undo of a resync in the active transaction: back to
             * admin down and back on m_sub_if_admin_up_pending.
             */
            void deferSubInterfaceAdminUp(
                    _In_ const std::vector<std::pair<std::string, bool>>& applied);

            // set ethernet interface mtu including L2 header
            sai_status_t vpp_set_port_mtu (
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t vlan_id,
                    _In_ uint32_t mtu,
                    _In_ uint32_t attr_count = 0,
                    _In_ const sai_attribute_t *attr_list = nullptr);
            // set sw interface mtu excluding L2 header
            sai_status_t vpp_set_interface_mtu (
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t vlan_id,
                    _In_ uint32_t mtu);

            // set ethernet interface link speed
            sai_status_t vpp_set_port_speed (
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t vlan_id,
                    _In_ uint32_t speed,
                    _In_ uint32_t attr_count = 0,
                    _In_ const sai_attribute_t *attr_list = nullptr);

            sai_status_t UpdatePort(
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t createVrf(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeVrf(
                    _In_ sai_object_id_t objectId);

            sai_status_t vpp_create_vrf_table(
                    _In_ sai_object_id_t objectId);

            std::shared_ptr<IpVrfInfo> vpp_get_ip_vrf(
                    _In_ sai_object_id_t objectId);

            sai_status_t addRemoveIpNbr(
                    _In_ const std::string &serializedObjectId,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list,
                    _In_ bool is_add,
                    _In_ bool program_adjacency = true,
                    _In_ bool program_host_route = false);

            // hwif name -> number of subnet broadcast neighbors on it, refcounts the
            // per-interface ip4 directed-broadcast flag.
            std::map<std::string, uint32_t> m_directed_bcast_hwif;

            sai_status_t updateDirectedBroadcast(
                    _In_ const std::string &hwif_name,
                    _In_ bool is_add);

            sai_status_t addIpNbr(
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeIpNbr(
                    _In_ const std::string &serializedObjectId);

            sai_status_t setIpNbr(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t *attr);

            bool is_ip_nbr_active();

            sai_status_t addIpRoute(
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);
            sai_status_t removeIpRoute(
                    _In_ const std::string &serializedObjectId);

            sai_status_t addMplsRoute(
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);
            sai_status_t removeMplsRoute(
                    _In_ const std::string &serializedObjectId);
            sai_status_t mplsRouteAddRemove(
                    _In_ const SaiObject *inseg_obj,
                    _In_ const std::string &serializedObjectId,
                    _In_ bool is_add);
            sai_status_t fillMplsNexthop(
                    _In_ const SaiObject *nh_obj,
                    _Out_ vpp_mpls_nexthop_t *vnh);
            void getOutsegTtl(
                    _In_ const SaiObject *nh_obj,
                    _Out_ uint8_t *ttl,
                    _Out_ uint8_t *exp,
                    _Out_ uint8_t *is_uniform);
            sai_status_t ensureMplsTable();

            sai_status_t IpRouteNexthopEntry(
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list,
                    sai_ip_address_t *ip_address,
                    sai_object_id_t *next_rif_oid);

            std::string convertIPToString(
                    _In_ const sai_ip_addr_t &ipAddress);

            std::string convertIPv6ToString(
                    _In_ const sai_ip_addr_t &ipAddress,
                    _In_ int ipFamily);

            std::string extractDestinationIP(
                    _In_ const std::string &serializedObjectId);

            unsigned long ipToInteger(
                    _In_ const std::string &ipAddress);

            // With replace, an add swaps all the route's VPP paths for the new
            // ones in one step (is_multipath=0), even for a next hop group.
            sai_status_t IpRouteAddRemove(
                    _In_ const SaiObject* route_obj,
                    _In_ bool is_add,
                    _Out_ uint32_t *stats_index = nullptr,
                    _In_ bool replace = false);

            // For an undo: adds the route back, and its stats index, keeping
            // old_stats_index when VPP returns none. Returns 0 on success.
            int restoreIpRoute(
                    _In_ const SaiObject* route_obj,
                    _In_ uint32_t old_stats_index,
                    _In_ bool replace);

            sai_status_t IpRoutePathAddRemove(
                    _In_ const SaiObject* route_obj,
                    _In_ nexthop_grp_member_t *member,
                    _In_ bool is_add,
                    _Out_ uint32_t *stats_index = nullptr);

            const char* resolveNexthopMemberHwif(
                    _In_ const nexthop_grp_member_t *member,
                    _Out_ std::string &member_hwif);

            sai_status_t updateIpRoute(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t *attr_list);

            int vpp_add_ip_vrf(
                    _In_ sai_object_id_t objectId,
                    _In_ uint32_t vrf_id);

            int vpp_del_ip_vrf(
                    _In_ sai_object_id_t objectId);

            int vpp_ip4_limited_broadcast_receive(
                    _In_ uint32_t vrf_id,
                    _In_ bool is_add);

            int vpp_get_vrf_id(
                    _In_ const char *linux_ifname,
                    _Out_ uint32_t *vrf_id);

        private: // VPP

            typedef struct vpp_ace_cntr_info_ // TODO to separate file
            {
                sai_object_id_t tbl_oid;
                sai_object_id_t ace_oid;
                uint32_t acl_index;
                uint32_t vpp_rule_base_index;
                uint32_t num_rules;

            } vpp_ace_cntr_info_t;

            std::map<sai_object_id_t, std::list<sai_object_id_t>> m_acl_tbl_rules_map;
            std::map<sai_object_id_t, std::list<std::string>> m_acl_tbl_hw_ports_map;
            std::map<sai_object_id_t, uint32_t> m_acl_swindex_map;
            std::map<sai_object_id_t, uint32_t> m_tunterm_acl_swindex_map;
            std::map<sai_object_id_t, uint32_t> m_acl_deferred_mirror_count_map;
            std::map<sai_object_id_t, std::list<sai_object_id_t>> m_acl_tbl_grp_mbr_map;
            std::map<sai_object_id_t, std::list<sai_object_id_t>> m_acl_tbl_grp_ports_map;
            std::map<sai_object_id_t, vpp_ace_cntr_info_t> m_ace_cntr_info_map;

            // Generic per-port ACL table bookkeeping.
            //
            // m_port_acl_tables records, per VPP interface (hwif name), the set
            // of ACL tables currently bound to it in each direction. It is not
            // specific to any feature: it provides a forward (port -> tables)
            // and, via getPortsWithAclTable(), a reverse (table -> ports)
            // lookup for anything that needs to map ports to ACL tables (the
            // ip2me hook today, egress features tomorrow).
            using PortAclTables = VppAclInterfacePolicy;
            std::map<std::string, PortAclTables> m_port_acl_tables;
            // Successful ACL API calls may precede a failed tunterm bind.
            // Retain that outstanding operation so an identical retry repairs it.
            std::map<std::tuple<std::string, sai_object_id_t, bool>, bool> m_acl_tunterm_pending;

            // ip2me (receive-DPO check before ACL) tracking.
            //
            // A table is an "ip2me drop table" if it carries at least one
            // DROP/deny rule and could therefore discard ip2me (for-us)
            // traffic; the set is kept current by AclTblConfig. A table whose
            // drop-ness flips after it is bound is re-evaluated against the
            // ingress bindings in m_port_acl_tables. The sonic_ext ip2me
            // feature is enabled on an interface while any of its bound ingress
            // tables is a drop table, and disabled otherwise;
            // m_ip2me_enabled_ports records the last programmed state to keep
            // the enable/disable calls idempotent.
            std::set<sai_object_id_t> m_ip2me_drop_tables;
            std::set<std::string> m_ip2me_enabled_ports;

            std::map<std::string, uint32_t> m_routeStatsIndexMap;
            std::map<sai_object_id_t, std::map<sai_stat_id_t, uint64_t>> m_routeCounterStatsBaseMap;

            // Absolute VPP counters at RIF creation or the last READ_AND_CLEAR.
            std::map<sai_object_id_t, std::map<sai_stat_id_t, uint64_t>> m_rifStatsBaseMap;
            std::map<sai_object_id_t, std::map<sai_stat_id_t, uint64_t>> m_routeCounterStatsCarryMap;

            // Short-lived cache of a full "/net/route/to" dump, keyed by VPP stats
            // index, used by the FlexCounter polling path (getRouteStatsFromCache).
            std::unordered_map<uint32_t, vpp_route_stats_t> m_routeStatsCache;
            std::chrono::steady_clock::time_point m_routeStatsCacheTime;
            bool m_routeStatsCacheValid = false;
            std::mutex m_routeStatsCacheMutex;
            std::map<sai_object_id_t, sai_object_id_t> m_sflow_port_to_samplepacket;
            // TAM object bound to the switch for drop monitoring, and the policer
            // carrying SONiC's drop_monitor_limit, see sflowDropMonitorPolicer()
            sai_object_id_t m_sflow_drop_tam = SAI_NULL_OBJECT_ID;
            sai_object_id_t m_sflow_drop_policer = SAI_NULL_OBJECT_ID;

            uint32_t m_acl_default_swindex = 0;
            bool m_acl_default_created = false;
            uint32_t m_acl_deferred_mirror_count = 0;
            bool m_acl_egress_mirror_feature_enabled = false;

        protected: // CoPP: POLICER / HOSTIF_TRAP / HOSTIF_TRAP_GROUP

            // Guards m_policer_map, m_trap_group_map, and m_trap_map together.
            // VPP RPCs must run outside this lock.
            std::mutex m_copp_state_mutex;

            // SAI POLICER OID -> VPP-side policer identity (name + index).
            // Protected by m_copp_state_mutex.
            std::map<sai_object_id_t, vpp_policer_entry_t> m_policer_map;

            sai_status_t createPolicer(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t programPolicer(
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list,
                    _In_ bool is_replace);

            sai_status_t programPolicerNow(
                    _In_ sai_object_id_t object_id,
                    _In_ const vpp_policer_t &vpp_policer,
                    _In_ bool is_replace);

            sai_status_t removePolicer(
                    _In_ const std::string &serializedObjectId);

            sai_status_t setPolicer(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t *attr);

            sai_status_t getPolicerStats(
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t number_of_counters,
                    _In_ const sai_stat_id_t *counter_ids,
                    _Out_ uint64_t *counters);

        protected: // CoPP: HOSTIF_TRAP / HOSTIF_TRAP_GROUP

            std::map<sai_object_id_t, vpp_trap_group_entry_t> m_trap_group_map;
            std::map<sai_object_id_t, vpp_trap_entry_t> m_trap_map;

            // The provider exposes one physical row per semantic trap type.
            // Remember which SAI owner most recently programmed that row so a
            // failed overlapping create/set/remove can restore the exact
            // pre-operation policer rather than whichever map entry is visited
            // first. Protected by m_copp_state_mutex.
            std::map<sai_hostif_trap_type_t, sai_object_id_t> m_semantic_trap_binding_owner;

            sai_status_t createHostifTrapGroup(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeHostifTrapGroup(
                    _In_ const std::string &serializedObjectId);

            sai_status_t setHostifTrapGroup(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t *attr);

            sai_status_t createHostifTrap(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeHostifTrap(
                    _In_ const std::string &serializedObjectId);

            sai_status_t setHostifTrap(
                    _In_ const std::string &serializedObjectId,
                    _In_ const sai_attribute_t *attr);

            sai_status_t installTrapClassify(
                    _In_ sai_object_id_t trap_oid,
                    _In_ const vpp_trap_entry_t &trap,
                    _In_ uint32_t vpp_policer_index);

            sai_status_t installTrapClassifyNow(
                    _In_ sai_object_id_t trap_oid,
                    _In_ const vpp_trap_entry_t &trap,
                    _In_ uint32_t vpp_policer_index);

            sai_status_t uninstallTrapClassify(
                    _In_ sai_object_id_t trap_oid,
                    _In_ const vpp_trap_entry_t &trap);

            sai_status_t uninstallTrapClassifyNow(
                    _In_ sai_object_id_t trap_oid,
                    _In_ const vpp_trap_entry_t &trap);

            // Reconciles the singleton provider row used by NEIGHBOR_MISS or
            // by one DHCP address family.  The candidate trap is included for
            // create/update and excluded for remove/deactivation.
            sai_status_t programSemanticTrapBinding(
                    _In_ sai_object_id_t trap_oid,
                    _In_ const vpp_trap_entry_t &trap,
                    _In_ bool include_trap);

            sai_status_t applySemanticTrapBinding(
                    _In_ sai_hostif_trap_type_t trap_type,
                    _In_ sai_object_id_t owner_oid,
                    _In_ sai_object_id_t policer_oid,
                    _In_ bool active);

            sai_object_id_t semanticTrapBindingOwner(
                    _In_ sai_hostif_trap_type_t trap_type);

            sai_status_t restoreSemanticTrapBinding(
                    _In_ sai_hostif_trap_type_t trap_type,
                    _In_ sai_object_id_t owner_oid);

        protected: // CoPP: SAI_HOSTIF_TRAP_TYPE_DHCP packet action

            // An active DHCPv4 trap makes 255.255.255.255 a local receive on
            // routed interfaces. COPY additionally floods VLAN members;
            // TRAP terminates at the member classifier.
            bool m_dhcp_trap_active = false;
            bool m_dhcp_trap_copy = false;

            // Re-derives active/COPY state from m_trap_map and applies it.
            sai_status_t vpp_update_dhcp_trap_action();

            sai_status_t vpp_set_dhcp_trap_state(
                    _In_ bool active,
                    _In_ bool copy);

        protected: // Control-plane policing: DHCPv6 packet action

            // An active DHCPv6 trap makes ff02::1:2 a local receive on routed
            // RIFs. COPY additionally floods VLAN members and installs the
            // receive on their BVI; TRAP terminates at the member classifier.
            bool m_dhcp6_trap_active = false;
            bool m_dhcp6_trap_copy = false;

            // Re-derives active/COPY state from m_trap_map and applies it.
            sai_status_t vpp_update_dhcp6_trap_action();

            sai_status_t vpp_set_dhcp6_trap_state(
                    _In_ bool active,
                    _In_ bool copy);

            // Adds or removes the ff02::1:2 route accepting on one RIF and
            // forwarding to local, in that interface's IPv6 table.
            int vpp_dhcp6_mroute(
                    _In_ const char *accept_hwif,
                    _In_ bool is_add);

            // Confirmed Accept paths by IPv6 MFIB table. The first owner also
            // installs the shared local Forward path and the last removes it.
            std::map<uint32_t, std::set<std::string>> m_dhcp6_mroute_ifaces;


        protected: // VPP

            sai_status_t createAclEntry(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeAclEntry(
                    _In_ const std::string &serializedObjectId);

            sai_status_t addRemoveAclEntrytoMap(
                    _In_ sai_object_id_t entry_id,
                    _In_ sai_object_id_t tbl_oid,
                    _In_ bool is_add);

            sai_status_t getAclTableId(
                    _In_ sai_object_id_t entry_id, sai_object_id_t *tbl_oid);

            sai_status_t AclTblConfig(
                    _In_ sai_object_id_t tbl_oid);

            sai_status_t AclTblRemove(
                    _In_ sai_object_id_t tbl_oid);

            sai_status_t commitAclDeferredMirrorCount(
                    _In_ sai_object_id_t tbl_oid,
                    _In_ uint32_t deferred_mirror_count);

            sai_status_t AclAddRemoveCheck(
                    _In_ sai_object_id_t tbl_oid);

            sai_status_t aclTableRemove(
                    _In_ const std::string &serializedObjectId);

            /**
             * @brief Retrieves ACEs and list of ordered ACE info for a given table.
             *
             * @param[in] tbl_oid The object ID of the table for which to retrieve ACEs.
             * @param[out] n_total_entries The total number of ACEs.
             * @param[out] aces Pointer to the array of ACEs.
             * @param[out] ordered_aces Ordered ACE info list.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t get_sorted_aces(
                    _In_ sai_object_id_t tbl_oid,
                    _Out_ size_t &n_total_entries,
                    _Out_ acl_tbl_entries_t *&aces,
                    _Out_ std::list<ordered_ace_list_t> &ordered_aces);

            /**
             * @brief Cleans up AclTblConfig variables.
             *
             * @param[in] aces Pointer to the ACEs to be cleaned up.
             * @param[in] ordered_aces Ordered ACE list to be cleaned up.
             * @param[in] acl Pointer to the VS ACL to be cleaned up.
             * @param[in] tunterm_acl Pointer to the VS tunnel termination ACL to be cleaned up.
             */
            void cleanup_acl_tbl_config(
                    _In_ acl_tbl_entries_t *&aces,
                    _In_ std::list<ordered_ace_list_t> &ordered_aces,
                    _In_ vpp_acl_t *&acl,
                    _In_ vpp_tunterm_acl_t *&tunterm_acl);

            /**
             * @brief Converts ACE entries into ACL and tunnel termination ACL rules.
             *
             * @param[in] aces Pointer to ACEs.
             * @param[in] ordered_aces Reference to Ordered ACE list.
             * @param[out] acl_rules Reference to list of converted ACL rules.
             * @param[out] tunterm_acl_rules Reference to list of converted tunnel termination ACL rules.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             *
             * @note If protocol is not set but port or port_range is set, creates 2 rules: one with UDP and one with TCP.
             */
            sai_status_t fill_acl_rules(
                    _In_ sai_object_id_t tbl_oid,
                    _In_ acl_tbl_entries_t *aces,
                    _In_ std::list<ordered_ace_list_t> &ordered_aces,
                    _In_ bool table_has_v4,
                    _In_ bool table_has_v6,
                    _Out_ std::list<vpp_acl_rule_t> &acl_rules,
                    _Out_ std::list<vpp_tunterm_acl_rule_t> &tunterm_acl_rules,
                    _Out_ uint32_t &deferred_mirror_count);

            /**
             * @brief Determines the IP address family/families an ACL table matches on.
             *
             * Used to give an address-less rule the correct family, since VPP
             * classifies a rule as IPv4 or IPv6 from its prefix alone.
             *
             * @param[in] tbl_oid ACL table object ID.
             * @param[out] has_v4 Set true if the table matches on IPv4 fields.
             * @param[out] has_v6 Set true if the table matches on IPv6 fields.
             */
            void acl_table_get_ip_version(
                    _In_ sai_object_id_t tbl_oid,
                    _Out_ bool &has_v4,
                    _Out_ bool &has_v6);

            /**
             * @brief Creates or replaces the provided ACL in VS.
             *
             * @param[in] acl Pointer to the VS ACL to be added or replaced.
             * @param[in] tbl_oid Object ID of the ACL table where the entry will be added or replaced.
             * @param[in] aces Pointer to the ACEs.
             * @param[in] ordered_aces Ordered ACE list.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t acl_add_replace(
                    _In_ vpp_acl_t *&acl,
                    _In_ sai_object_id_t tbl_oid,
                    _In_ acl_tbl_entries_t *aces,
                    _In_ std::list<ordered_ace_list_t> &ordered_aces);

            /**
             * @brief Reads SAI_ACL_ENTRY_ATTR_FIELD_IN_PORTS of an entry.
             *
             * @param[in] ace The ACL entry.
             * @param[in] ace_oid Object ID of the entry, needed to re-read the port list.
             * @param[out] scoped True if the entry is restricted to the ports it names,
             * false if it applies to every port the table is bound to.
             * @param[out] hwifs VPP interface names the entry is restricted to. Only
             * meaningful when scoped is true, where an empty set means the entry names
             * no port and so matches nothing.
             * @return SAI_STATUS_SUCCESS if the scope of the entry was determined. An
             * error if the port list could not be read or none of the ports it names
             * resolve to a VPP interface; the scope is unknown in that case, so the
             * caller has to fail instead of programming rules with the wrong scope.
             */
            sai_status_t acl_entry_in_ports_get(
                    _In_ const acl_tbl_entries_t *ace,
                    _In_ sai_object_id_t ace_oid,
                    _Out_ bool &scoped,
                    _Out_ std::set<std::string> &hwifs);

            /**
             * @brief Counts the total number of ACL rules and tunnel termination ACL rules, and sets is_tunterm in the ordered ACE list.
             *
             * @param[in] aces Pointer to ACEs.
             * @param[in] ordered_aces Reference to the ordered ACE list.
             * @param[out] n_entries Reference to the number of ACL entries.
             * @param[out] n_tunterm_entries Reference to the number of tunnel termination ACL entries.
             */
            void count_tunterm_acl_rules(
                    _In_ acl_tbl_entries_t *aces,
                    _In_ std::list<ordered_ace_list_t> &ordered_aces,
                    _Out_ size_t &n_entries,
                    _Out_ size_t &n_tunterm_entries);

            /**
             * @brief Deletes the hardware ports map associated with the given table object ID.
             *
             * @param[in] tbl_oid The object ID of the table whose hardware ports map is to be deleted.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t tbl_hw_ports_map_delete(
                    _In_ sai_object_id_t tbl_oid);

            /**
             * @brief Deletes a tunnel termination ACL in VS.
             *
             * @param[in] tbl_oid The object ID of the ACL table.
             * @param[in] table_delete Boolean flag indicating whether the overall ACL table is being deleted.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t tunterm_acl_delete(
                    _In_ sai_object_id_t tbl_oid,
                    _In_ bool table_delete);

            /**
             * @brief Creates or replaces the provided tunnel termination ACL in VS.
             *
             * @param[in] acl Pointer to the tunnel termination ACL.
             * @param[in] tbl_oid Object ID of the ACL table where the entry will be added or replaced.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t tunterm_acl_add_replace(
                    _In_ vpp_tunterm_acl_t *acl,
                    _In_ sai_object_id_t tbl_oid);

            /**
             * @brief Sets the redirect action for a tunnel termination ACL rule.
             *
             * @param[in] attr_id The ID of the SAI attribute to be updated.
             * @param[in] value Pointer to the SAI attribute value.
             * @param[in] rule Pointer to the tunnel termination ACL rule to be updated.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t tunterm_set_action_redirect(
                    _In_ sai_acl_entry_attr_t attr_id,
                    _In_ const sai_attribute_value_t *value,
                    _In_ vpp_tunterm_acl_rule_t *rule);

            /**
             * @brief Updates an ACE field for a tunnel termination ACL rule.
             *
             * @param[in] attr_id The ID of the SAI attribute to be updated.
             * @param[in] value Pointer to the SAI attribute value.
             * @param[in] rule Pointer to the tunnel termination ACL rule to be updated.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t tunterm_acl_rule_field_update(
                    _In_ sai_acl_entry_attr_t attr_id,
                    _In_ const sai_attribute_value_t *value,
                    _In_ vpp_tunterm_acl_rule_t *rule);

            /**
             * @brief Updates an ACE field for a regular VPP ACL rule.
             *
             * @param[in] attr_id The ID of the SAI attribute to be updated.
             * @param[in] value Pointer to the SAI attribute value.
             * @param[out] rule Pointer to the ACL rule to be updated.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t acl_rule_field_update(
                    _In_ sai_acl_entry_attr_t attr_id,
                    _In_ const sai_attribute_value_t *value,
                    _Out_ vpp_acl_rule_t *rule);

            /**
             * @brief Binds or unbinds a tunnel termination ACL table to/from an interface.
             *
             * @param[in] tbl_oid The object ID of the ACL table to be bound or unbound.
             * @param[in] is_add A boolean flag indicating whether to bind (true) or unbind (false) the ACL table.
             * @param[in] hwif_name The name of the hardware interface to which the ACL table is to be bound or from which it is to be unbound.
             * @return SAI_STATUS_SUCCESS on success, or an appropriate error code otherwise.
             */
            sai_status_t tunterm_acl_bindunbind(
                    _In_ sai_object_id_t tbl_oid,
                    _In_ bool is_add,
                    _In_ std::string hwif_name);

            sai_status_t aclTableCreate(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t emptyAclCreate(
                    _In_ sai_object_id_t tbl_oid);

            sai_status_t aclDefaultCreate();

            sai_status_t acl_rule_range_get(
                    _In_ const sai_object_list_t *range_list,
                    _Out_ sai_u32_range_t *range_limit_list,
                    _Out_ sai_acl_range_type_t *range_type_list,
                    _Out_ uint32_t *range_count);

            sai_status_t acl_range_attr_get(
                    _In_ const std::string &serializedObjectId,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list,
                    _Out_ sai_attribute_t *attr_range);

            sai_status_t removeAclGrp(
                    _In_ const std::string &serializedObjectId);

            sai_status_t setAclGrpMbr(
                    _In_ sai_object_id_t member_oid,
                    _In_ const sai_attribute_t* attr);

            sai_status_t removeAclGrpMbr(
                    _In_ const std::string &serializedObjectId);

            sai_status_t createAclGrpMbr(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t addRemoveAclGrpMbr(
                    _In_ sai_object_id_t member_id,
                    _In_ sai_object_id_t tbl_grp_oid,
                    _In_ bool is_add);

            sai_status_t getAclTableGroupId(
                    _In_ sai_object_id_t member_id,
                    _Out_ sai_object_id_t *tbl_grp_oid);

            sai_status_t addRemovePortTblGrp(
                    _In_ sai_object_id_t port_oid,
                    _In_ sai_object_id_t tbl_grp_oid,
                    _In_ bool is_add);

            sai_status_t aclBindUnbindPort(
                    _In_ sai_object_id_t port_oid,
                    _In_ sai_object_id_t tbl_grp_oid,
                    _In_ bool is_input,
                    _In_ bool is_bind);

            sai_status_t aclSetPortTableGroup(
                    _In_ sai_object_type_t object_type,
                    _In_ sai_object_id_t port_oid,
                    _In_ sai_attr_id_t attr_id,
                    _In_ sai_object_id_t group_oid,
                    _In_ bool is_input);

            sai_status_t aclBindUnbindPorts(
                    _In_ sai_object_id_t tbl_grp_oid,
                    _In_ sai_object_id_t tbl_oid,
                    _In_ bool is_bind);

            sai_status_t aclBindInterfaceTable(
                    _In_ const std::string &hwif_name,
                    _In_ sai_object_id_t tbl_oid,
                    _In_ bool is_input,
                    _In_ bool is_bind);

            sai_status_t aclApplyInterfacePolicy(
                    _In_ const std::string &hwif_name,
                    _In_ const PortAclTables &desired,
                    _In_ bool change_input = true,
                    _In_ bool change_output = true);

            sai_status_t aclReadInterfacePolicy(
                    _In_ const std::string &hwif_name);

            // Port/LAG ACLs cover the parent and its bridged children.
            // Routed sub-ports keep their own RIF policy.
            std::vector<std::string> resolveAclInterfaces(
                    _In_ sai_object_id_t port_oid) const;

            sai_status_t aclReconcileGroupPbh(
                    _In_ sai_object_id_t port_oid,
                    _In_ sai_object_id_t group_oid,
                    _In_ const std::set<sai_object_id_t> &desired);

            sai_status_t aclReconcileInterfacePbh(
                    _In_ sai_object_id_t port_oid,
                    _In_ sai_object_id_t group_oid,
                    _In_ const std::string &hwif_name,
                    _In_ const std::set<sai_object_id_t> &desired);

            sai_status_t aclRestorePbhRegularPolicy(
                    _In_ sai_object_id_t port_oid,
                    _In_ sai_object_id_t group_oid,
                    _In_ bool is_input);

            void aclRecordInterfacePolicy(
                    _In_ const std::string &hwif_name,
                    _In_ const PortAclTables &policy);

            sai_status_t aclBindInterfaceDefault(
                    _In_ const std::string &hwif_name,
                    _In_ bool is_input,
                    _In_ bool is_bind);

            sai_status_t aclInheritInterfacePolicy(
                    _In_ const std::string &parent_hwif,
                    _In_ const std::string &child_hwif);

            sai_status_t aclRemoveInterfacePolicy(
                    _In_ const std::string &hwif_name);

            sai_status_t aclRemoveInterfacePbh(
                    _In_ const std::string &hwif_name);

            // Called only after VPP has successfully deleted the interface.
            void aclForgetInterfacePolicy(
                    _In_ const std::string &hwif_name);

            /*
             * Generic port <-> ACL-table binding bookkeeping (both
             * directions), backing m_port_acl_tables. Not specific to ip2me --
             * see SwitchVppAcl.cpp.
             */
            void updatePortAclTableBinding(
                    _In_ const std::string &hwif_name,
                    _In_ sai_object_id_t tbl_oid,
                    _In_ bool is_input,
                    _In_ bool is_bind);

            std::vector<std::string> getPortsWithAclTable(
                    _In_ sai_object_id_t tbl_oid,
                    _In_ bool is_input);

            /*
             * ip2me (receive-DPO check before ACL) helpers -- see
             * SwitchVppAcl.cpp. They keep the sonic_ext ip2me feature enabled
             * on exactly the VPP interfaces that have an ingress drop ACL
             * bound, so ip2me (for-us) traffic can bypass it.
             */
            void ip2meUpdateDropTable(
                    _In_ sai_object_id_t tbl_oid,
                    _In_ bool has_deny);

            void ip2meRefreshPort(
                    _In_ const std::string &hwif_name);

            sai_status_t getAclEntryStats(
                    _In_ sai_object_id_t ace_cntr_oid,
                    _In_ uint32_t attr_count,
                    _Out_ sai_attribute_t *attr_list);

            sai_status_t samplePacketCreate(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t samplePacketRemove(
                    _In_ const std::string &serializedObjectId);

            sai_status_t samplePacketSet(
                    _In_ sai_object_id_t entry_id,
                    _In_ const sai_attribute_t *attr);

            sai_status_t sflowEnableDisable(
                    _In_ sai_object_id_t port_id,
                    _In_ bool enable);

            sai_status_t sflowSamplingRateSet(
                    _In_ uint32_t rate);

            sai_status_t sflowDropMonitoringSet(
                    _In_ bool enable);

            bool sflowIsDropMonitorTam(
                    _In_ sai_object_id_t tam_id);

            sai_object_id_t sflowDropMonitorPolicer(
                    _In_ sai_object_id_t tam_id);

            sai_status_t sflowDropPolicerApply(
                    _In_ sai_object_id_t policer);

            sai_status_t sflowDropMonitorChainSet(
                    _In_ sai_object_type_t object_type,
                    _In_ sai_attr_id_t attr_id);

            // Enum values capability provider for sFlow drop monitoring, see
            // queryAttrEnumValuesCapability().
            static bool getSflowEnumValuesCapability(
                    _In_ sai_object_type_t object_type,
                    _In_ sai_attr_id_t attr_id,
                    _Inout_ std::vector<sai_int32_t> &values);

            sai_status_t sflowHostifTrapSamplePacketCreate(
                     _In_ sai_object_id_t object_id,
                     _In_ sai_object_id_t switch_id,
                     _In_ uint32_t attr_count,
                     _In_ const sai_attribute_t *attr_list);

            sai_status_t sflowPortSamplePacketSet(
                    _In_ sai_object_id_t portId,
                    _In_ const sai_attribute_t *attr);

            sai_status_t sflowHostifTrapSamplePacketRemove(
                     _In_ const std::string &serializedObjectId);

            sai_status_t sflowHostifTableEntryCreate(
                     _In_ sai_object_id_t object_id,
                     _In_ sai_object_id_t switch_id,
                     _In_ uint32_t attr_count,
                     _In_ const sai_attribute_t *attr_list);

             sai_status_t sflowHostifTableEntryRemove(
                     _In_ const std::string &serializedObjectId);

             sai_status_t sflowInterfaceSamplingRateSet(
                     _In_ sai_object_id_t port_id,
                     _In_ uint32_t rate);

             sai_status_t sflowInterfaceDirectionSet(
                     _In_ sai_object_id_t port_id,
                     _In_ uint32_t direction);

        public: // VPP

            sai_status_t aclGetVppIndices(
                    _In_ sai_object_id_t ace_oid,
                    _Out_ uint32_t *acl_index,
                    _Out_ uint32_t *vpp_rule_base_index,
                    _Out_ uint32_t *num_rules);

            /*
             * VPP interface name of a PORT, resolving its identity when needed.
             *
             * Registry first, falling back to the hardware lane list, which is
             * also what registers the port: create_ports() makes ports with no
             * attributes at all and only later sets SAI_PORT_ATTR_HW_LANE_LIST,
             * so this is the first moment a front panel port has a derivable
             * name. That makes this the only entry point that can name a port
             * which is not in the registry yet, and the reason it takes the
             * attribute list -- during a set, the new lane list is in attr_list
             * and not yet in the object store.
             *
             * Default VLAN member removal can also need this fallback before
             * its port is registered. Paths that require an existing record
             * use VppInterfaceRegistry::resolveHwIfName().
             */
            bool vppGetHwIfNameForPort (
                    _In_ sai_object_id_t object_id,
                    _In_ uint32_t vlan_id,
                    _Out_ std::string& ifname,
                    _In_ uint32_t attr_count = 0,
                    _In_ const sai_attribute_t *attr_list = nullptr);

            const VppInterfaceRegistry& getInterfaceRegistry() const
            {
                                SWSS_LOG_ENTER();
                return m_ifaceRegistry;
            }

        public:

            virtual sai_status_t initialize_default_objects(
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list) override;

            // Set the callback to wake the FDB aging thread immediately on MAC events.
            void initFdbEventHandling(std::function<void()> fn) override;
            void deinitFdbEventHandling() override;

        protected: // VPP
            bool getPortHwifNameFromLane(
                    _In_ sai_object_id_t port_id,
                    _Out_ std::string& if_name);

            bool getPortHwifNameFromLane(
                    _In_ sai_object_id_t port_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list,
                    _Out_ std::string& if_name);

            uint32_t find_new_bond_id();

            void vppProcessEvents ();

            // Re-read the link state of every host interface's port from VPP
            // and report the ports whose cached oper status differs. Runs under
            // m_apimutex, on request only: at startup and after an event-socket
            // reconnect (VPP_INTF_LINK_RESYNC).
            void resyncPortOperStatus();

            // Re-read the state of every BFD session from VPP and report the
            // sessions whose state differs from what SONiC was last told. Runs
            // under m_apimutex, after an event-socket reconnect (VPP_BFD_RESYNC).
            void resyncBfdSessionState();

            // Whether VPP's state of a BFD session differs from what SONiC was
            // last told: the session's cached state, or DOWN if it has had no
            // state change yet. False for a session SONiC doesn't have.
            bool bfdSessionStateChanged(
                    _In_ vpp_bfd_state_notif_t& session);

            static sai_bfd_session_state_t saiBfdSessionState(
                    _In_ vpp_api_bfd_state_e state);

            // Run the startup oper-status resync if the event thread has
            // requested one (m_operResyncDue). resyncPortOperStatus() issues VPP
            // binary-API calls (interface_get_state) which allocate on VPP's
            // non-thread-safe clib heap; running them on the background event
            // thread races the command thread's clib allocations and crashes
            // (os_panic in clib_mem_heap_realloc_aligned). So the event thread
            // only flags that a resync is due, and it runs under m_apimutex.
            void serviceDeferredOperStatusResync();

            // After a request: retry the protection cleanup a request left,
            // then, when a VXLAN tunnel went while an add failed on its key,
            // install again the decap terms, next hop decaps and bridge port
            // protections that failed on one
            void serviceVxlanKeyRetry();

            void startVppEventsThread();

        private: // VPP
            void loadPortConfig();

            std::shared_ptr<PortConfigMap> m_portConfigMap;

            /*
             * Single owner of interface identity: hwif name, SONiC name, host
             * tap, PORT/LAG oid, sw_if_index and bridge domain, for every kind
             * of VPP interface.
             */
            VppInterfaceRegistry m_ifaceRegistry;

            bool m_run_vpp_events_thread = true;
            std::atomic<bool> m_operResyncDue { false };
            // A BFD state resync is pending until its session dump succeeds:
            // the FDB aging pass retries a failed one. Under m_apimutex only.
            bool m_bfdResyncDue = false;
            bool VppEventsThreadStarted = false;
            std::shared_ptr<std::thread> m_vpp_thread;

        private: // VPP
	    // m_egress_disabled_lag_member_ports is only accessed on the LAG
	    // create/set/remove path, which the VS layer serializes through a
	    // single queue, so it requires no additional locking.
	    std::set<sai_object_id_t> m_egress_disabled_lag_member_ports;

            // Sub-interfaces whose admin up VPP refused while their parent was
            // admin down. Only accessed from the SAI API thread.
            std::set<std::string> m_sub_if_admin_up_pending;

            static int currentMaxInstance;

            std::set<int> availableInstances;

            //1-4095 BD are statically allocated for VLAN by VLAN-ID. Use 4K-16K for dynamic allocation
            static const uint32_t dynamic_bd_id_base =  4*1024;
            static const uint16_t dynamic_bd_id_pool_size =  12*1024;

            BitResourcePool dynamic_bd_id_pool = BitResourcePool(dynamic_bd_id_pool_size, dynamic_bd_id_base);

            // VPP ip table ids for virtual routers created through SAI; the
            // default virtual router uses table 0. The only other tables come
            // from kernel VRF table ids (linux-cp route sync, and the fallback
            // in vpp_router_interface_set_vrf), which SONiC allocates from 1001
            // (the management VRF is 6000). The range starts far above those,
            // and the fallback refuses a kernel id inside it.
            static const uint32_t vrf_table_id_base = 0x100000;
            static const uint16_t vrf_table_id_pool_size = 16*1024;

            BitResourcePool vrf_table_id_pool = BitResourcePool(vrf_table_id_pool_size, vrf_table_id_base);

            // Snapshot of VPP L2FIB: {mac, bd_id} -> sw_if_index.
            // Kept in sync with MAC events from VPP to support flush operations
            // and de-duplication of events.
            std::map<VppFdbKey, uint32_t> m_vpp_fdb_entries;

            // MAC event queue — thread boundary between VPP and saivpp.
            //
            // Producer: VPP event thread (event socket) via staticMacEventCb()
            //   -> vl_api_l2_macs_event_t_handler (holds EVENT_LOCK, not m_apimutex)
            //   -> onVppMacEvent() pushes to queue and signals m_fdbAgingWakeEvent
            //
            // Consumer: FDB aging thread via processFdbEntriesForAging()
            //   -> woken by m_fdbAgingWakeEvent (~10ms after VPP event)
            //   -> drains queue under m_apimutex
            //   -> calls generateFdbLearnedOrMoveEvent / generateFdbAgedEvent
            //
            // Protected by m_mac_event_queue_mutex (separate from m_apimutex).
            struct VppMacEvent {
                uint8_t  mac[6];
                uint32_t sw_if_index;
                uint8_t  action; // 0=ADD(learn), 1=DELETE(age), 2=MOVE, 3=RESYNC
                bool     retry = false; // queued again after a failed L2FIB dump, behind later events
                // For a retry: the bridge domain, and its VLAN or bridge, the
                // event was taken in. sw_if_index may have left both since.
                uint32_t bd_id = 0;
                sai_object_id_t bv_id = SAI_NULL_OBJECT_ID;
            };
            std::mutex              m_mac_event_queue_mutex;
            std::queue<VppMacEvent> m_mac_event_queue;

            // Called from the VPP event thread via the vpp_set_mac_event_cb() callback.
            // Enqueues events for safe processing under m_apimutex.

            // Static trampoline registered as vpp_mac_event_cb_fn.
            // Receives the entire batch from a single l2_macs_event message.
            static void staticMacEventCb(const vpp_mac_event_t *evs, uint32_t n, void *ctx);

            // Optional callback to wake the FDB aging thread immediately when
            // MAC events are enqueued (set by Sai after starting aging thread).
            std::function<void()> m_fdbAgingWakeFn;

            bool generateFdbLearnedOrMoveEvent(const VppFdbKey &key, uint32_t sw_if_index, sai_fdb_event_t event_type);
            bool generateFdbAgedEvent(const VppFdbKey &key);

            bool findCreatedFdbEntry(const VppFdbKey &key, uint32_t sw_if_index, FdbInfo &fi);
            bool findCreatedFdbEntryInBv(const VppFdbKey &key, sai_object_id_t bv_id, FdbInfo &fi);
            // The VLAN, or .1D bridge, of a MAC in bridge domain key.bd_id on sw_if_index
            sai_object_id_t fdbBvIdOf(const VppFdbKey &key, uint32_t sw_if_index);
            bool vppMovesFdbEntry(const std::string &serializedObjectId);

            // Whether VPP's L2FIB has a MAC
            enum class L2fibLookup
            {
                ABSENT,
                PRESENT,
                FAILED,     // VPP's L2FIB couldn't be dumped
            };
            L2fibLookup lookupL2fibMac(const VppFdbKey &key, vpp_l2fib_entry_t &entry);
            bool isCurrentL2fibRow(const vpp_l2fib_entry_t &e);
            void reconcileFdbEntryWithVpp(const VppFdbKey &key, const VppMacEvent &ev);

            /*
             * EVPN remote MAC addresses: FDB entries on a tunnel bridge port,
             * which orchagent creates from the remote VTEP's type-2 routes.
             * Each is held in VPP's L2FIB on the L2 VXLAN tunnel to its
             * remote VTEP (SAI_FDB_ENTRY_ATTR_ENDPOINT_IP, or the bridge
             * port's tunnel destination) for its VLAN.
             */
            struct RemoteFdbTarget
            {
                uint32_t sw_if_index;
                uint32_t bd_id;
                bool is_static;

                bool operator==(const RemoteFdbTarget& other) const
                {
                    return sw_if_index == other.sw_if_index &&
                        bd_id == other.bd_id && is_static == other.is_static;
                }
            };

            // FDB entry -> where VPP holds it now
            std::map<std::string, RemoteFdbTarget> m_remote_fdb;

            // Where VPP should hold an FDB entry as SAI has it now; false if
            // it is not a remote MAC address, or its tunnel does not exist yet.
            bool remote_fdb_target(
                    _In_ const std::string &serializedObjectId,
                    _Out_ RemoteFdbTarget& target);

            // Bring VPP's L2FIB in line with one FDB entry: add, re-point or
            // delete it. Idempotent.
            void remote_fdb_sync(
                    _In_ const std::string &serializedObjectId);

            // Delete an FDB entry from VPP's L2FIB if it holds it as remote.
            bool remote_fdb_forget(
                    _In_ const std::string &serializedObjectId);

            // Sync every FDB entry of a VLAN, after one of its L2 tunnels is
            // created.
            void remote_fdb_resync(
                    _In_ uint16_t vlan_id);

            // Delete the remote FDB entries on an L2 tunnel that is about to
            // be removed. The SAI entries stay, and are programmed again if
            // their tunnel comes back. One whose delete fails stays cached,
            // so a later sync or delete still reaches the entry VPP keeps.
            bool remote_fdb_drop_tunnel(
                    _In_ uint32_t sw_if_index);

            /*
             * Provisioned local port and LAG FDB entries (static MACs, MC-LAG
             * peer-synced MACs with SAI_FDB_ENTRY_ATTR_ALLOW_MAC_MOVE, and
             * dynamic entries orchagent creates or moves across local and
             * peer-link bridge ports). Each is held in VPP's L2FIB on the
             * VLAN's tagged sub-interface (<hwif>.<vid>) or untagged parent
             * (<hwif>) in bridge domain <vid>.
             */
            struct LocalFdbTarget
            {
                std::string hwif_name;
                uint32_t bd_id;
                bool is_static;

                bool operator==(const LocalFdbTarget& other) const
                {
                    return hwif_name == other.hwif_name &&
                        bd_id == other.bd_id && is_static == other.is_static;
                }
            };

            // Provisioned local FDB entry -> where VPP holds it now
            std::map<std::string, LocalFdbTarget> m_local_fdb;

            // Provisioned local FDB entries waiting for their bridge port to
            // join the VLAN in VPP. A VLAN member join programs only these,
            // never a MAC VPP learned.
            std::set<std::string> m_pending_local_fdb;

            bool resolve_bridge_port_vlan_hwif(
                    _In_ sai_object_id_t br_port_id,
                    _In_ sai_object_id_t bv_id,
                    _Out_ uint16_t& vlan_id,
                    _Out_ std::string& hwif_name);

            // Where VPP should hold a local FDB entry as SAI has it now; false
            // if it is not a local one, or, with deferred set, if its bridge
            // port has no VPP member in the VLAN yet.
            bool local_fdb_target(
                    _In_ const std::string &serializedObjectId,
                    _Out_ LocalFdbTarget& target,
                    _Out_ bool *deferred = nullptr);

            void local_fdb_sync(
                    _In_ const std::string &serializedObjectId);

            bool local_fdb_forget(
                    _In_ const std::string &serializedObjectId);

            void local_fdb_resync(
                    _In_ uint16_t vlan_id);

            void local_fdb_drop_hwif(
                    _In_ const std::string &hwif_name,
                    _In_ uint32_t bd_id);

            bool vlan_id_of_bv(
                    _In_ sai_object_id_t bv_id,
                    _Out_ uint16_t& vlan_id);

            // Whether mac is the MAC of the VLAN's router interface (its BVI's).
            bool is_vlan_router_mac(
                    _In_ sai_object_id_t vlan_oid,
                    _In_ const sai_mac_t mac);

            // An attribute as SAI holds it, or null; logs nothing if absent.
            const sai_attribute_t* stored_attr(
                    _In_ sai_object_type_t object_type,
                    _In_ const std::string &serializedObjectId,
                    _In_ sai_attr_id_t attr_id);

            // Delete the tracked MAC addresses that inScope() selects from VPP's
            // L2FIB one by one, ahead of a lazy flush, except those SAI holds
            // as static; see vpp_fdbentry_flush(). Returns how many VPP deleted.
            size_t vpp_fdb_entries_delete_from_l2fib(
                    _In_ const std::string& scope,
                    _In_ const std::function<bool(const VppFdbKey&, uint32_t)>& inScope);

            // Reconcile m_vpp_fdb_entries/FDB notifications with VPP's L2FIB
            // after MAC events were lost (VPP_MAC_ACTION_RESYNC). Returns
            // false, changing nothing, if VPP's L2FIB cannot be dumped.
            bool resyncFdbWithVpp();

            void vpp_fdb_entries_invalidate_all();
            void vpp_fdb_entries_invalidate_by_bd(uint32_t bd_id);
            void vpp_fdb_entries_invalidate_by_port(sai_object_id_t port_id);

            // Track/untrack bd_id on the interface record when ports join/leave
            // bridge domains. Having a bd_id is the gate that admits an FDB
            // event: every interface has a record, so record existence alone
            // does not imply bridge domain membership.
            void swif_bdid_track(const char *hwif_name, uint32_t bd_id);
            void swif_bdid_untrack(const char *hwif_name);

            // FDB aging. VPP ages the learned MACs of each bridge domain itself
            // (mac_age, in whole minutes) and reports each aged one as a DELETE
            // MAC event, which becomes SAI_FDB_EVENT_AGED. SAI has one aging
            // time for the switch, in seconds.

            // SAI_SWITCH_ATTR_FDB_AGING_TIME as a bridge domain mac_age
            static uint8_t fdb_aging_time_to_mac_age(uint32_t aging_time);

            // Apply a new aging time to the VLAN bridge domains with a member
            sai_status_t vpp_set_fdb_aging_time(uint32_t aging_time);

            // Apply the switch's aging time to the bridge domain a VLAN member
            // joins, unless it has another member already (bd_has_member)
            void vpp_apply_fdb_aging_time(uint32_t bd_id, bool bd_has_member);

            // The bridge domains VPP has a VLAN's port or LAG member in
            std::set<uint32_t> vpp_vlan_bridge_domains();

            uint32_t switch_fdb_aging_time();

            // Whether the VLAN bridge domains with a member all have the MAC age
            // of the stored aging time. Cleared when VPP fails to set one, until
            // an aging time is set on all of them.
            bool m_fdb_mac_age_applied = true;

            std::map<std::string, std::shared_ptr<HostInterfaceInfo>> m_hostif_info_map;

            CRMTracker m_crmTracker;

            bool isIPv4Route(const std::string &serializedObjectId);
            bool isIPv4Neighbor(const std::string &serializedObjectId);

            virtual sai_status_t set_static_crm_values() override;

            // SRv6 object tracking for CRM
            constexpr static const int m_maxMySidEntries = 1000;
            uint32_t m_srv6_my_sid_count = 0;
            bool m_mpls_table_created = false;

            std::shared_ptr<RealObjectIdManager> m_realObjectIdManager;

            friend class TunnelManagerSRv6;
            friend class TunnelManagerIpIp;

            TunnelManagerSRv6 m_tunnel_mgr_srv6;
            TunnelManagerIpIp m_tunnel_mgr_ipip;

        protected: // bridge-port protection (SwitchVppBridgePortProtection.cpp)

            /*
             * A protection next hop group attached to a bridge port moves
             * traffic for that port between the port and VXLAN tunnels to the
             * group members, through the sonic-ext l2-protection node on the
             * port's VPP interface. These keep that node in step with SAI: the
             * group, its members and the committed path (PROTECTION_STATE).
             */
            virtual sai_status_t setBridgePort(
                    _In_ sai_object_id_t bridgePortId,
                    _In_ const sai_attribute_t* attr) override;

            /*
             * Program VPP for the bridge port as SAI holds it: an entry with
             * the group's tunnels, or no entry without a group. On failure the
             * held tunnels are as they were. VPP is too, unless it applied a
             * push it reported as failed, so the entry kept is marked unsynced
             * (one is kept even for a first push) and pushed again by the next
             * sync. With force, the entry is pushed even if unchanged; VPP
             * turns the node off on an interface that joins or leaves a bridge
             * domain, and a push turns it back on. A forced sync that fails
             * pushes the entry VPP has again; until one succeeds, every
             * sync is forced. A member whose tunnel needs a VXLAN key another
             * VPP tunnel holds is left out, not failed: the key's release
             * syncs again. So is one whose tunnel decapsulates into another
             * VRF or is an L2VNI's, unless its next hop is in strict, the
             * next hops the request being made brings: that fails the sync.
             */
            sai_status_t syncBridgePortProtection(
                    _In_ sai_object_id_t bridgePortId,
                    _In_ bool force = false,
                    _In_ const std::set<sai_object_id_t>& strict = {});

            sai_status_t removeBridgePortProtection(
                    _In_ sai_object_id_t bridgePortId);

            // Take what VPP may hold of the bridge port's pushes off one
            // interface: sync in its place another bridge port protected
            // there, or delete it. Fails while VPP may still hold it.
            sai_status_t dropBridgePortProtectionOn(
                    _In_ sai_object_id_t bridgePortId,
                    _In_ uint32_t sw_if_index);

            /*
             * Resync the bridge ports that have a protection entry, or only
             * those using group nhgId. Every one is synced; a failure is logged
             * and queued, and the first is returned, one a retry may clear
             * before one that waits for a SAI change. Most callers ignore it:
             * the change that triggered the resync has been made already.
             * Inside a request, a resync of every group waits for its end.
             * strict is as for syncBridgePortProtection.
             */
            sai_status_t resyncBridgePortProtections(
                    _In_ sai_object_id_t nhgId = SAI_NULL_OBJECT_ID,
                    _In_ const std::set<sai_object_id_t>& strict = {});

            /*
             * Sync a bridge port again after a failed request put back what
             * it changed. If what was put back no longer builds, as with no
             * room for its members now, while VPP may hold the refused entry,
             * a forced sync pushes the entry kept instead. A failure is
             * logged, queued and returned.
             */
            sai_status_t syncPutBackBridgePortProtection(
                    _In_ sai_object_id_t bridgePortId);

            // the same for each bridge port that has an entry of group nhgId
            void resyncPutBackBridgePortProtections(
                    _In_ sai_object_id_t nhgId);

            // Queue group nhgId (every group: SAI_NULL_OBJECT_ID) to sync
            // again after the request, unless its failure was status, which
            // only a SAI change, which syncs anyway, can clear. With always,
            // it is queued whatever the status.
            void queueBridgePortProtectionResync(
                    _In_ sai_object_id_t nhgId,
                    _In_ sai_status_t status,
                    _In_ bool always = false);

            // As above, for a bridge port whose forced sync failed with
            // status: the next sync pushes its entry even if unchanged. One
            // whose node the failure may have left off is queued whatever
            // the status.
            void queueBridgePortProtectionRepush(
                    _In_ sai_object_id_t bridgePortId,
                    _In_ sai_status_t status);

            // the next hops of group nhgId's members
            std::set<sai_object_id_t> bridgePortProtectionNexthops(
                    _In_ sai_object_id_t nhgId);

            // a next hop group of type BRIDGE_PORT
            bool isBridgePortProtectionGroup(
                    _In_ sai_object_id_t nhgId);

            /*
             * INSUFFICIENT_RESOURCES if member memberId would take a
             * BRIDGE_PORT group past the members a VPP entry can hold
             */
            sai_status_t checkBridgePortProtectionGroupSize(
                    _In_ sai_object_id_t nhgId,
                    _In_ const std::string& memberId);

            /*
             * Create a next hop group member. The bridge ports using its group
             * are resynced, and a member VPP can't take is removed again, so
             * it can't fail every later sync of the group, such as a
             * switchover. A member skipped until its VRF has an L3VNI stays.
             */
            sai_status_t createNextHopGroupMemberWithProtection(
                    _In_ const std::string& serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            /*
             * Change the next hop of a member. In a BRIDGE_PORT group the
             * bridge ports using the group follow; if they can't, the member
             * keeps its next hop and the error is returned.
             */
            sai_status_t setNextHopGroupMemberWithProtection(
                    _In_ const std::string& serializedObjectId,
                    _In_ const sai_attribute_t* attr);

            /*
             * Remove a next hop group member. The bridge ports using its
             * group follow; if VPP can't, the member is created again and
             * the error is returned, so the caller can retry. A failure that
             * waits for a SAI change, such as no room, came before any push
             * and doesn't hold the removal back.
             */
            sai_status_t removeNextHopGroupMemberWithProtection(
                    _In_ const std::string& serializedObjectId);

            /*
             * Change a tunnel's VXLAN_TUNNEL_MAC, the peer router MAC that
             * protection members through it carry as inner destination. The
             * bridge ports whose groups have such a member follow; if they
             * can't, the tunnel keeps its MAC and the error is returned.
             */
            sai_status_t setTunnelMacWithProtection(
                    _In_ const std::string& serializedObjectId,
                    _In_ const sai_attribute_t* attr);

            /*
             * The VRFs of the bridge port's traffic, each needing members of
             * its own: the virtual router of each of its VLANs' router
             * interfaces, and the default one for a VLAN with none or a port
             * in no VLAN. Fails if the default virtual router can't be got.
             */
            sai_status_t bridgePortProtectionVrfs(
                    _In_ sai_object_id_t bridgePortId,
                    _Out_ std::set<sai_object_id_t>& vrs);

            // Whether VPP has the sonic-ext l2-protection API with the feature
            // on; fails if the feature query does
            sai_status_t bridgePortProtectionSupported(
                    _Out_ bool& supported);

            /*
             * Release tunnel references. A reference whose release fails in VPP
             * is kept and retried by the next call, so its tunnel isn't leaked.
             * A release that deletes a protection decap wakes the entries that
             * left its tunnel out, unless !wake: a failed sync giving back, at
             * once, what it took frees only decaps it made itself, which no
             * other sync saw, so its own waits are not ended by them. The
             * retried references go after held, so a decap one of them shares
             * with held goes with the retried one, which wakes.
             */
            void releaseBridgePortProtectionTunnels(
                    _In_ const std::vector<std::pair<sai_object_id_t, TunnelManager::SharedEncapKey>>& held,
                    _In_ bool wake = true);

            // Whether VPP's entry on the interface may be the bridge port's:
            // not when another's push VPP took replaced it
            bool bridgePortProtectionMayBeHeld(
                    _In_ uint32_t sw_if_index,
                    _In_ sai_object_id_t bridgePortId) const;

            // Whether the bridge port's entry is only waiting to be deleted:
            // the bridge port is gone, or has no protection group
            bool bridgePortProtectionLeft(
                    _In_ sai_object_id_t bridgePortId);

            std::vector<sai_object_id_t> bridgePortProtectionsLeft();

            /*
             * VPP covers a VLAN member's sub-interface with the entry it holds
             * on the port as it joins: refuse the member, for orchagent to
             * retry, while VPP may hold an entry left there.
             */
            sai_status_t checkBridgePortProtectionLeftForVlan(
                    _In_ sai_object_id_t bridgePortId,
                    _In_ sai_object_id_t vlanId);

            /*
             * Before and after a request, outside its transaction, retry what
             * failed cleanup left, so it doesn't wait for a protection change
             * that may never come: the groups queued to sync again, the
             * entries of bridge ports that are gone (a failed create's) or
             * have no group (a failed attach's), and, with releases, failed
             * tunnel releases. Before a request, a tunnel it may take again
             * is left alone.
             */
            void retryBridgePortProtectionCleanup(
                    _In_ bool releases = true);

            // A member as pushed: the frames of one VRF go over its tunnel
            struct BridgePortProtectionMember
            {
                uint32_t tunnel_sw_if_index = 0;

                // the peer's router MAC
                std::array<uint8_t, 6> dst_mac = {};

                // the VPP IP table of the member's VRF
                uint32_t table_id = 0;

                // the VRF's router MAC
                std::array<uint8_t, 6> src_mac = {};

                bool operator==(const BridgePortProtectionMember& other) const
                {
                    return tunnel_sw_if_index == other.tunnel_sw_if_index &&
                        dst_mac == other.dst_mac &&
                        table_id == other.table_id &&
                        src_mac == other.src_mac;
                }
            };

            struct BridgePortProtection
            {
                sai_object_id_t nhg_oid = SAI_NULL_OBJECT_ID;

                uint32_t sw_if_index = ~0u;

                bool active = false;

                // per VRF, each in member creation order
                std::vector<BridgePortProtectionMember> members;

                // tunnel references taken for the members
                std::vector<std::pair<sai_object_id_t, TunnelManager::SharedEncapKey>> held;

                // false once a VPP call failed: VPP may have applied it without
                // replying, so the next sync pushes even an unchanged entry.
                // Only a sync puts it back: VPP may also hold an entry on
                // another interface, which a push to sw_if_index leaves.
                bool synced = true;

                // A forced sync failed, and so did its push of this entry:
                // VPP may have the node off on the interface, so every sync
                // is forced, and queued again whatever its failure, until a
                // push succeeds
                bool force_pending = false;

                // The keys of the tunnels that left a member out, as they
                // decapsulate into another VRF or are an L2VNI's: synced
                // again after a release takes the protection decap of one
                // away
                std::set<TunnelManager::SharedEncapKey> left_out;

                // After a sync with more members than VPP takes: the key of
                // each member's tunnel it took before it stopped, with the
                // VRF it decapsulated into. Once one decapsulates into
                // another VRF or is an L2VNI's, which a sync of another
                // bridge port or an L3 next hop can do without a SAI change
                // to the group, its member is left out, which can make room:
                // synced again then
                std::map<TunnelManager::SharedEncapKey, sai_object_id_t> no_room;
            };

            // Push entry to VPP, logging a failure; VPP's result
            int pushBridgePortProtection(
                    _In_ sai_object_id_t bridgePortId,
                    _In_ const std::string& sid,
                    _In_ const BridgePortProtection& entry);

            // A delete of sw_if_index's entry returned rc
            void bridgePortProtectionDeleted(
                    _In_ uint32_t sw_if_index,
                    _In_ int rc);

            std::map<sai_object_id_t, BridgePortProtection> m_bp_protection;

            // The bridge ports whose entry VPP may hold on each interface:
            // the one whose push VPP last took and those pushed since without
            // success, until a delete there succeeds
            std::map<uint32_t, std::set<sai_object_id_t>> m_bp_protection_holders;

            // tunnel references whose release failed, to retry
            std::vector<std::pair<sai_object_id_t, TunnelManager::SharedEncapKey>> m_bp_protection_unreleased;

            // groups to sync again after a request: those whose sync failed,
            // or, as SAI_NULL_OBJECT_ID, every group, for a resync a request
            // left for its end
            std::set<sai_object_id_t> m_bp_protection_resync_pending;

            // releases wait in m_bp_protection_unreleased, for after a request
            bool m_bp_protection_defer_releases = false;

            // the keys of the tunnels whose protection decap a release took
            // away, other than a failed sync's own: the entries that left a
            // member out for one sync again after the request
            std::set<TunnelManager::SharedEncapKey> m_bp_protection_decaps_freed;

        protected: // switch capability related
            virtual sai_status_t set_acl_capabilities() override;

            virtual sai_status_t queryNextHopGroupTypeCapability(
                _Inout_ sai_s32_list_t *enum_values_capability) override;

            virtual sai_status_t queryHashNativeHashFieldListCapability(
                _Inout_ sai_s32_list_t *enum_values_capability) override;

            virtual sai_status_t querySwitchHashAlgorithmCapability(
                _Inout_ sai_s32_list_t *enum_values_capability) override;

        private: // VPP mirror
            uint32_t m_mirror_session_count = 0;

            // Names the greN interface. An instance only goes back to the pool once
            // VPP has confirmed the tunnel is gone: re-adding greN while VPP still
            // tears down the old one corrupts its interface-name hash.
            static const uint32_t gre_instance_base = 0;

            BitResourcePool m_gre_instance_pool = BitResourcePool((uint16_t)m_maxMirrorSessions, gre_instance_base);

            // Reserved VPP FIB ids for the ERSPAN outer lookup, kept clear of the Linux
            // routing table ids SONiC derives its VRF ids from so they cannot alias.
            static const uint32_t mirror_outer_fib_base = 0x7f000000;

            BitResourcePool m_mirror_outer_fib_pool = BitResourcePool((uint16_t)m_maxMirrorSessions, mirror_outer_fib_base);

            struct MirrorSessionInfo {
                uint32_t sw_if_index;
                bool is_erspan;
                vpp_ip_addr_t src_ip;
                vpp_ip_addr_t dst_ip;
                uint32_t gre_instance; // GRE tunnel instance for erspan
                uint16_t gre_protocol; // ethertype stamped by the mirror-encap-fixup node
                uint8_t ttl;           // exact outer TTL stamped by the fixup node

                // FIB this session alone owns, used as the GRE tunnel's outer table so
                // the collector host route can never collide with an orchagent route or
                // with another session pointing at the same collector.
                uint32_t outer_fib_id;

                // Pin state for the single monitor port MirrorOrch resolved, applied
                // as a /32 host route so the encap does not follow mirror-dst ECMP.
                bool monitor_pinned;          // true once a monitor pin is installed
                sai_object_id_t monitor_port; // current SAI MONITOR_PORT oid
                std::string monitor_hwif;     // VPP hwif of the pinned monitor port
                sai_mac_t monitor_mac;        // current DST_MAC (nexthop L2 address)
                sai_ip_address_t monitor_nh;  // resolved nexthop IP the /32 pin routes via
            };

            std::map<sai_object_id_t, MirrorSessionInfo> m_mirror_sessions;

            // port oid -> (neighbor ip -> neighbor mac), maintained from SAI neighbor
            // create/remove; resolves the monitor port's nexthop from DST_MAC.
            std::map<sai_object_id_t, std::map<std::string, std::string>> m_port_neighbor_mac;

            struct PortMirrorBinding {
                sai_object_id_t session_oid;
                bool rx;
                bool tx;
                uint32_t dst_sw_if_idx;
            };

            // port id to PortMirrorBinding
            std::map<sai_object_id_t, PortMirrorBinding> m_port_mirror_bindings;

        protected:

            sai_status_t createMirrorSession(
                    _In_ sai_object_id_t object_id,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list);

            sai_status_t removeMirrorSession(
                    _In_ sai_object_id_t object_id);

            // Deletes the session's GRE tunnel, releasing its instance only on success.
            int removeGreMirrorTunnel(
                    _In_ MirrorSessionInfo &info);

            sai_status_t setMirrorSession(
                    _In_ sai_object_id_t object_id,
                    _In_ const sai_attribute_t *attr);

            // Resolves the monitor port's nexthop IP from (monitor_port, DST_MAC).
            bool resolveMonitorNexthop(
                    _In_ sai_object_id_t monitor_port,
                    _In_ const sai_mac_t mac,
                    _Out_ sai_ip_address_t &nexthop);

            // (Re)computes and installs the monitor pin, tearing down any previous one.
            sai_status_t applyErspanMonitor(
                    _In_ MirrorSessionInfo &info,
                    _In_ sai_object_id_t monitor_port,
                    _In_ const sai_mac_t mac);

            // Writes the collector host route into the session's own outer FIB: via the
            // pinned monitor nexthop when resolved, otherwise a deaggregation path that
            // defers the lookup to the main FIB.
            sai_status_t programErspanOuterRoute(
                    _In_ MirrorSessionInfo &info,
                    _In_ bool is_add);

            // Reserves and creates the session's private outer FIB.
            sai_status_t createErspanOuterFib(
                    _In_ MirrorSessionInfo &info);

            // Removes the collector route and releases the session's outer FIB.
            void destroyErspanOuterFib(
                    _In_ MirrorSessionInfo &info);

            sai_status_t bindMirrorPort(
                    _In_ sai_object_id_t portId,
                    _In_ const sai_attribute_t* attr);
        private:

            // A failed list replacement can commit one direction. Do not use
            // an unverified opposite-direction snapshot until readback succeeds.
            std::set<std::string> m_acl_interface_state_unknown;
            // Successful PBH attachments, per owner and interface (including
            // bridged VLAN children), are independent of regular ACL lists.
            // Retain rejected/partial updates here until cleanup succeeds.
            std::map<std::pair<sai_object_id_t, sai_object_id_t>,
                std::map<std::string, std::set<sai_object_id_t>>> m_acl_group_pbh_tables;
            // PBH-only groups leave independently installed regular policy
            // intact. Retain its rollback intent if restoration also fails.
            std::map<std::tuple<sai_object_id_t, sai_object_id_t, bool>,
                std::map<std::string, PortAclTables>> m_acl_pbh_regular_restore;

        private: // VPP NAT

            friend class SwitchVppNat;

            SwitchVppNat m_nat;
    };
}
