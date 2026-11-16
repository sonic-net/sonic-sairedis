#include "MockVppXlate.h"
#include "vpp/vppxlate/SaiVppXlate.h"
#include "EventPayloadNotification.h"
#include "SwitchConfigContainer.h"
#include "meta/sai_serialize.h"
#include "saivs.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace saivs;

/*
 * The FDB tests: MAC events from VPP, their resync, and FDB aging.
 *
 * SwitchVppFdbTest is a switch with VLAN 100 and two ports, each with a
 * bridge port, which are not VLAN members yet. The unit tests are built with
 * access control checking disabled, so the fixtures reach the protected and
 * private SwitchVpp members directly.
 */
class SwitchVppFdbTest : public ::testing::Test
{
    protected:

        void SetUp() override
        {
            vppMock().reset();
            auto sc = std::make_shared<SwitchConfig>(0, "");

            sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
            sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
            sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
            sc->m_useTapDevice = false;
            sc->m_profileMap[SAI_KEY_VS_PORT_CONFIG_FILE] = "/dev/null";
            sc->m_laneMap = LaneMap::getDefaultLaneMap(0);
            sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

            auto scc = std::make_shared<SwitchConfigContainer>();

            scc->insert(sc);

            m_mgr = std::make_shared<RealObjectIdManager>(0, scc);
            m_sw = std::make_shared<TestableSwitchVpp>(m_switchId, m_mgr, sc);

            sc->m_useTapDevice = true;

            m_vlan = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId);

            sai_attribute_t vattr;

            vattr.id = SAI_VLAN_ATTR_VLAN_ID;
            vattr.value.u16 = VLAN_ID;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_VLAN, sai_serialize_object_id(m_vlan), m_switchId, 1, &vattr));

            addPort(PORT_HWIF, "Ethernet4", m_port, m_bridgePort);
            addPort(OTHER_PORT_HWIF, "Ethernet40", m_otherPort, m_otherBridgePort);

            vppMock().calls.clear();
            vppMock().adminUp.clear();
            vppMock().interfaces.clear();
        }

        void TearDown() override
        {
            m_sw->m_switchConfig->m_useTapDevice = false;
            m_sw.reset();
        }

        void addPort(
                const std::string& hwif,
                const std::string& osif,
                sai_object_id_t& port,
                sai_object_id_t& bridgePort)
        {
            SWSS_LOG_ENTER();

            port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);

            sai_attribute_t pattr;

            pattr.id = SAI_PORT_ATTR_ADMIN_STATE;
            pattr.value.booldata = false;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port), m_switchId, 1, &pattr));

            // what resolving the port by its lanes records
            ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(hwif, osif, port));

            bridgePort = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

            sai_attribute_t battrs[2];

            battrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            battrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
            battrs[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
            battrs[1].value.oid = port;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bridgePort), m_switchId, 2, battrs));
        }

        // orchagent adds the port to VLAN 100 as a tagged member
        sai_object_id_t addTaggedMember(
                sai_object_id_t bridgePort)
        {
            SWSS_LOG_ENTER();

            return addTaggedMember(bridgePort, m_vlan);
        }

        sai_object_id_t addTaggedMember(
                sai_object_id_t bridgePort,
                sai_object_id_t vlan)
        {
            SWSS_LOG_ENTER();

            auto member = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN_MEMBER, m_switchId);

            sai_attribute_t attrs[3];

            attrs[0].id = SAI_VLAN_MEMBER_ATTR_VLAN_ID;
            attrs[0].value.oid = vlan;
            attrs[1].id = SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID;
            attrs[1].value.oid = bridgePort;
            attrs[2].id = SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE;
            attrs[2].value.s32 = SAI_VLAN_TAGGING_MODE_TAGGED;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->createVlanMember(member, m_switchId, 3, attrs));

            return member;
        }

        static constexpr uint16_t VLAN_ID = 100;
        static constexpr const char *PORT_HWIF = "bobm1";
        static constexpr const char *OTHER_PORT_HWIF = "bobm10";
        static constexpr const char *MEMBER_HWIF = "bobm1.100";

        const sai_object_id_t m_switchId = 0x2100000000;

        std::shared_ptr<RealObjectIdManager> m_mgr;

        std::shared_ptr<SwitchVpp> m_sw;

        sai_object_id_t m_vlan = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_port = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_bridgePort = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_otherPort = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_otherBridgePort = SAI_NULL_OBJECT_ID;
};

constexpr uint16_t SwitchVppFdbTest::VLAN_ID;
constexpr const char *SwitchVppFdbTest::PORT_HWIF;
constexpr const char *SwitchVppFdbTest::OTHER_PORT_HWIF;
constexpr const char *SwitchVppFdbTest::MEMBER_HWIF;

TEST(SwitchVpp, fdbResyncRetriesFailedL2fibDump)
{
    vppMock().reset();

    auto sc = std::make_shared<SwitchConfig>(0, "");

    sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
    sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
    sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
    sc->m_useTapDevice = false;
    sc->m_laneMap = LaneMap::getDefaultLaneMap();
    sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

    auto scc = std::make_shared<SwitchConfigContainer>();
    scc->insert(sc);

    auto ridmgr = std::make_shared<RealObjectIdManager>(0, scc);
    auto swid = ridmgr->allocateNewSwitchObjectId("");

    SwitchVpp sw(swid, ridmgr, sc);

    // FDB notifications go to the switch's FDB event callback
    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_FDB_EVENT_NOTIFY;
    attr.value.ptr = reinterpret_cast<void *>(0x1);

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_SWITCH,
                sai_serialize_object_id(swid), swid, 1, &attr));

    // A MAC learned from VPP, whose DELETE VPP sent while the event socket was down
    SwitchVpp::VppFdbKey key = {{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, 1000};

    FdbInfo fi;
    fi.m_fdbEntry.switch_id = swid;
    fi.m_fdbEntry.bv_id = ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, swid);
    memcpy(fi.m_fdbEntry.mac_address, key.mac, sizeof(sai_mac_t));
    fi.setVlanId(static_cast<sai_vlan_id_t>(key.bd_id));
    fi.setPortId(ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, swid));
    fi.setBridgePortId(ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, swid));

    sai_attribute_t attrs[2];
    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_DYNAMIC;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attrs[1].value.oid = fi.getBridgePortId();

    auto fdbId = sai_serialize_fdb_entry(fi.getFdbEntry());
    auto &fdbs = sw.m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY);

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_FDB_ENTRY, fdbId, swid, 2, attrs));
    sw.m_fdb_info_set.insert(fi);
    sw.m_vpp_fdb_entries[key] = 5;

    // The event socket reconnected
    sw.m_mac_event_queue.push({{0}, ~0u, VPP_MAC_ACTION_RESYNC});

    // The L2FIB dump fails: nothing changes and the resync stays pending
    vppMock().l2fibDumpResult = -1;

    sw.processFdbEntriesForAging();

    EXPECT_EQ(1u, vppMock().l2fibDumpCalls);
    EXPECT_EQ(1u, sw.m_vpp_fdb_entries.count(key));
    EXPECT_EQ(1u, sw.m_fdb_info_set.size());
    EXPECT_EQ(1u, fdbs.count(fdbId));
    EXPECT_EQ(0u, sc->m_eventQueue->size());
    ASSERT_EQ(1u, sw.m_mac_event_queue.size());
    EXPECT_EQ(static_cast<uint8_t>(VPP_MAC_ACTION_RESYNC), sw.m_mac_event_queue.front().action);

    // The next aging pass dumps the L2FIB, which no longer has the MAC: it is aged out
    vppMock().l2fibDumpResult = 0;

    sw.processFdbEntriesForAging();

    EXPECT_EQ(2u, vppMock().l2fibDumpCalls);
    EXPECT_TRUE(sw.m_mac_event_queue.empty());
    EXPECT_TRUE(sw.m_vpp_fdb_entries.empty());
    EXPECT_TRUE(sw.m_fdb_info_set.empty());
    EXPECT_TRUE(fdbs.empty());

    ASSERT_EQ(1u, sc->m_eventQueue->size());

    auto event = sc->m_eventQueue->dequeue();

    ASSERT_EQ(EVENT_TYPE_NOTIFICATION, event->getType());

    auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();

    EXPECT_EQ(SAI_SWITCH_NOTIFICATION_TYPE_FDB_EVENT, ntf->getNotificationType());
    EXPECT_NE(std::string::npos, ntf->getSerializedNotification().find("SAI_FDB_EVENT_AGED"));
    EXPECT_NE(std::string::npos, ntf->getSerializedNotification().find("02:11:22:33:44:55"));
}

TEST(SwitchVpp, fdbResyncSkipsL2fibRowsFromAnEarlierBd)
{
    vppMock().reset();

    auto sc = std::make_shared<SwitchConfig>(0, "");

    sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
    sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
    sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
    sc->m_useTapDevice = false;
    sc->m_laneMap = LaneMap::getDefaultLaneMap();
    sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

    auto scc = std::make_shared<SwitchConfigContainer>();
    scc->insert(sc);

    auto ridmgr = std::make_shared<RealObjectIdManager>(0, scc);
    auto swid = ridmgr->allocateNewSwitchObjectId("");

    SwitchVpp sw(swid, ridmgr, sc);

    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_FDB_EVENT_NOTIFY;
    attr.value.ptr = reinterpret_cast<void *>(0x1);

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_SWITCH,
                sai_serialize_object_id(swid), swid, 1, &attr));

    // A port that has just moved from VLAN 100 to VLAN 200
    auto port = ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, swid);

    ASSERT_NE(nullptr, sw.m_ifaceRegistry.addPhysicalPort("bobm1", "Ethernet4", port));
    ASSERT_TRUE(sw.m_ifaceRegistry.bindSwIfIndex("bobm1", 5));
    ASSERT_TRUE(sw.m_ifaceRegistry.setBdId("bobm1", 200));

    // A MAC learned on it in VLAN 200, whose DELETE VPP sent while the event socket was down
    SwitchVpp::VppFdbKey key = {{0x02, 0x11, 0x22, 0x33, 0x44, 0x55}, 200};

    FdbInfo fi;
    fi.m_fdbEntry.switch_id = swid;
    fi.m_fdbEntry.bv_id = ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, swid);
    memcpy(fi.m_fdbEntry.mac_address, key.mac, sizeof(sai_mac_t));
    fi.setVlanId(static_cast<sai_vlan_id_t>(key.bd_id));
    fi.setPortId(port);
    fi.setBridgePortId(ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, swid));

    sai_attribute_t attrs[2];
    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_DYNAMIC;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attrs[1].value.oid = fi.getBridgePortId();

    auto fdbId = sai_serialize_fdb_entry(fi.getFdbEntry());
    auto &fdbs = sw.m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY);

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_FDB_ENTRY, fdbId, swid, 2, attrs));
    sw.m_fdb_info_set.insert(fi);
    sw.m_vpp_fdb_entries[key] = 5;

    // VPP's only row for the MAC is from VLAN 100: flushed when the port left
    // that VLAN, and not yet deleted by VPP's aging scan
    vpp_l2fib_entry_t row = {};
    memcpy(row.mac, key.mac, sizeof(row.mac));
    row.bd_id = 100;
    row.sw_if_index = 5;

    vppMock().l2fib = {row};

    // The event socket reconnected: that row does not keep the MAC in VLAN 200
    sw.m_mac_event_queue.push({{0}, ~0u, VPP_MAC_ACTION_RESYNC});
    sw.processFdbEntriesForAging();

    EXPECT_EQ(1u, vppMock().l2fibDumpCalls);
    EXPECT_TRUE(sw.m_mac_event_queue.empty());
    EXPECT_TRUE(sw.m_vpp_fdb_entries.empty());
    EXPECT_TRUE(sw.m_fdb_info_set.empty());
    EXPECT_TRUE(fdbs.empty());

    ASSERT_EQ(1u, sc->m_eventQueue->size());

    auto event = sc->m_eventQueue->dequeue();

    ASSERT_EQ(EVENT_TYPE_NOTIFICATION, event->getType());

    auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();

    EXPECT_EQ(SAI_SWITCH_NOTIFICATION_TYPE_FDB_EVENT, ntf->getNotificationType());
    EXPECT_NE(std::string::npos, ntf->getSerializedNotification().find("SAI_FDB_EVENT_AGED"));
    EXPECT_NE(std::string::npos, ntf->getSerializedNotification().find("02:11:22:33:44:55"));
}

/*
 * VPP ages the MAC addresses each bridge domain has learned, in whole minutes
 * (mac_age, 0: never), and reports each aged one as a DELETE MAC event. SAI's
 * FDB aging time is in seconds, for the whole switch.
 */
TEST(SwitchVpp, fdbAgingTimeRoundsUpToWholeMinutes)
{
    EXPECT_EQ(0, SwitchVpp::fdb_aging_time_to_mac_age(0));
    EXPECT_EQ(1, SwitchVpp::fdb_aging_time_to_mac_age(1));
    EXPECT_EQ(1, SwitchVpp::fdb_aging_time_to_mac_age(60));
    EXPECT_EQ(2, SwitchVpp::fdb_aging_time_to_mac_age(61));
    EXPECT_EQ(10, SwitchVpp::fdb_aging_time_to_mac_age(600));
    EXPECT_EQ(255, SwitchVpp::fdb_aging_time_to_mac_age(255 * 60));
    EXPECT_EQ(255, SwitchVpp::fdb_aging_time_to_mac_age(255 * 60 + 1));
    EXPECT_EQ(255, SwitchVpp::fdb_aging_time_to_mac_age(UINT32_MAX));
}

/*
 * The fixture's switch, VLAN 100 and ports, with the switch object orchagent
 * sets SAI_SWITCH_ATTR_FDB_AGING_TIME on.
 */
class SwitchVppFdbAging : public SwitchVppFdbTest
{
    protected:

        void SetUp() override
        {
            SwitchVppFdbTest::SetUp();

            // vslib's default
            sai_attribute_t attr;

            attr.id = SAI_SWITCH_ATTR_FDB_AGING_TIME;
            attr.value.u32 = 0;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), m_switchId, 1, &attr));
        }

        // orchagent sets SAI_SWITCH_ATTR_FDB_AGING_TIME
        sai_status_t setAgingTime(
                uint32_t aging_time)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_SWITCH_ATTR_FDB_AGING_TIME;
            attr.value.u32 = aging_time;

            return m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &attr);
        }

        uint32_t agingTime()
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_SWITCH_ATTR_FDB_AGING_TIME;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_SWITCH, m_switchId, 1, &attr));

            return attr.value.u32;
        }

        // the mac_age values set on bridge domain bd_id, in order
        std::vector<uint32_t> macAges(
                uint32_t bd_id)
        {
            SWSS_LOG_ENTER();

            std::vector<uint32_t> ages;

            for (auto& call: vppMock().callsTo("vpp_bridge_domain_set_mac_age", std::to_string(bd_id)))
            {
                ages.push_back(call.sub_id);
            }

            return ages;
        }

        // the mac_age VPP has on bridge domain bd_id
        uint32_t macAge(
                uint32_t bd_id)
        {
            SWSS_LOG_ENTER();

            auto bd = vppMock().bdMacAges.find(bd_id);

            return bd == vppMock().bdMacAges.end() ? 0 : bd->second;
        }

        // orchagent creates another VLAN
        sai_object_id_t addVlan(
                uint16_t vlan_id)
        {
            SWSS_LOG_ENTER();

            auto vlan = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId);

            sai_attribute_t attr;

            attr.id = SAI_VLAN_ATTR_VLAN_ID;
            attr.value.u16 = vlan_id;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_VLAN, sai_serialize_object_id(vlan), m_switchId, 1, &attr));

            return vlan;
        }

        // VLAN 300, with a member on the other port, and VLAN 100 with one on
        // the first port: bridge domains 300 and 100
        void addTwoVlans()
        {
            SWSS_LOG_ENTER();

            addTaggedMember(m_bridgePort);
            addTaggedMember(m_otherBridgePort, addVlan(OTHER_VLAN_ID));
        }

        // orchagent creates VLAN 100's router interface: its bridge virtual
        // interface joins bridge domain 100, which VPP creates if no member did
        void addVlanRouterInterface()
        {
            SWSS_LOG_ENTER();

            auto vrf = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);

            sai_attribute_t attr{};

            attr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;
            attr.value.oid = vrf;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->set_internal(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &attr));

            sai_attribute_t attrs[3]{};

            attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;
            attrs[0].value.oid = m_vlan;
            attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
            attrs[1].value.oid = vrf;
            attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;

            SwitchVpp::RifCreateState state;

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->vpp_create_bvi_interface(3, attrs, state));
            ASSERT_EQ(std::set<std::string>({"bvi100"}), vppMock().bdMembers[VLAN_ID]);
        }

        static constexpr uint16_t OTHER_VLAN_ID = 300;
};

constexpr uint16_t SwitchVppFdbAging::OTHER_VLAN_ID;

TEST_F(SwitchVppFdbAging, AgingTimeAppliesToTheBridgeDomainsOfVlansWithMembers)
{
    // Members join bridge domain 100 with the switch's aging time, 0: no aging
    addTaggedMember(m_bridgePort);
    addTaggedMember(m_otherBridgePort);

    EXPECT_EQ(0u, macAge(VLAN_ID));

    vppMock().calls.clear();

    // Once per bridge domain, however many members it has
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    EXPECT_EQ(std::vector<uint32_t>({10}), macAges(VLAN_ID));
    EXPECT_EQ(600u, agingTime());

    // An aging time with the same MAC age changes nothing in VPP
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(590));

    EXPECT_EQ(std::vector<uint32_t>({10}), macAges(VLAN_ID));
    EXPECT_EQ(590u, agingTime());

    // 0 turns aging off
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(0));

    EXPECT_EQ(std::vector<uint32_t>({10, 0}), macAges(VLAN_ID));
    EXPECT_EQ(0u, agingTime());
}

TEST_F(SwitchVppFdbAging, BridgeDomainCreatedAfterTheAgingTimeIsSetAges)
{
    // No VLAN has a member yet, so VPP has no bridge domain to set
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(90));

    EXPECT_TRUE(vppMock().callsTo("vpp_bridge_domain_set_mac_age", std::to_string(VLAN_ID)).empty());

    // The first member makes VPP create bridge domain 100, which then ages
    addTaggedMember(m_bridgePort);

    EXPECT_EQ(std::vector<uint32_t>({2}), macAges(VLAN_ID));
}

/*
 * VPP keeps the bridge domain of a VLAN with a router interface when the
 * VLAN's last member leaves, as the VLAN's bridge virtual interface is still
 * in it, and the bridge domain keeps its MAC age. An aging time set while the
 * VLAN has no member doesn't reach it: the next member sets it, also when it
 * turns aging off.
 */
TEST_F(SwitchVppFdbAging, BridgeDomainKeptForItsBviGetsTheAgingTimeWhenAMemberJoins)
{
    addVlanRouterInterface();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    auto member = addTaggedMember(m_bridgePort);

    EXPECT_EQ(10u, macAge(VLAN_ID));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->removeVlanMember(member));
    ASSERT_EQ(std::set<std::string>({"bvi100"}), vppMock().bdMembers[VLAN_ID]);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(0));

    EXPECT_EQ(10u, macAge(VLAN_ID));

    addTaggedMember(m_bridgePort);

    EXPECT_EQ(0u, macAge(VLAN_ID));
}

/*
 * VPP creates the bridge domain of a VLAN for its router interface's bridge
 * virtual interface if no member did. That interface is no member: the first
 * member sets the switch's aging time, set before the router interface was
 * created.
 */
TEST_F(SwitchVppFdbAging, FirstMemberOfAVlanWithARouterInterfaceSetsTheAgingTime)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    addVlanRouterInterface();

    EXPECT_EQ(0u, macAge(VLAN_ID));

    addTaggedMember(m_bridgePort);

    EXPECT_EQ(10u, macAge(VLAN_ID));
}

/*
 * VPP fails to set the MAC age of one of two bridge domains: the set fails,
 * the aging time is not stored, and setting it again sets both.
 */
TEST_F(SwitchVppFdbAging, AgingTimeVppFailsToSetIsNotStored)
{
    addTwoVlans();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    vppMock().macAgeFailures.insert(OTHER_VLAN_ID);

    EXPECT_EQ(SAI_STATUS_FAILURE, setAgingTime(0));

    EXPECT_EQ(600u, agingTime());
    EXPECT_EQ(0u, macAge(VLAN_ID));
    EXPECT_EQ(10u, macAge(OTHER_VLAN_ID));

    vppMock().macAgeFailures.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, setAgingTime(0));

    EXPECT_EQ(0u, agingTime());
    EXPECT_EQ(0u, macAge(VLAN_ID));
    EXPECT_EQ(0u, macAge(OTHER_VLAN_ID));
}

/*
 * After a failed set, a bridge domain may not have the stored aging time
 * anymore: setting the stored aging time again sets it on every bridge domain.
 */
TEST_F(SwitchVppFdbAging, StoredAgingTimeIsSetAgainAfterAFailure)
{
    addTwoVlans();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    vppMock().macAgeFailures.insert(OTHER_VLAN_ID);

    ASSERT_EQ(SAI_STATUS_FAILURE, setAgingTime(0));
    ASSERT_EQ(0u, macAge(VLAN_ID));

    vppMock().macAgeFailures.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    EXPECT_EQ(600u, agingTime());
    EXPECT_EQ(10u, macAge(VLAN_ID));
    EXPECT_EQ(10u, macAge(OTHER_VLAN_ID));
}

/*
 * VPP fails to set the MAC age of the bridge domain a member joins: the
 * member still comes up, and the next aging time set reaches the bridge
 * domain, even one with the same MAC age.
 */
TEST_F(SwitchVppFdbAging, BridgeDomainVppFailsToSetForAMemberGetsTheNextAgingTime)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    vppMock().macAgeFailures.insert(VLAN_ID);

    addTaggedMember(m_bridgePort);

    EXPECT_EQ(std::set<std::string>({MEMBER_HWIF}), vppMock().bdMembers[VLAN_ID]);
    EXPECT_EQ(0u, macAge(VLAN_ID));

    vppMock().macAgeFailures.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    EXPECT_EQ(10u, macAge(VLAN_ID));
}

/*
 * The bridge domain of a VLAN with a member has the switch's MAC age: a
 * config reload adds every server port to the VLAN, and only the first one
 * sets it.
 */
TEST_F(SwitchVppFdbAging, MemberJoiningABridgeDomainWithAMemberSetsNothing)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    addTaggedMember(m_bridgePort);
    addTaggedMember(m_otherBridgePort);

    EXPECT_EQ(std::vector<uint32_t>({10}), macAges(VLAN_ID));
}

/*
 * After VPP failed to set a MAC age, a bridge domain with a member may not
 * have the stored aging time: a member joining it sets it.
 */
TEST_F(SwitchVppFdbAging, MemberJoiningAfterAFailureSetsTheStoredAgingTime)
{
    addTwoVlans();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    // Turning aging off fails on bridge domain 300 only: 600 s stays stored
    vppMock().macAgeFailures.insert(OTHER_VLAN_ID);

    ASSERT_EQ(SAI_STATUS_FAILURE, setAgingTime(0));
    ASSERT_EQ(0u, macAge(VLAN_ID));

    // The other port joins VLAN 100 too
    addTaggedMember(m_otherBridgePort);

    EXPECT_EQ(10u, macAge(VLAN_ID));
}

/*
 * Creating the switch, vslib makes the bridge ports members of the default
 * VLAN, VLAN 1, only as SAI objects: SwitchStateBase::create_vlan_members()
 * doesn't go through SwitchVpp, so VPP has no bridge domain 1, and rejects a
 * MAC age for it. orchagent removes these members, but syncd's cold replay
 * restores the switch attributes before that.
 */
TEST_F(SwitchVppFdbAging, AgingTimeIgnoresDefaultVlanMembersVppDoesNotHave)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_default_vlan());

    m_sw->m_bridge_port_list_port_based = {m_bridgePort, m_otherBridgePort};

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_vlan_members());
    ASSERT_EQ(2u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_VLAN_MEMBER).size());
    ASSERT_TRUE(vppMock().bdMembers.empty());

    EXPECT_EQ(SAI_STATUS_SUCCESS, setAgingTime(600));

    EXPECT_EQ(600u, agingTime());
    EXPECT_TRUE(vppMock().callsTo("vpp_bridge_domain_set_mac_age", "1").empty());

    // A member orchagent creates reaches VPP, and its bridge domain ages
    addTaggedMember(m_bridgePort);

    EXPECT_EQ(10u, macAge(VLAN_ID));
}

/*
 * VPP never ages an FDB entry orchagent creates, as it adds it over its API,
 * until traffic from the MAC on another port moves it: VPP then reports the
 * move, and ages the entry like a learned MAC.
 */
class SwitchVppFdbAgingCreatedEntry : public SwitchVppFdbAging
{
    protected:

        void SetUp() override
        {
            SwitchVppFdbAging::SetUp();

            sai_attribute_t attr;

            attr.id = SAI_SWITCH_ATTR_FDB_EVENT_NOTIFY;
            attr.value.ptr = reinterpret_cast<void *>(0x1);

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->set_internal(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &attr));

            // Both ports are untagged members of VLAN 100, in bridge domain 100
            addUntaggedMember(PORT_HWIF, PORT_SW_IF_INDEX, m_port);
            addUntaggedMember(OTHER_PORT_HWIF, OTHER_PORT_SW_IF_INDEX, m_otherPort);

            createEntry();
        }

        // orchagent creates its dynamic FDB entry, on the first port
        void createEntry()
        {
            SWSS_LOG_ENTER();

            sai_fdb_entry_t fdb_entry = {};

            fdb_entry.switch_id = m_switchId;
            fdb_entry.bv_id = m_vlan;
            memcpy(fdb_entry.mac_address, MAC, sizeof(sai_mac_t));

            m_fdbId = sai_serialize_fdb_entry(fdb_entry);

            sai_attribute_t attrs[2];

            attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
            attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_DYNAMIC;
            attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
            attrs[1].value.oid = m_bridgePort;

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId, m_switchId, 2, attrs));
            ASSERT_FALSE(vppMock().callsTo("l2fib_add_del", std::string(PORT_HWIF) + " " + MAC_STR).empty());
        }

        void addUntaggedMember(
                const char *hwif,
                uint32_t sw_if_index,
                sai_object_id_t port)
        {
            SWSS_LOG_ENTER();

            ASSERT_TRUE(m_sw->m_ifaceRegistry.bindSwIfIndex(hwif, sw_if_index));
            ASSERT_TRUE(m_sw->m_ifaceRegistry.setBdId(hwif, VLAN_ID));

            sai_attribute_t attr;

            attr.id = SAI_PORT_ATTR_PORT_VLAN_ID;
            attr.value.u16 = VLAN_ID;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->set_internal(SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port), &attr));
        }

        // VPP reports the MAC, or another one, on sw_if_index
        void queueMacEvent(
                uint8_t action,
                uint32_t sw_if_index,
                const uint8_t *mac = MAC)
        {
            SWSS_LOG_ENTER();

            SwitchVpp::VppMacEvent ev = {};

            memcpy(ev.mac, mac, sizeof(ev.mac));
            ev.sw_if_index = sw_if_index;
            ev.action = action;

            m_sw->m_mac_event_queue.push(ev);
        }

        // VPP reports the MAC, or another one, on sw_if_index, and saivpp's aging pass takes it
        void macEvent(
                uint8_t action,
                uint32_t sw_if_index,
                const uint8_t *mac = MAC)
        {
            SWSS_LOG_ENTER();

            queueMacEvent(action, sw_if_index, mac);
            m_sw->processFdbEntriesForAging();
        }

        // VPP's L2FIB has the MAC, or another one, on sw_if_index
        void l2fibHasMac(
                uint32_t sw_if_index,
                const uint8_t *mac = MAC)
        {
            SWSS_LOG_ENTER();

            vpp_l2fib_entry_t row = {};

            memcpy(row.mac, mac, sizeof(row.mac));
            row.bd_id = VLAN_ID;
            row.sw_if_index = sw_if_index;

            vppMock().l2fib = {row};
        }

        // orchagent removes the port from VLAN 100, its only VLAN, and so its bridge port
        void leaveVlan(
                const char *hwif,
                sai_object_id_t bridgePort)
        {
            SWSS_LOG_ENTER();

            ASSERT_TRUE(m_sw->m_ifaceRegistry.clearBdId(hwif));
            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->remove_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bridgePort)));
        }

        // the event socket reconnected, and VPP's L2FIB has the MAC on sw_if_index
        void resync(
                uint32_t sw_if_index)
        {
            SWSS_LOG_ENTER();

            l2fibHasMac(sw_if_index);

            auto dumps = vppMock().l2fibDumpCalls;

            m_sw->m_mac_event_queue.push({{0}, ~0u, VPP_MAC_ACTION_RESYNC});
            m_sw->processFdbEntriesForAging();

            EXPECT_EQ(dumps + 1, vppMock().l2fibDumpCalls);
        }

        // the one FDB notification saivpp sent since the last call
        std::string fdbNotification()
        {
            SWSS_LOG_ENTER();

            auto queue = m_sw->m_switchConfig->m_eventQueue;

            EXPECT_EQ(1u, queue->size());

            if (queue->size() == 0)
            {
                return "";
            }

            auto event = queue->dequeue();

            EXPECT_EQ(EVENT_TYPE_NOTIFICATION, event->getType());

            auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();

            EXPECT_EQ(SAI_SWITCH_NOTIFICATION_TYPE_FDB_EVENT, ntf->getNotificationType());

            return ntf->getSerializedNotification();
        }

        sai_object_id_t entryBridgePort()
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId, 1, &attr));

            return attr.value.oid;
        }

        static constexpr uint8_t MAC[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x66};
        static constexpr const char *MAC_STR = "02:11:22:33:44:66";
        // a MAC with no FDB entry
        static constexpr uint8_t OTHER_MAC[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x77};
        static constexpr const char *OTHER_MAC_STR = "02:11:22:33:44:77";
        static constexpr uint32_t PORT_SW_IF_INDEX = 5;
        static constexpr uint32_t OTHER_PORT_SW_IF_INDEX = 6;

        std::string m_fdbId;
};

constexpr uint8_t SwitchVppFdbAgingCreatedEntry::MAC[6];
constexpr const char *SwitchVppFdbAgingCreatedEntry::MAC_STR;
constexpr uint8_t SwitchVppFdbAgingCreatedEntry::OTHER_MAC[6];
constexpr const char *SwitchVppFdbAgingCreatedEntry::OTHER_MAC_STR;
constexpr uint32_t SwitchVppFdbAgingCreatedEntry::PORT_SW_IF_INDEX;
constexpr uint32_t SwitchVppFdbAgingCreatedEntry::OTHER_PORT_SW_IF_INDEX;

TEST_F(SwitchVppFdbAgingCreatedEntry, EntryVppMovesIsReportedAndAgesOut)
{
    // Traffic from the MAC on the other port: VPP moves the entry
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);
    macEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);

    auto ntf = fdbNotification();

    EXPECT_NE(std::string::npos, ntf.find("SAI_FDB_EVENT_MOVE"));
    EXPECT_NE(std::string::npos, ntf.find(MAC_STR));
    EXPECT_EQ(m_otherBridgePort, entryBridgePort());

    // From then on VPP ages it like a learned MAC, and its aging is reported
    macEvent(VPP_MAC_ACTION_DELETE, OTHER_PORT_SW_IF_INDEX);

    ntf = fdbNotification();

    EXPECT_NE(std::string::npos, ntf.find("SAI_FDB_EVENT_AGED"));
    EXPECT_NE(std::string::npos, ntf.find(MAC_STR));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

TEST_F(SwitchVppFdbAgingCreatedEntry, EntryRemovedAfterVppMovedItIsForgotten)
{
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);
    macEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_MOVE"));

    // orchagent removes the entry: VPP deletes it where it moved it to, and
    // saivpp forgets the MAC
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId));

    auto dels = vppMock().callsTo("l2fib_add_del", std::string(OTHER_PORT_HWIF) + " " + MAC_STR);

    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(VLAN_ID, dels[0].id);
    EXPECT_FALSE(dels[0].flag);
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());

    // VPP learns the MAC again: reported as learned
    macEvent(VPP_MAC_ACTION_ADD, OTHER_PORT_SW_IF_INDEX);

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_LEARNED"));
}

/*
 * VPP moved the entry while its MOVE event was lost: the resync takes the move.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, EntryVppMovedWhileItsEventsWereLostIsMovedByTheResync)
{
    resync(OTHER_PORT_SW_IF_INDEX);

    auto ntf = fdbNotification();

    EXPECT_NE(std::string::npos, ntf.find("SAI_FDB_EVENT_MOVE"));
    EXPECT_NE(std::string::npos, ntf.find(MAC_STR));
    EXPECT_EQ(m_otherBridgePort, entryBridgePort());

    // and its aging is reported
    macEvent(VPP_MAC_ACTION_DELETE, OTHER_PORT_SW_IF_INDEX);

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_AGED"));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * VPP has the entry on its own port: not a MAC VPP learned, nothing to report.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, EntryOnItsPortIsLeftAloneByTheResync)
{
    resync(PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(m_bridgePort, entryBridgePort());
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * VPP moved the entry away and back while its events were lost: the resync
 * finds it on its own port, but VPP now ages it, and its aging is reported.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, EntryVppMovedAwayAndBackWhileItsEventsWereLostAgesOut)
{
    resync(PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());

    // VPP ages it: out of its L2FIB, then the DELETE
    vppMock().l2fib.clear();
    macEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX);

    auto ntf = fdbNotification();

    EXPECT_NE(std::string::npos, ntf.find("SAI_FDB_EVENT_AGED"));
    EXPECT_NE(std::string::npos, ntf.find(MAC_STR));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * VPP doesn't age a static entry, and a DELETE doesn't remove one.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, StaticEntryIsNotRemovedByADelete)
{
    sai_attribute_t attr;

    attr.id = SAI_FDB_ENTRY_ATTR_TYPE;
    attr.value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set_internal(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId, &attr));

    macEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
}

/*
 * A MAC VPP learned, which orchagent then makes static: set() changes the
 * entry's type in SAI only, and VPP keeps its learned row, which ages. Its
 * DELETE is reported once, as AGED with the entry's bridge port, and the
 * entry is removed and forgotten, so orchagent can create the static entry
 * again.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, LearnedEntryMadeStaticIsAgedWhenVppDeletesIt)
{
    l2fibHasMac(PORT_SW_IF_INDEX, OTHER_MAC);
    macEvent(VPP_MAC_ACTION_ADD, PORT_SW_IF_INDEX, OTHER_MAC);

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_LEARNED"));
    ASSERT_EQ(1u, m_sw->m_vpp_fdb_entries.size());

    sai_fdb_entry_t fdb_entry = {};

    fdb_entry.switch_id = m_switchId;
    fdb_entry.bv_id = m_vlan;
    memcpy(fdb_entry.mac_address, OTHER_MAC, sizeof(sai_mac_t));

    auto learnedId = sai_serialize_fdb_entry(fdb_entry);

    ASSERT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(learnedId));

    sai_attribute_t attr;

    attr.id = SAI_FDB_ENTRY_ATTR_TYPE;
    attr.value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, learnedId, &attr));

    // VPP ages its learned row
    vppMock().l2fib.clear();
    macEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX, OTHER_MAC);

    auto ntf = fdbNotification();

    EXPECT_NE(std::string::npos, ntf.find("SAI_FDB_EVENT_AGED"));
    EXPECT_NE(std::string::npos, ntf.find(OTHER_MAC_STR));
    EXPECT_NE(std::string::npos, ntf.find(sai_serialize_object_id(m_bridgePort)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(learnedId));
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());

    // orchagent's entry for the other MAC stays
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
}

/*
 * VPP's DELETE waited in the queue while orchagent removed the entry and
 * created it again: VPP has the new entry, and nothing is aged.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, DeleteQueuedBeforeOrchagentRecreatedTheEntryAgesNothing)
{
    queueMacEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId));
    createEntry();
    l2fibHasMac(PORT_SW_IF_INDEX);

    m_sw->processFdbEntriesForAging();

    EXPECT_EQ(1u, vppMock().l2fibDumpCalls);
    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
}

/*
 * VPP's L2FIB can't be dumped to check the DELETE: the next aging pass retries it.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, DeleteRetriedAfterAFailedL2fibDump)
{
    vppMock().l2fibDumpResult = -1;

    macEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    ASSERT_EQ(1u, m_sw->m_mac_event_queue.size());
    EXPECT_EQ(static_cast<uint8_t>(VPP_MAC_ACTION_DELETE), m_sw->m_mac_event_queue.front().action);
    EXPECT_TRUE(m_sw->m_mac_event_queue.front().retry);

    // The dump works again, and VPP doesn't have the MAC: its aging is reported
    vppMock().l2fibDumpResult = 0;

    m_sw->processFdbEntriesForAging();

    EXPECT_EQ(2u, vppMock().l2fibDumpCalls);
    EXPECT_TRUE(m_sw->m_mac_event_queue.empty());
    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_AGED"));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
}

/*
 * VPP moved orchagent's entry to the other port while its events were lost,
 * and ages it there. VPP's L2FIB can't be dumped to check the DELETE, and the
 * other port leaves the VLAN before the retry: the retry still takes the
 * DELETE in bridge domain 100, and ages the entry on the first port.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, DeleteRetriedAfterItsPortLeftTheVlanAgesTheEntry)
{
    vppMock().l2fibDumpFailures = 1;

    macEvent(VPP_MAC_ACTION_DELETE, OTHER_PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    ASSERT_EQ(1u, m_sw->m_mac_event_queue.size());
    EXPECT_TRUE(m_sw->m_mac_event_queue.front().retry);

    leaveVlan(OTHER_PORT_HWIF, m_otherBridgePort);

    m_sw->processFdbEntriesForAging();

    EXPECT_EQ(2u, vppMock().l2fibDumpCalls);
    EXPECT_TRUE(m_sw->m_mac_event_queue.empty());

    auto ntf = fdbNotification();

    EXPECT_NE(std::string::npos, ntf.find("SAI_FDB_EVENT_AGED"));
    EXPECT_NE(std::string::npos, ntf.find(MAC_STR));
    EXPECT_NE(std::string::npos, ntf.find(sai_serialize_object_id(m_bridgePort)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * The same, but by the retry VPP has the MAC again, on the first port. The
 * retry looks the MAC up in bridge domain 100, and ages nothing.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, DeleteRetriedAfterItsPortLeftTheVlanAgesNothingVppHas)
{
    vppMock().l2fibDumpFailures = 1;

    macEvent(VPP_MAC_ACTION_DELETE, OTHER_PORT_SW_IF_INDEX);

    ASSERT_EQ(1u, m_sw->m_mac_event_queue.size());

    leaveVlan(OTHER_PORT_HWIF, m_otherBridgePort);
    l2fibHasMac(PORT_SW_IF_INDEX);

    m_sw->processFdbEntriesForAging();

    EXPECT_EQ(2u, vppMock().l2fibDumpCalls);
    EXPECT_TRUE(m_sw->m_mac_event_queue.empty());
    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_EQ(m_bridgePort, entryBridgePort());
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * A DELETE queued again waits behind the events VPP sent later: by the retry,
 * VPP may have the MAC again, as here where it moved it, and the MOVE made
 * saivpp track the entry. The retry checks VPP's L2FIB all the same.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, DeleteRetriedBehindAMoveAgesNothing)
{
    vppMock().l2fibDumpFailures = 1;

    queueMacEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX);
    queueMacEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);

    m_sw->processFdbEntriesForAging();

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_MOVE"));
    ASSERT_EQ(1u, m_sw->m_mac_event_queue.size());

    m_sw->processFdbEntriesForAging();

    EXPECT_EQ(3u, vppMock().l2fibDumpCalls);
    EXPECT_TRUE(m_sw->m_mac_event_queue.empty());
    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(m_otherBridgePort, entryBridgePort());
    EXPECT_EQ(1u, m_sw->m_vpp_fdb_entries.size());
    EXPECT_EQ(1u, m_sw->m_fdb_info_set.size());
}

/*
 * The same with the move taken by a resync.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, DeleteRetriedBehindAResyncAgesNothing)
{
    vppMock().l2fibDumpFailures = 1;

    queueMacEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX);
    m_sw->m_mac_event_queue.push({{0}, ~0u, VPP_MAC_ACTION_RESYNC});
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);

    m_sw->processFdbEntriesForAging();

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_MOVE"));
    ASSERT_EQ(1u, m_sw->m_mac_event_queue.size());

    m_sw->processFdbEntriesForAging();

    EXPECT_EQ(3u, vppMock().l2fibDumpCalls);
    EXPECT_TRUE(m_sw->m_mac_event_queue.empty());
    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(m_otherBridgePort, entryBridgePort());
    EXPECT_EQ(1u, m_sw->m_vpp_fdb_entries.size());
}

/*
 * VPP doesn't move a static entry, but a MOVE VPP sent for the MAC before
 * orchagent made the entry static can still be in the queue: it doesn't move
 * orchagent's static entry, nor does a resync.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, StaticEntryIsNotMoved)
{
    sai_attribute_t attr;

    attr.id = SAI_FDB_ENTRY_ATTR_TYPE;
    attr.value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set_internal(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId, &attr));

    macEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);
    resync(OTHER_PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(m_bridgePort, entryBridgePort());
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * A learn of a MAC SAI has is taken as a move, as of a remote MAC VPP moved
 * to a local port. VPP doesn't move a static entry, but a learn it sent
 * before orchagent's entry was static can still be in the queue: it doesn't
 * move orchagent's static entry either.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, LearnDoesNotMoveAStaticEntry)
{
    sai_attribute_t attr;

    attr.id = SAI_FDB_ENTRY_ATTR_TYPE;
    attr.value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set_internal(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId, &attr));

    macEvent(VPP_MAC_ACTION_ADD, OTHER_PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(m_bridgePort, entryBridgePort());
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * VPP's MOVE waited in the queue while orchagent removed the entry and
 * created it again: VPP has the new entry where orchagent put it.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, MoveQueuedBeforeOrchagentRecreatedTheEntryMovesNothing)
{
    queueMacEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId));
    createEntry();
    l2fibHasMac(PORT_SW_IF_INDEX);

    m_sw->processFdbEntriesForAging();

    EXPECT_EQ(1u, vppMock().l2fibDumpCalls);
    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(m_bridgePort, entryBridgePort());
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * VPP's L2FIB can't be dumped to check the MOVE: the next aging pass retries it.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, MoveRetriedAfterAFailedL2fibDump)
{
    vppMock().l2fibDumpFailures = 1;
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);

    macEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(m_bridgePort, entryBridgePort());
    ASSERT_EQ(1u, m_sw->m_mac_event_queue.size());
    EXPECT_TRUE(m_sw->m_mac_event_queue.front().retry);

    m_sw->processFdbEntriesForAging();

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_MOVE"));
    EXPECT_EQ(m_otherBridgePort, entryBridgePort());
    EXPECT_EQ(1u, m_sw->m_vpp_fdb_entries.size());
    EXPECT_TRUE(m_sw->m_mac_event_queue.empty());
}

/*
 * A MOVE that waited in the queue while orchagent removed the entry: VPP no
 * longer has the MAC, which is not learned back.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, MoveQueuedBeforeOrchagentRemovedTheEntryLearnsNothing)
{
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);
    macEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_MOVE"));

    // VPP moves it back, and orchagent removes the entry before saivpp takes that
    queueMacEvent(VPP_MAC_ACTION_MOVE, PORT_SW_IF_INDEX);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId));
    vppMock().l2fib.clear();

    m_sw->processFdbEntriesForAging();

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * A DELETE retried behind a MOVE that made saivpp track the entry ages it,
 * once VPP no longer has the MAC.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, DeleteRetriedBehindAMoveAgesTheMacVppDeleted)
{
    vppMock().l2fibDumpFailures = 1;

    queueMacEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX);
    queueMacEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);

    m_sw->processFdbEntriesForAging();

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_MOVE"));
    ASSERT_EQ(1u, m_sw->m_mac_event_queue.size());

    // VPP ages it before the retry
    vppMock().l2fib.clear();

    m_sw->processFdbEntriesForAging();

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_AGED"));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * A MOVE for a MAC saivpp doesn't track, which VPP has: learned.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, MoveOfAMacVppHasButSaivppDoesNotTrackIsLearned)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, m_fdbId));
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);

    macEvent(VPP_MAC_ACTION_MOVE, OTHER_PORT_SW_IF_INDEX);

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_LEARNED"));
    EXPECT_EQ(m_otherBridgePort, entryBridgePort());
    EXPECT_EQ(1u, m_sw->m_vpp_fdb_entries.size());
}

/*
 * VPP keeps the row of a port that left the bridge domain until its aging
 * scan deletes it: that row doesn't keep the MAC.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, RowOfAPortThatLeftTheBridgeDomainDoesNotKeepTheMac)
{
    l2fibHasMac(OTHER_PORT_SW_IF_INDEX);
    ASSERT_TRUE(m_sw->m_ifaceRegistry.clearBdId(OTHER_PORT_HWIF));

    macEvent(VPP_MAC_ACTION_DELETE, PORT_SW_IF_INDEX);

    EXPECT_NE(std::string::npos, fdbNotification().find("SAI_FDB_EVENT_AGED"));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(m_fdbId));
}

/*
 * The same in a resync: that row doesn't move orchagent's entry there.
 */
TEST_F(SwitchVppFdbAgingCreatedEntry, ResyncIgnoresTheRowOfAPortThatLeftTheBridgeDomain)
{
    ASSERT_TRUE(m_sw->m_ifaceRegistry.clearBdId(OTHER_PORT_HWIF));

    resync(OTHER_PORT_SW_IF_INDEX);

    EXPECT_EQ(0u, m_sw->m_switchConfig->m_eventQueue->size());
    EXPECT_EQ(m_bridgePort, entryBridgePort());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

class SwitchVppLocalLagFdbMove : public SwitchVppFdbAging
{
    protected:

        void SetUp() override
        {
            SwitchVppFdbAging::SetUp();

            sai_attribute_t attr;
            attr.id = SAI_SWITCH_ATTR_FDB_EVENT_NOTIFY;
            attr.value.ptr = reinterpret_cast<void *>(0x1);
            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->set_internal(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &attr));

            addLag(LOCAL_BOND_ID, LOCAL_BOND_SW_IF_INDEX, m_localLag, m_localLagBp);
            addLag(PEER_BOND_ID, PEER_BOND_SW_IF_INDEX, m_peerLag, m_peerLagBp);
            vppMock().calls.clear();
        }

        void addLag(
                uint32_t bondId,
                uint32_t swIfIndex,
                sai_object_id_t& lag,
                sai_object_id_t& bridgePort)
        {
            SWSS_LOG_ENTER();

            lag = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_LAG, m_switchId);

            // Trunk LAG whose default port VLAN (1) differs from VLAN 100
            sai_attribute_t lattr;
            lattr.id = SAI_LAG_ATTR_PORT_VLAN_ID;
            lattr.value.u16 = 1;
            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_LAG, sai_serialize_object_id(lag), m_switchId, 1, &lattr));
            ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addLag(bondId, swIfIndex, lag));

            bridgePort = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
            sai_attribute_t battrs[2];
            battrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            battrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
            battrs[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
            battrs[1].value.oid = lag;
            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bridgePort), m_switchId, 2, battrs));
        }

        std::string fdbSid(const uint8_t *mac = HOST_MAC)
        {
            SWSS_LOG_ENTER();

            sai_fdb_entry_t fdb = {};
            fdb.switch_id = m_switchId;
            fdb.bv_id = m_vlan;
            memcpy(fdb.mac_address, mac, sizeof(sai_mac_t));
            return sai_serialize_fdb_entry(fdb);
        }

        sai_status_t addFdb(
                sai_object_id_t bp,
                int32_t type,
                bool hasAllowMove = false,
                bool allowMove = false,
                const uint8_t *mac = HOST_MAC)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attrs[3];
            uint32_t count = 2;
            attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
            attrs[0].value.s32 = type;
            attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
            attrs[1].value.oid = bp;
            if (hasAllowMove)
            {
                attrs[2].id = SAI_FDB_ENTRY_ATTR_ALLOW_MAC_MOVE;
                attrs[2].value.booldata = allowMove;
                count = 3;
            }
            return m_sw->create(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(mac), m_switchId, count, attrs);
        }

        static sai_ip_address_t ipv4(const char *addr)
        {
            SWSS_LOG_ENTER();

            sai_ip_address_t ip = {};
            ip.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
            EXPECT_EQ(1, inet_pton(AF_INET, addr, &ip.addr.ip4));
            return ip;
        }

        static std::vector<VppCall> callsByApi(const std::string& api)
        {
            SWSS_LOG_ENTER();

            std::vector<VppCall> out;
            for (const auto& call : vppMock().calls)
            {
                if (call.api == api)
                {
                    out.push_back(call);
                }
            }
            return out;
        }

        sai_object_id_t addRemoteEvpnBridgePort(const char *remoteVtep)
        {
            SWSS_LOG_ENTER();

            auto mapper = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP, m_switchId);
            sai_attribute_t mattr;
            mattr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
            mattr.value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID;
            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL_MAP, sai_serialize_object_id(mapper), m_switchId, 1, &mattr));

            auto mapEntry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);
            sai_attribute_t eattrs[4];
            eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
            eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID;
            eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
            eattrs[1].value.oid = mapper;
            eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
            eattrs[2].value.u32 = 100100;
            eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE;
            eattrs[3].value.u16 = VLAN_ID;
            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry), m_switchId, 4, eattrs));

            auto tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
            sai_attribute_t tattrs[4];
            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipv4("10.0.0.1");
            tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
            tattrs[2].value.ipaddr = ipv4(remoteVtep);
            tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
            tattrs[3].value.objlist.count = 1;
            tattrs[3].value.objlist.list = &mapper;
            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId, 4, tattrs));

            auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
            sai_attribute_t battrs[2];
            battrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            battrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_TUNNEL;
            battrs[1].id = SAI_BRIDGE_PORT_ATTR_TUNNEL_ID;
            battrs[1].value.oid = tunnel;
            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bp), m_switchId, 2, battrs));
            return bp;
        }

        static constexpr uint32_t LOCAL_BOND_ID = 16;
        static constexpr uint32_t LOCAL_BOND_SW_IF_INDEX = 116;
        static constexpr const char *LOCAL_TAGGED_HWIF = "BondEthernet16.100";
        static constexpr uint32_t PEER_BOND_ID = 1;
        static constexpr uint32_t PEER_BOND_SW_IF_INDEX = 101;
        static constexpr const char *PEER_TAGGED_HWIF = "BondEthernet1.100";
        static constexpr uint8_t HOST_MAC[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x11};
        static constexpr const char *HOST_MAC_STR = "02:aa:bb:cc:dd:11";

        sai_object_id_t m_localLag = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_localLagBp = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_peerLag = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_peerLagBp = SAI_NULL_OBJECT_ID;
};

constexpr uint32_t SwitchVppLocalLagFdbMove::LOCAL_BOND_ID;
constexpr uint32_t SwitchVppLocalLagFdbMove::LOCAL_BOND_SW_IF_INDEX;
constexpr const char *SwitchVppLocalLagFdbMove::LOCAL_TAGGED_HWIF;
constexpr uint32_t SwitchVppLocalLagFdbMove::PEER_BOND_ID;
constexpr uint32_t SwitchVppLocalLagFdbMove::PEER_BOND_SW_IF_INDEX;
constexpr const char *SwitchVppLocalLagFdbMove::PEER_TAGGED_HWIF;
constexpr uint8_t SwitchVppLocalLagFdbMove::HOST_MAC[6];
constexpr const char *SwitchVppLocalLagFdbMove::HOST_MAC_STR;

TEST_F(SwitchVppLocalLagFdbMove, TaggedTrunkLagProgramsSubinterfaceAndHonorsAllowMacMove)
{
    addTaggedMember(m_peerLagBp);
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, addFdb(m_peerLagBp, SAI_FDB_ENTRY_TYPE_STATIC, true, true));

    auto adds = vppMock().callsTo("l2fib_add_del", std::string(PEER_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(VLAN_ID, adds[0].id);
    EXPECT_EQ(0u, adds[0].sub_id);
    EXPECT_TRUE(adds[0].flag);
    EXPECT_TRUE(m_sw->vppMovesFdbEntry(fdbSid()));

    // Making the entry sticky turns static_mac on in VPP
    vppMock().calls.clear();
    sai_attribute_t attr;
    attr.id = SAI_FDB_ENTRY_ATTR_ALLOW_MAC_MOVE;
    attr.value.booldata = false;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), &attr));

    adds = vppMock().callsTo("l2fib_add_del", std::string(PEER_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(1u, adds[0].sub_id);
    EXPECT_TRUE(adds[0].flag);
    EXPECT_FALSE(m_sw->vppMovesFdbEntry(fdbSid()));

    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid()));
    auto dels = vppMock().callsTo("l2fib_add_del", std::string(PEER_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, dels.size());
    EXPECT_FALSE(dels[0].flag);
    EXPECT_TRUE(m_sw->m_local_fdb.empty());
}

TEST_F(SwitchVppLocalLagFdbMove, FdbEntrySetMovesAcrossTaggedLagsAndRemoteEvpnTunnelInPlace)
{
    addTaggedMember(m_localLagBp);
    addTaggedMember(m_peerLagBp);
    sai_object_id_t remoteBp = addRemoteEvpnBridgePort("10.0.0.2");

    ASSERT_EQ(SAI_STATUS_SUCCESS, addFdb(m_localLagBp, SAI_FDB_ENTRY_TYPE_DYNAMIC));
    ASSERT_EQ(1u, m_sw->m_local_fdb.count(fdbSid()));

    // Move local LAG -> peer-link LAG in-place without deleting first
    vppMock().calls.clear();
    sai_attribute_t attr;
    attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attr.value.oid = m_peerLagBp;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), &attr));

    auto peerAdds = vppMock().callsTo("l2fib_add_del", std::string(PEER_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, peerAdds.size());
    EXPECT_TRUE(peerAdds[0].flag);
    EXPECT_TRUE(vppMock().callsTo("l2fib_add_del", std::string(LOCAL_TAGGED_HWIF) + " " + HOST_MAC_STR).empty());

    // Move peer-link LAG -> remote EVPN tunnel in-place, handing ownership to m_remote_fdb
    vppMock().calls.clear();
    attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attr.value.oid = remoteBp;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), &attr));

    EXPECT_EQ(0u, m_sw->m_local_fdb.count(fdbSid()));
    EXPECT_EQ(1u, m_sw->m_remote_fdb.count(fdbSid()));
    EXPECT_EQ(1u, callsByApi("l2fib_add_del_by_index").size());
    EXPECT_TRUE(callsByApi("l2fib_add_del").empty());

    // Move remote EVPN tunnel -> local LAG in-place, handing ownership back to m_local_fdb
    vppMock().calls.clear();
    attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attr.value.oid = m_localLagBp;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), &attr));

    EXPECT_EQ(1u, m_sw->m_local_fdb.count(fdbSid()));
    EXPECT_EQ(0u, m_sw->m_remote_fdb.count(fdbSid()));
    auto localAdds = vppMock().callsTo("l2fib_add_del", std::string(LOCAL_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, localAdds.size());
    EXPECT_TRUE(localAdds[0].flag);
    EXPECT_TRUE(callsByApi("l2fib_add_del_by_index").empty());
}

TEST_F(SwitchVppLocalLagFdbMove, DataPlaneMoveOfAllowMacMoveStaticLagEntryReportsMoveToLocalLeg)
{
    addTaggedMember(m_localLagBp);
    addTaggedMember(m_peerLagBp);

    const uint32_t localSubSwIfIndex = 216;
    ASSERT_TRUE(m_sw->m_ifaceRegistry.bindSwIfIndex(LOCAL_TAGGED_HWIF, localSubSwIfIndex));

    ASSERT_EQ(SAI_STATUS_SUCCESS, addFdb(m_peerLagBp, SAI_FDB_ENTRY_TYPE_STATIC, true, true));

    vpp_l2fib_entry_t row = {};
    memcpy(row.mac, HOST_MAC, sizeof(row.mac));
    row.bd_id = VLAN_ID;
    row.sw_if_index = localSubSwIfIndex;
    vppMock().l2fib = {row};

    SwitchVpp::VppMacEvent ev = {};
    memcpy(ev.mac, HOST_MAC, sizeof(ev.mac));
    ev.sw_if_index = localSubSwIfIndex;
    ev.action = VPP_MAC_ACTION_MOVE;
    m_sw->m_mac_event_queue.push(ev);
    m_sw->processFdbEntriesForAging();

    ASSERT_EQ(1u, m_sw->m_switchConfig->m_eventQueue->size());
    auto event = m_sw->m_switchConfig->m_eventQueue->dequeue();
    auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();
    EXPECT_NE(std::string::npos, ntf->getSerializedNotification().find("SAI_FDB_EVENT_MOVE"));

    sai_attribute_t attr;
    attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), 1, &attr));
    EXPECT_EQ(m_localLagBp, attr.value.oid);
    EXPECT_TRUE(m_sw->m_local_fdb.empty());
}

TEST_F(SwitchVppLocalLagFdbMove, LateTaggedVlanMemberProgramsWaitingFdbEntryAndRemoveCleansUp)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, addFdb(m_localLagBp, SAI_FDB_ENTRY_TYPE_STATIC, true, true));
    EXPECT_TRUE(m_sw->m_local_fdb.empty());
    EXPECT_TRUE(callsByApi("l2fib_add_del").empty());

    auto member = addTaggedMember(m_localLagBp);
    EXPECT_EQ(1u, m_sw->m_local_fdb.count(fdbSid()));
    auto adds = vppMock().callsTo("l2fib_add_del", std::string(LOCAL_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, adds.size());
    EXPECT_TRUE(adds[0].flag);

    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->removeVlanMember(member));
    auto dels = vppMock().callsTo("l2fib_add_del", std::string(LOCAL_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, dels.size());
    EXPECT_FALSE(dels[0].flag);
    EXPECT_TRUE(m_sw->m_local_fdb.empty());
    EXPECT_EQ(1u, m_sw->m_pending_local_fdb.count(fdbSid()));

    // The member coming back programs the provisioned entry again
    vppMock().calls.clear();
    addTaggedMember(m_localLagBp);
    adds = vppMock().callsTo("l2fib_add_del", std::string(LOCAL_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, adds.size());
    EXPECT_TRUE(adds[0].flag);
    EXPECT_EQ(1u, m_sw->m_local_fdb.count(fdbSid()));
    EXPECT_TRUE(m_sw->m_pending_local_fdb.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid()));
    EXPECT_TRUE(m_sw->m_local_fdb.empty());
    EXPECT_TRUE(m_sw->m_pending_local_fdb.empty());
}

TEST_F(SwitchVppLocalLagFdbMove, RouterInterfaceMacOnLocalPortStaysOnBvi)
{
    const uint8_t sagMac[6] = {0x00, 0x00, 0x5e, 0x00, 0x01, 0x01};
    auto vrf = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);
    auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);

    sai_attribute_t rattrs[4] = {};
    rattrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    rattrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_VLAN;
    rattrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;
    rattrs[1].value.oid = m_vlan;
    rattrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
    rattrs[2].value.oid = vrf;
    rattrs[3].id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
    memcpy(rattrs[3].value.mac, sagMac, sizeof(sai_mac_t));
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif), m_switchId, 4, rattrs));

    addTaggedMember(m_peerLagBp);
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, addFdb(m_peerLagBp, SAI_FDB_ENTRY_TYPE_STATIC, true, true, sagMac));
    EXPECT_TRUE(m_sw->m_local_fdb.empty());
    EXPECT_TRUE(callsByApi("l2fib_add_del").empty());
}

TEST_F(SwitchVppLocalLagFdbMove, LearnedFdbEntryVppFailsToDeleteKeepsSaiState)
{
    addTaggedMember(m_localLagBp);
    addTaggedMember(m_peerLagBp);

    const uint32_t localSubSwIfIndex = 216;
    ASSERT_TRUE(m_sw->m_ifaceRegistry.bindSwIfIndex(LOCAL_TAGGED_HWIF, localSubSwIfIndex));

    ASSERT_EQ(SAI_STATUS_SUCCESS, addFdb(m_peerLagBp, SAI_FDB_ENTRY_TYPE_STATIC, true, true));

    vpp_l2fib_entry_t row = {};
    memcpy(row.mac, HOST_MAC, sizeof(row.mac));
    row.bd_id = VLAN_ID;
    row.sw_if_index = localSubSwIfIndex;
    vppMock().l2fib = {row};

    SwitchVpp::VppMacEvent ev = {};
    memcpy(ev.mac, HOST_MAC, sizeof(ev.mac));
    ev.sw_if_index = localSubSwIfIndex;
    ev.action = VPP_MAC_ACTION_MOVE;
    m_sw->m_mac_event_queue.push(ev);
    m_sw->processFdbEntriesForAging();
    ASSERT_TRUE(m_sw->m_local_fdb.empty());

    vppMock().l2fibDelResult = -1;
    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid()));
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(fdbSid()));

    vppMock().l2fibDelResult = 0;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid()));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(fdbSid()));
}

/*
 * A MAC VPP learned on one member of a VLAN stays a learned row VPP ages when
 * another member joins: only provisioned entries waiting for their member are
 * programmed then.
 */
TEST_F(SwitchVppLocalLagFdbMove, MemberJoinProgramsWaitingEntriesButLeavesLearnedMacToAge)
{
    const uint8_t waitingMac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x22};
    const char *waitingMacStr = "02:aa:bb:cc:dd:22";

    addTaggedMember(m_localLagBp);

    const uint32_t localSubSwIfIndex = 216;
    ASSERT_TRUE(m_sw->m_ifaceRegistry.bindSwIfIndex(LOCAL_TAGGED_HWIF, localSubSwIfIndex));

    // Provisioned on the peer-link LAG before it joins the VLAN
    ASSERT_EQ(SAI_STATUS_SUCCESS, addFdb(m_peerLagBp, SAI_FDB_ENTRY_TYPE_STATIC, true, true, waitingMac));
    EXPECT_TRUE(m_sw->m_local_fdb.empty());
    EXPECT_EQ(1u, m_sw->m_pending_local_fdb.count(fdbSid(waitingMac)));

    // VPP learns the host on the local LAG
    vpp_l2fib_entry_t row = {};
    memcpy(row.mac, HOST_MAC, sizeof(row.mac));
    row.bd_id = VLAN_ID;
    row.sw_if_index = localSubSwIfIndex;
    vppMock().l2fib = {row};

    SwitchVpp::VppMacEvent ev = {};
    memcpy(ev.mac, HOST_MAC, sizeof(ev.mac));
    ev.sw_if_index = localSubSwIfIndex;
    ev.action = VPP_MAC_ACTION_ADD;
    m_sw->m_mac_event_queue.push(ev);
    m_sw->processFdbEntriesForAging();

    ASSERT_EQ(1u, m_sw->m_switchConfig->m_eventQueue->size());
    auto event = m_sw->m_switchConfig->m_eventQueue->dequeue();
    auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();
    EXPECT_NE(std::string::npos, ntf->getSerializedNotification().find("SAI_FDB_EVENT_LEARNED"));
    ASSERT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(fdbSid()));

    SwitchVpp::VppFdbKey key = {};
    memcpy(key.mac, HOST_MAC, sizeof(key.mac));
    key.bd_id = VLAN_ID;
    ASSERT_EQ(1u, m_sw->m_vpp_fdb_entries.count(key));
    ASSERT_EQ(1u, m_sw->m_fdb_info_set.size());
    EXPECT_EQ(0u, m_sw->m_pending_local_fdb.count(fdbSid()));

    // The peer-link LAG joins the VLAN
    vppMock().calls.clear();
    addTaggedMember(m_peerLagBp);

    for (const auto& call : callsByApi("l2fib_add_del"))
    {
        EXPECT_EQ(std::string::npos, call.name.find(HOST_MAC_STR)) << call.name;
    }
    auto adds = vppMock().callsTo("l2fib_add_del", std::string(PEER_TAGGED_HWIF) + " " + waitingMacStr);
    ASSERT_EQ(1u, adds.size());
    EXPECT_TRUE(adds[0].flag);

    EXPECT_EQ(1u, m_sw->m_local_fdb.count(fdbSid(waitingMac)));
    EXPECT_EQ(0u, m_sw->m_local_fdb.count(fdbSid()));
    EXPECT_TRUE(m_sw->m_pending_local_fdb.empty());
    EXPECT_EQ(localSubSwIfIndex, m_sw->m_vpp_fdb_entries.at(key));
    ASSERT_EQ(1u, m_sw->m_fdb_info_set.size());
    EXPECT_EQ(m_localLagBp, m_sw->m_fdb_info_set.begin()->getBridgePortId());
}

/*
 * orchagent writes back the bridge port of an entry VPP moved to a local LAG:
 * VPP keeps the learned row it ages. A write to another bridge port is a
 * provisioned move and is programmed.
 */
TEST_F(SwitchVppLocalLagFdbMove, MoveWritebackOnSameLocalPortLeavesLearnedMacToAge)
{
    addTaggedMember(m_localLagBp);
    addTaggedMember(m_peerLagBp);

    const uint32_t localSubSwIfIndex = 216;
    ASSERT_TRUE(m_sw->m_ifaceRegistry.bindSwIfIndex(LOCAL_TAGGED_HWIF, localSubSwIfIndex));

    ASSERT_EQ(SAI_STATUS_SUCCESS, addFdb(m_peerLagBp, SAI_FDB_ENTRY_TYPE_STATIC, true, true));
    ASSERT_EQ(1u, m_sw->m_local_fdb.count(fdbSid()));

    vpp_l2fib_entry_t row = {};
    memcpy(row.mac, HOST_MAC, sizeof(row.mac));
    row.bd_id = VLAN_ID;
    row.sw_if_index = localSubSwIfIndex;
    vppMock().l2fib = {row};

    SwitchVpp::VppMacEvent ev = {};
    memcpy(ev.mac, HOST_MAC, sizeof(ev.mac));
    ev.sw_if_index = localSubSwIfIndex;
    ev.action = VPP_MAC_ACTION_MOVE;
    m_sw->m_mac_event_queue.push(ev);
    m_sw->processFdbEntriesForAging();

    ASSERT_EQ(1u, m_sw->m_switchConfig->m_eventQueue->size());
    auto event = m_sw->m_switchConfig->m_eventQueue->dequeue();
    auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();
    EXPECT_NE(std::string::npos, ntf->getSerializedNotification().find("SAI_FDB_EVENT_MOVE"));
    ASSERT_TRUE(m_sw->m_local_fdb.empty());
    ASSERT_EQ(1u, m_sw->m_fdb_info_set.size());
    ASSERT_EQ(m_localLagBp, m_sw->m_fdb_info_set.begin()->getBridgePortId());
    auto learnedSnapshot = m_sw->m_vpp_fdb_entries;

    // orchagent writes back the move
    vppMock().calls.clear();
    sai_attribute_t attr;
    attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attr.value.oid = m_localLagBp;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), &attr));
    attr.id = SAI_FDB_ENTRY_ATTR_TYPE;
    attr.value.s32 = SAI_FDB_ENTRY_TYPE_DYNAMIC;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), &attr));

    EXPECT_TRUE(callsByApi("l2fib_add_del").empty());
    EXPECT_TRUE(m_sw->m_local_fdb.empty());
    EXPECT_TRUE(m_sw->m_pending_local_fdb.empty());
    ASSERT_EQ(learnedSnapshot.size(), m_sw->m_vpp_fdb_entries.size());
    for (const auto& kv : learnedSnapshot)
    {
        auto vit = m_sw->m_vpp_fdb_entries.find(kv.first);
        ASSERT_NE(m_sw->m_vpp_fdb_entries.end(), vit);
        EXPECT_EQ(kv.second, vit->second);
    }
    ASSERT_EQ(1u, m_sw->m_fdb_info_set.size());
    EXPECT_EQ(m_localLagBp, m_sw->m_fdb_info_set.begin()->getBridgePortId());

    // Pointing it at the peer-link LAG is a provisioned move VPP is given
    vppMock().calls.clear();
    attr.id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attr.value.oid = m_peerLagBp;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), &attr));

    auto adds = vppMock().callsTo("l2fib_add_del", std::string(PEER_TAGGED_HWIF) + " " + HOST_MAC_STR);
    ASSERT_EQ(1u, adds.size());
    EXPECT_TRUE(adds[0].flag);
    EXPECT_EQ(1u, m_sw->m_local_fdb.count(fdbSid()));
    EXPECT_TRUE(m_sw->m_fdb_info_set.empty());

    SwitchVpp::VppFdbKey key = {};
    memcpy(key.mac, HOST_MAC, sizeof(key.mac));
    key.bd_id = VLAN_ID;
    EXPECT_EQ(0u, m_sw->m_vpp_fdb_entries.count(key));
}
