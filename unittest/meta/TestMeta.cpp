#include "Meta.h"
#include "MockMeta.h"
#include "MetaTestSaiInterface.h"

#include <arpa/inet.h>
#include <net/ethernet.h>

#include <gtest/gtest.h>

#include <boost/algorithm/string/join.hpp>

#include <memory>
#include <sstream>

#define VLAN_ID 2

using namespace saimeta;

class MetaTest : public ::testing::Test
{
    protected:
        sai_object_id_t m_switch_id, m_vlan_id, m_vr_id, m_port_id, m_rif_id;
        std::vector<sai_attribute_t> m_attrs;
        sai_attribute_t m_attr;
        Meta *m_meta;

        void SetupMeta()
        {
            SWSS_LOG_ENTER();
            m_attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
            m_attr.value.booldata = true;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_SWITCH, &m_switch_id, SAI_NULL_OBJECT_ID, 1, &m_attr));

            m_attr.id = SAI_VLAN_ATTR_VLAN_ID;
            m_attr.value.u16 = VLAN_ID;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_VLAN, &m_vlan_id, m_switch_id, 1, &m_attr));

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &m_vr_id, m_switch_id, 0, &m_attr));
        }
        void CreatePort()
        {
            SWSS_LOG_ENTER();
            std::vector<sai_attribute_t> attrs;
            sai_attribute_t attr;

            uint32_t list[1] = { 2 };

            attr.id = SAI_PORT_ATTR_HW_LANE_LIST;
            attr.value.u32list.count = 1;
            attr.value.u32list.list = list;
            attrs.push_back(attr);

            attr.id = SAI_PORT_ATTR_SPEED;
            attr.value.u32 = 10000;
            attrs.push_back(attr);

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_PORT, &m_port_id, m_switch_id, (uint32_t)attrs.size(), attrs.data()));
        }
        void CreateRif()
        {
            SWSS_LOG_ENTER();
            std::vector<sai_attribute_t> attrs;
            sai_attribute_t attr;

            attr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
            attr.value.oid = m_vr_id;
            attrs.push_back(attr);

            attr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
            attr.value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;
            attrs.push_back(attr);

            attr.id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
            attr.value.oid = m_port_id;
            attrs.push_back(attr);

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_ROUTER_INTERFACE, &m_rif_id, m_switch_id, (uint32_t)attrs.size(), attrs.data()));
        }
        sai_fdb_entry_t GenFdbEntry()
        {
            SWSS_LOG_ENTER();
            m_attrs.clear();

            sai_fdb_entry_t fdb_entry;
            memset(&fdb_entry, 0, sizeof(fdb_entry));
            fdb_entry.switch_id = m_switch_id;
            fdb_entry.bv_id = m_vlan_id;

            m_attr.id = SAI_FDB_ENTRY_ATTR_TYPE;
            m_attr.value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;
            m_attrs.push_back(m_attr);
            return fdb_entry;
        }
        sai_mcast_fdb_entry_t GenMcastFdbEntry()
        {
            SWSS_LOG_ENTER();
            m_attrs.clear();
            sai_object_id_t l2mc_group_id = 0;
            m_meta->create(SAI_OBJECT_TYPE_L2MC_GROUP, &l2mc_group_id, m_switch_id, 0, 0);

            sai_mcast_fdb_entry_t mcast_fdb_entry;
            memset(&mcast_fdb_entry, 0, sizeof(mcast_fdb_entry));
            mcast_fdb_entry.bv_id = m_vlan_id;
            mcast_fdb_entry.switch_id = m_switch_id;

            m_attr.id = SAI_MCAST_FDB_ENTRY_ATTR_GROUP_ID;
            m_attr.value.oid = l2mc_group_id;
            m_attrs.push_back(m_attr);

            m_attr.id = SAI_MCAST_FDB_ENTRY_ATTR_PACKET_ACTION;
            m_attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
            m_attrs.push_back(m_attr);
            return mcast_fdb_entry;
        }
        sai_neighbor_entry_t GenNeighEntry()
        {
            SWSS_LOG_ENTER();
            CreatePort();
            CreateRif();

            sai_neighbor_entry_t neigh_entry;
            memset(&neigh_entry, 0, sizeof(neigh_entry));
            neigh_entry.switch_id = m_switch_id;
            neigh_entry.ip_address.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
            inet_pton(AF_INET, std::string("1.1.1.1").c_str(), &neigh_entry.ip_address.addr.ip4);
            neigh_entry.rif_id = m_rif_id;

            m_attrs.clear();
            sai_mac_t mac = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
            m_attr.id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
            memcpy(m_attr.value.mac, mac, 6);
            m_attrs.push_back(m_attr);

            m_attr.id = SAI_NEIGHBOR_ENTRY_ATTR_PACKET_ACTION;
            m_attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
            m_attrs.push_back(m_attr);

            return neigh_entry;
        }
        sai_route_entry_t GenRouteEntry()
        {
            SWSS_LOG_ENTER();
            m_attrs.clear();
            sai_route_entry_t route_entry;
            memset(&route_entry, 0, sizeof(route_entry));

            route_entry.switch_id = m_switch_id;

            route_entry.vr_id = m_vr_id;

            route_entry.destination.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
            inet_pton(AF_INET, std::string("255.255.255.255").c_str(), &route_entry.destination.mask.ip4);
            inet_pton(AF_INET, std::string("1.1.1.1").c_str(), &route_entry.destination.addr.ip4);
            return route_entry;
        }
        sai_l2mc_entry_t GenL2MCEntry()
        {
            SWSS_LOG_ENTER();
            m_attrs.clear();
            sai_l2mc_entry_t l2mc_entry;
            memset(&l2mc_entry, 0, sizeof(l2mc_entry));

            l2mc_entry.bv_id = m_vlan_id;
            l2mc_entry.switch_id = m_switch_id;

            m_attr.id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;
            m_attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
            m_attrs.push_back(m_attr);

            return l2mc_entry;

        }
        sai_ipmc_entry_t GenIPMCEntry()
        {
            SWSS_LOG_ENTER();
            m_attrs.clear();
            sai_object_id_t rpfGroupId = 0;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_RPF_GROUP, &rpfGroupId, m_switch_id, 0, m_attrs.data()));

            sai_ipmc_entry_t ipmc_entry;
            memset(&ipmc_entry, 0, sizeof(ipmc_entry));

            ipmc_entry.switch_id = m_switch_id;
            ipmc_entry.vr_id = m_vr_id;

            m_attr.id = SAI_IPMC_ENTRY_ATTR_PACKET_ACTION;
            m_attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
            m_attrs.push_back(m_attr);

            m_attr.id = SAI_IPMC_ENTRY_ATTR_RPF_GROUP_ID;
            m_attr.value.oid = rpfGroupId;
            m_attrs.push_back(m_attr);

            return ipmc_entry;
        }
        sai_nat_entry_t GenNATEntry()
        {
            SWSS_LOG_ENTER();
            m_attrs.clear();

            sai_nat_entry_t nat_entry;

            memset(&nat_entry, 0, sizeof(nat_entry));

            nat_entry.switch_id = m_switch_id;
            nat_entry.vr_id = m_vr_id;

            m_attr.id = SAI_NAT_ENTRY_ATTR_NAT_TYPE;
            m_attr.value.s32 = SAI_NAT_TYPE_NONE;
            m_attrs.push_back(m_attr);

            return nat_entry;
        }
        sai_my_sid_entry_t GenMySIDEntry()
        {
            SWSS_LOG_ENTER();
            m_attrs.clear();

            sai_my_sid_entry_t my_sid_entry;

            memset(&my_sid_entry, 0, sizeof(my_sid_entry));

            my_sid_entry.switch_id = m_switch_id;
            my_sid_entry.vr_id = m_vr_id;

            m_attr.id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
            m_attr.value.s32 = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_E;
            m_attrs.push_back(m_attr);

            return my_sid_entry;
        }
        void SetUp() override
        {
            m_meta = new Meta(std::make_shared<MetaTestSaiInterface>());
            SetupMeta();
        }
        void TearDown() override
        {
            m_attrs.clear();
        }
};

TEST_F(MetaTest, create_duplicate_fdb_entry)
{
    sai_fdb_entry_t fdb_entry = GenFdbEntry();
    sai_status_t status = m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    status = m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
}

TEST_F(MetaTest, remove_nonexistent_fdb_entry)
{
    sai_fdb_entry_t fdb_entry = GenFdbEntry();
    sai_status_t status = m_meta->remove(&fdb_entry);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

namespace
{
    // Redirects swss logger output from syslog for the lifetime of the object.
    class LogCapture
    {
        public:

            LogCapture():
                m_minPrio(swss::Logger::getMinPrio())
            {
                SWSS_LOG_ENTER();

                swss::Logger::setMinPrio(swss::Logger::SWSS_NOTICE);
                swss::Logger::swssOutputNotify("", "STDERR");
                testing::internal::CaptureStderr();
            }

            ~LogCapture()
            {
                SWSS_LOG_ENTER();

                stop();
            }

            std::string stop()
            {
                SWSS_LOG_ENTER();

                if (m_capturing)
                {
                    m_output = testing::internal::GetCapturedStderr();
                    swss::Logger::swssOutputNotify("", "SYSLOG");
                    swss::Logger::setMinPrio(m_minPrio);
                    m_capturing = false;
                }

                return m_output;
            }

        private:

            swss::Logger::Priority m_minPrio;

            bool m_capturing = true;

            std::string m_output;
    };

    // Counts log lines that have the given priority and text.
    size_t countLogLines(
            const std::string& output,
            const std::string& prio,
            const std::string& text)
    {
        SWSS_LOG_ENTER();

        std::istringstream in(output);
        std::string line;
        size_t count = 0;

        while (std::getline(in, line))
        {
            if (line.find(prio + ":-") != std::string::npos && line.find(text) != std::string::npos)
            {
                count++;
            }
        }

        return count;
    }

    // Fails every FDB entry create as if the switch already held the entry.
    class FdbExistsSaiInterface:
        public MetaTestSaiInterface
    {
        public:

            using MetaTestSaiInterface::create;

            virtual sai_status_t create(
                    _In_ const sai_fdb_entry_t*,
                    _In_ uint32_t,
                    _In_ const sai_attribute_t*) override
            {
                SWSS_LOG_ENTER();

                return SAI_STATUS_ITEM_ALREADY_EXISTS;
            }
    };
}

static void sendFdbEvent(
        _In_ Meta& meta,
        _In_ sai_fdb_event_t eventType,
        _In_ const sai_fdb_entry_t& fdbEntry)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_DYNAMIC;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_PACKET_ACTION;
    attrs[1].value.s32 = SAI_PACKET_ACTION_FORWARD;

    sai_fdb_event_notification_data_t data;

    data.event_type = eventType;
    data.fdb_entry = fdbEntry;
    data.attr_count = 2;
    data.attr = attrs;

    meta.meta_sai_on_fdb_event(1, &data);
}

TEST_F(MetaTest, create_duplicate_fdb_entry_logs_error)
{
    sai_fdb_entry_t fdb_entry = GenFdbEntry();
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data()));

    LogCapture capture;
    sai_status_t status = m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    auto output = capture.stop();

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
    EXPECT_EQ(1u, countLogLines(output, "ERROR", "already exists"));
    EXPECT_EQ(0u, countLogLines(output, "NOTICE", "already exists"));
}

TEST_F(MetaTest, create_learned_fdb_entry_logs_notice)
{
    sai_fdb_entry_t fdb_entry = GenFdbEntry();
    sendFdbEvent(*m_meta, SAI_FDB_EVENT_LEARNED, fdb_entry);

    LogCapture capture;
    sai_status_t status = m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    auto output = capture.stop();

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
    EXPECT_EQ(1u, countLogLines(output, "NOTICE", "already exists"));
    EXPECT_EQ(0u, countLogLines(output, "ERROR", ""));
}

TEST_F(MetaTest, create_duplicate_fdb_entry_after_learn_and_set_logs_error)
{
    sai_fdb_entry_t fdb_entry = GenFdbEntry();
    sendFdbEvent(*m_meta, SAI_FDB_EVENT_LEARNED, fdb_entry);

    sai_attribute_t attr;
    attr.id = SAI_FDB_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_FORWARD;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->set(&fdb_entry, &attr));

    LogCapture capture;
    sai_status_t status = m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    auto output = capture.stop();

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
    EXPECT_EQ(1u, countLogLines(output, "ERROR", "already exists"));
    EXPECT_EQ(0u, countLogLines(output, "NOTICE", "already exists"));
}

TEST_F(MetaTest, create_duplicate_fdb_entry_after_learn_aged_logs_error)
{
    sai_fdb_entry_t fdb_entry = GenFdbEntry();
    sendFdbEvent(*m_meta, SAI_FDB_EVENT_LEARNED, fdb_entry);
    sendFdbEvent(*m_meta, SAI_FDB_EVENT_AGED, fdb_entry);
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data()));

    LogCapture capture;
    sai_status_t status = m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    auto output = capture.stop();

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
    EXPECT_EQ(1u, countLogLines(output, "ERROR", "already exists"));
    EXPECT_EQ(0u, countLogLines(output, "NOTICE", "already exists"));
}

TEST_F(MetaTest, create_duplicate_fdb_entry_after_learn_removed_logs_error)
{
    sai_fdb_entry_t fdb_entry = GenFdbEntry();
    sendFdbEvent(*m_meta, SAI_FDB_EVENT_LEARNED, fdb_entry);
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->remove(&fdb_entry));
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data()));

    LogCapture capture;
    sai_status_t status = m_meta->create(&fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    auto output = capture.stop();

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
    EXPECT_EQ(1u, countLogLines(output, "ERROR", "already exists"));
    EXPECT_EQ(0u, countLogLines(output, "NOTICE", "already exists"));
}

TEST_F(MetaTest, remove_nonexistent_fdb_entry_logs_error)
{
    sai_fdb_entry_t fdb_entry = GenFdbEntry();

    LogCapture capture;
    sai_status_t status = m_meta->remove(&fdb_entry);
    auto output = capture.stop();

    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
    EXPECT_EQ(1u, countLogLines(output, "ERROR", "doesn't exist"));
}

TEST_F(MetaTest, create_duplicate_neigh_entry_logs_error)
{
    sai_neighbor_entry_t neigh_entry = GenNeighEntry();
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(&neigh_entry, (uint32_t)m_attrs.size(), m_attrs.data()));

    LogCapture capture;
    sai_status_t status = m_meta->create(&neigh_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    auto output = capture.stop();

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
    EXPECT_EQ(1u, countLogLines(output, "ERROR", "already exists"));
}

TEST(Meta, create_fdb_entry_exists_in_implementation_logs_notice)
{
    Meta meta(std::make_shared<FdbExistsSaiInterface>());

    sai_object_id_t switchId = SAI_NULL_OBJECT_ID;
    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, meta.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = SAI_NULL_OBJECT_ID;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = VLAN_ID;

    EXPECT_EQ(SAI_STATUS_SUCCESS, meta.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_fdb_entry_t fdb_entry;
    memset(&fdb_entry, 0, sizeof(fdb_entry));
    fdb_entry.switch_id = switchId;
    fdb_entry.bv_id = vlanId;

    attr.id = SAI_FDB_ENTRY_ATTR_TYPE;
    attr.value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;

    LogCapture capture;
    sai_status_t status = meta.create(&fdb_entry, 1, &attr);
    auto output = capture.stop();

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
    EXPECT_EQ(1u, countLogLines(output, "NOTICE", "create status: SAI_STATUS_ITEM_ALREADY_EXISTS"));
    EXPECT_EQ(0u, countLogLines(output, "ERROR", ""));

    // the failed create left no entry behind
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, meta.remove(&fdb_entry));
}

TEST_F(MetaTest, create_duplicate_mcast_fdb_entry)
{
    sai_mcast_fdb_entry_t mcast_fdb_entry = GenMcastFdbEntry();
    sai_status_t status = m_meta->create(&mcast_fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    status = m_meta->create(&mcast_fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
}

TEST_F(MetaTest, create_mcast_fdb_entry_with_nonexistent_vlan)
{
    sai_status_t status = m_meta->remove(SAI_OBJECT_TYPE_VLAN, m_vlan_id);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    sai_mcast_fdb_entry_t mcast_fdb_entry = GenMcastFdbEntry();
    status = m_meta->create(&mcast_fdb_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, remove_nonexistent_mcast_fdb_entry)
{
    sai_mcast_fdb_entry_t mcast_fdb_entry = GenMcastFdbEntry();
    sai_status_t status = m_meta->remove(&mcast_fdb_entry);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, create_duplicate_neigh_entry)
{
    sai_neighbor_entry_t neigh_entry = GenNeighEntry();
    sai_status_t status = m_meta->create(&neigh_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    status = m_meta->create(&neigh_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
}

TEST_F(MetaTest, create_neigh_entry_with_nonexistent_rif)
{
    // GenNeighEntry() is responsible for creating the RIF, so we must call it before trying to remove the RIF
    sai_neighbor_entry_t neigh_entry = GenNeighEntry();
    sai_status_t status = m_meta->remove(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_rif_id);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    status = m_meta->create(&neigh_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, remove_nonexistent_neigh_entry)
{
    sai_neighbor_entry_t neigh_entry = GenNeighEntry();
    sai_status_t status = m_meta->remove(&neigh_entry);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, create_duplicate_route_entry)
{
    sai_route_entry_t route_entry = GenRouteEntry();
    sai_status_t status = m_meta->create(&route_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    status = m_meta->create(&route_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
}

TEST_F(MetaTest, remove_nonexistent_route_entry)
{
    sai_route_entry_t route_entry = GenRouteEntry();
    sai_status_t status = m_meta->remove(&route_entry);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, create_duplicate_l2mc_entry)
{
    sai_l2mc_entry_t l2mc_entry = GenL2MCEntry();
    sai_status_t status = m_meta->create(&l2mc_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    status = m_meta->create(&l2mc_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
}

TEST_F(MetaTest, create_l2mc_entry_with_nonexistent_vlan)
{
    sai_status_t status = m_meta->remove(SAI_OBJECT_TYPE_VLAN, m_vlan_id);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    sai_l2mc_entry_t l2mc_entry = GenL2MCEntry();
    status = m_meta->create(&l2mc_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, remove_nonexistent_l2mc_entry)
{
    sai_l2mc_entry_t l2mc_entry = GenL2MCEntry();
    sai_status_t status = m_meta->remove(&l2mc_entry);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, create_duplicate_ipmc_entry)
{
    sai_ipmc_entry_t ipmc_entry = GenIPMCEntry();
    sai_status_t status = m_meta->create(&ipmc_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    status = m_meta->create(&ipmc_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
}

TEST_F(MetaTest, create_ipmc_entry_with_nonexistent_vr)
{
    sai_status_t status = m_meta->remove(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_vr_id);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    sai_ipmc_entry_t ipmc_entry = GenIPMCEntry();
    status = m_meta->create(&ipmc_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, remove_nonexistent_ipmc_entry)
{
    sai_ipmc_entry_t ipmc_entry = GenIPMCEntry();
    sai_status_t status = m_meta->remove(&ipmc_entry);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, create_duplicate_nat_entry)
{
    sai_nat_entry_t nat_entry = GenNATEntry();
    sai_status_t status = m_meta->create(&nat_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    status = m_meta->create(&nat_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
}

TEST_F(MetaTest, create_nat_entry_with_nonexistent_vr)
{
    sai_status_t status = m_meta->remove(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_vr_id);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    sai_nat_entry_t nat_entry = GenNATEntry();
    status = m_meta->create(&nat_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, remove_nonexistent_nat_entry)
{
    sai_nat_entry_t nat_entry = GenNATEntry();
    sai_status_t status = m_meta->remove(&nat_entry);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, create_duplicate_my_sid_entry)
{
    sai_my_sid_entry_t my_sid_entry = GenMySIDEntry();
    sai_status_t status = m_meta->create(&my_sid_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    status = m_meta->create(&my_sid_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, status);
}

TEST_F(MetaTest, create_my_sid_entry_with_nonexistent_vr)
{
    sai_status_t status = m_meta->remove(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_vr_id);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    sai_my_sid_entry_t my_sid_entry = GenMySIDEntry();
    status = m_meta->create(&my_sid_entry, (uint32_t)m_attrs.size(), m_attrs.data());
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, remove_nonexistent_my_sid_entry)
{
    sai_my_sid_entry_t my_sid_entry = GenMySIDEntry();
    sai_status_t status = m_meta->remove(&my_sid_entry);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

TEST_F(MetaTest, remove_nonexistent_generic_object)
{
    sai_attribute_t attr;
    sai_object_id_t vlan_id;
    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 99;

    sai_status_t status = m_meta->create(SAI_OBJECT_TYPE_VLAN, &vlan_id, m_switch_id, 1, &attr);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    status = m_meta->remove(SAI_OBJECT_TYPE_VLAN, vlan_id);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    status = m_meta->remove(SAI_OBJECT_TYPE_VLAN, vlan_id);
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, status);
}

static void fill_chardata(
        _Out_ sai_attribute_t& attr,
        _In_ sai_attr_id_t id,
        _In_ size_t length,
        _In_ char character)
{
    SWSS_LOG_ENTER();

    memset(&attr, 0, sizeof(attr));

    attr.id = id;
    memset(attr.value.chardata, character, length);
}

TEST_F(MetaTest, chardata_generic_validation)
{
    SWSS_LOG_ENTER();

    CreatePort();

    sai_attribute_t mirror[3]{};

    mirror[0].id = SAI_MIRROR_SESSION_ATTR_TYPE;
    mirror[0].value.s32 = SAI_MIRROR_SESSION_TYPE_LOCAL;

    mirror[1].id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
    mirror[1].value.oid = m_port_id;

    fill_chardata(mirror[2], SAI_MIRROR_SESSION_ATTR_LABEL, 31, 'a');

    sai_object_id_t mirror_id = SAI_NULL_OBJECT_ID;

    // A 31-character label fits in the buffer.
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_MIRROR_SESSION, &mirror_id, m_switch_id, 3, mirror));

    fill_chardata(mirror[2], SAI_MIRROR_SESSION_ATTR_LABEL, 32, 'b');

    // All 32 bytes are valid when none of them is NUL.
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->set(SAI_OBJECT_TYPE_MIRROR_SESSION, mirror_id, &mirror[2]));

    fill_chardata(mirror[2], SAI_MIRROR_SESSION_ATTR_LABEL, 1, '\x01');

    // A non-printable byte is rejected.
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m_meta->set(SAI_OBJECT_TYPE_MIRROR_SESSION, mirror_id, &mirror[2]));
}

TEST_F(MetaTest, chardata_hostif_name)
{
    SWSS_LOG_ENTER();

    CreatePort();

    sai_attribute_t hostif[3]{};

    hostif[0].id = SAI_HOSTIF_ATTR_TYPE;
    hostif[0].value.s32 = SAI_HOSTIF_TYPE_NETDEV;

    hostif[1].id = SAI_HOSTIF_ATTR_OBJ_ID;
    hostif[1].value.oid = m_port_id;

    fill_chardata(hostif[2], SAI_HOSTIF_ATTR_NAME, 15, 'h');

    sai_object_id_t hostif_id = SAI_NULL_OBJECT_ID;

    // 15 characters leave room for the NUL in the 16-byte name.
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_HOSTIF, &hostif_id, m_switch_id, 3, hostif));

    fill_chardata(hostif[2], SAI_HOSTIF_ATTR_NAME, 16, 'h');

    // 16 characters leave no room for the NUL.
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m_meta->create(SAI_OBJECT_TYPE_HOSTIF, &hostif_id, m_switch_id, 3, hostif));

    fill_chardata(hostif[2], SAI_HOSTIF_ATTR_NAME, 0, 'h');

    // An empty name is rejected.
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m_meta->create(SAI_OBJECT_TYPE_HOSTIF, &hostif_id, m_switch_id, 3, hostif));
}

TEST_F(MetaTest, chardata_genetlink_multicast_group_name)
{
    SWSS_LOG_ENTER();

    sai_attribute_t genetlink[3]{};

    genetlink[0].id = SAI_HOSTIF_ATTR_TYPE;
    genetlink[0].value.s32 = SAI_HOSTIF_TYPE_GENETLINK;

    fill_chardata(genetlink[1], SAI_HOSTIF_ATTR_NAME, 4, 'n');
    fill_chardata(genetlink[2], SAI_HOSTIF_ATTR_GENETLINK_MCGRP_NAME, 15, 'g');

    sai_object_id_t hostif_id = SAI_NULL_OBJECT_ID;

    // 15 characters leave room for the NUL in the 16-byte group name.
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_meta->create(SAI_OBJECT_TYPE_HOSTIF, &hostif_id, m_switch_id, 3, genetlink));

    fill_chardata(genetlink[2], SAI_HOSTIF_ATTR_GENETLINK_MCGRP_NAME, 16, 'g');

    // 16 characters leave no room for the NUL in the group name.
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m_meta->create(SAI_OBJECT_TYPE_HOSTIF, &hostif_id, m_switch_id, 3, genetlink));

    fill_chardata(genetlink[2], SAI_HOSTIF_ATTR_GENETLINK_MCGRP_NAME, 0, 'g');

    // An empty group name is rejected.
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m_meta->create(SAI_OBJECT_TYPE_HOSTIF, &hostif_id, m_switch_id, 3, genetlink));
}

TEST(Meta, initialize)
{
    Meta m(std::make_shared<DummySaiInterface>());

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.apiInitialize(0, 0));
}

TEST(Meta, uninitialize)
{
    Meta m(std::make_shared<DummySaiInterface>());

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.apiUninitialize());
}

TEST(Meta, quad_mcast_fdb_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_object_id_t l2mcGroupId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_L2MC_GROUP, &l2mcGroupId, switchId, 0, 0));

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_MCAST_FDB_ENTRY_ATTR_GROUP_ID;
    attrs[0].value.oid = l2mcGroupId;

    attrs[1].id = SAI_MCAST_FDB_ENTRY_ATTR_PACKET_ACTION;
    attrs[1].value.s32 = SAI_PACKET_ACTION_FORWARD;

    sai_mcast_fdb_entry_t e;

    memset(&e, 0, sizeof(e));

    e.bv_id = vlanId;
    e.switch_id = switchId;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(&e, 2, attrs));

    attr.id = SAI_MCAST_FDB_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_DROP;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(&e, &attr));

    // The dummy implementation leaves get output values unchanged.
    sai_attribute_t getAttr = {};
    getAttr.id = SAI_MCAST_FDB_ENTRY_ATTR_GROUP_ID;
    getAttr.value.oid = l2mcGroupId;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(&e, 1, &getAttr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(&e));
}

TEST(Meta, quad_l2mc_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_object_id_t l2mcGroupId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_L2MC_GROUP, &l2mcGroupId, switchId, 0, 0));


    attr.id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_FORWARD;

    sai_l2mc_entry_t e;

    memset(&e, 0, sizeof(e));

    e.bv_id = vlanId;
    e.switch_id = switchId;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(&e, 1, &attr));

    attr.id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_DROP;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(&e, &attr));

    attr.id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(&e, 1, &attr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(&e));
}

TEST(Meta, quad_inseg_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    attr.id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_FORWARD;

    sai_inseg_entry_t e;

    memset(&e, 0, sizeof(e));

    e.switch_id = switchId;
    e.label = 1;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(&e, 1, &attr));

    attr.id = SAI_INSEG_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_DROP;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(&e, &attr));

    attr.id = SAI_INSEG_ENTRY_ATTR_PACKET_ACTION;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(&e, 1, &attr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(&e));
}

TEST(Meta, quad_nat_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    attr.id = SAI_NAT_ENTRY_ATTR_NAT_TYPE;
    attr.value.s32 = SAI_NAT_TYPE_NONE;

    sai_nat_entry_t e;

    memset(&e, 0, sizeof(e));

    e.switch_id = switchId;
    e.vr_id = vrId;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(&e, 1, &attr));

    attr.id = SAI_NAT_ENTRY_ATTR_NAT_TYPE;
    attr.value.s32 = SAI_NAT_TYPE_NONE;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(&e, &attr));

    attr.id = SAI_NAT_ENTRY_ATTR_NAT_TYPE;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(&e, 1, &attr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(&e));
}

TEST(Meta, quad_impc_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t rpfGroupId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_RPF_GROUP, &rpfGroupId, switchId, 0, &attr));

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_IPMC_ENTRY_ATTR_PACKET_ACTION;
    attrs[0].value.s32 = SAI_PACKET_ACTION_FORWARD;

    attrs[1].id = SAI_IPMC_ENTRY_ATTR_RPF_GROUP_ID;
    attrs[1].value.oid = rpfGroupId;

    sai_ipmc_entry_t e;

    memset(&e, 0, sizeof(e));

    e.switch_id = switchId;
    e.vr_id = vrId;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(&e, 2, attrs));

    attr.id = SAI_IPMC_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_DROP;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(&e, &attr));

    // The dummy implementation leaves get output values unchanged.
    sai_attribute_t getAttr = {};
    getAttr.id = SAI_IPMC_ENTRY_ATTR_RPF_GROUP_ID;
    getAttr.value.oid = rpfGroupId;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(&e, 1, &getAttr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(&e));
}

TEST(Meta, flushFdbEntries)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 0, 0));

    EXPECT_NE(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 10000, 0));

    EXPECT_NE(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 1, 0));

    EXPECT_NE(SAI_STATUS_SUCCESS, m.flushFdbEntries(0, 0, 0));

    attr.id = 10000;

    EXPECT_NE(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 1, &attr));

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_FDB_FLUSH_ATTR_ENTRY_TYPE;
    attrs[0].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_ALL;

    attrs[1].id = SAI_FDB_FLUSH_ATTR_ENTRY_TYPE;
    attrs[1].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_ALL;

    EXPECT_NE(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 2, attrs));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 1, attrs));

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.flushFdbEntries(0x21000000000001, 1, attrs));
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.flushFdbEntries(0x21000000000000, 1, attrs));

    // SAI_FDB_FLUSH_ENTRY_TYPE attribute out of range

    attrs[0].value.s32 = 1000;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.flushFdbEntries(switchId, 1, attrs));

    // test flush with vlan

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    attrs[0].id = SAI_FDB_FLUSH_ATTR_ENTRY_TYPE;
    attrs[0].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_ALL;

    attrs[1].id = SAI_FDB_FLUSH_ATTR_BV_ID;
    attrs[1].value.oid = vlanId;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 2, attrs));

    // test dynamic flush

    attrs[0].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_DYNAMIC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 2, attrs));

    // test static flush

    attrs[0].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_STATIC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.flushFdbEntries(switchId, 2, attrs));
}

TEST(Meta, meta_warm_boot_notify)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    m.meta_warm_boot_notify();
}

TEST(Meta, meta_init_db)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    m.meta_init_db();
}

TEST(Meta, dump)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    m.dump();
}

TEST(Meta, objectTypeGetAvailability)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    EXPECT_NE(SAI_STATUS_SUCCESS, m.objectTypeGetAvailability(0, SAI_OBJECT_TYPE_NULL, 0, nullptr, nullptr));

    EXPECT_NE(SAI_STATUS_SUCCESS, m.objectTypeGetAvailability(switchId, SAI_OBJECT_TYPE_NULL, 0, nullptr, nullptr));

    attr.id = SAI_DEBUG_COUNTER_ATTR_TYPE;
    attr.value.s32 = SAI_DEBUG_COUNTER_TYPE_PORT_IN_DROP_REASONS;

    uint64_t count;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.objectTypeGetAvailability(switchId, SAI_OBJECT_TYPE_DEBUG_COUNTER, 1, &attr, &count));

    // invalid attribute

    attr.id = 100000;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.objectTypeGetAvailability(switchId, SAI_OBJECT_TYPE_DEBUG_COUNTER, 1, &attr, &count));

    // defined multiple times

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_DEBUG_COUNTER_ATTR_TYPE;
    attrs[0].value.s32 = SAI_DEBUG_COUNTER_TYPE_PORT_IN_DROP_REASONS;

    attrs[1].id = SAI_DEBUG_COUNTER_ATTR_TYPE;
    attrs[1].value.s32 = SAI_DEBUG_COUNTER_TYPE_PORT_IN_DROP_REASONS;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.objectTypeGetAvailability(switchId, SAI_OBJECT_TYPE_DEBUG_COUNTER, 2, attrs, &count));

    // enum not on allowed list

    attr.id = SAI_DEBUG_COUNTER_ATTR_TYPE;
    attr.value.s32 = 10000;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.objectTypeGetAvailability(switchId, SAI_OBJECT_TYPE_DEBUG_COUNTER, 1, &attr, &count));

    // not resource type

    attr.id = SAI_DEBUG_COUNTER_ATTR_BIND_METHOD;
    attr.value.s32 = 0;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.objectTypeGetAvailability(switchId, SAI_OBJECT_TYPE_DEBUG_COUNTER, 1, &attr, &count));
}

TEST(Meta, queryAttributeCapability)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_attr_capability_t cap;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.queryAttributeCapability(switchId, SAI_OBJECT_TYPE_ACL_ENTRY, SAI_ACL_ENTRY_ATTR_TABLE_ID, &cap));

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.queryAttributeCapability(switchId, SAI_OBJECT_TYPE_ACL_ENTRY, 100000, &cap));
}

TEST(Meta, queryAttributeEnumValuesCapability)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_s32_list_t list;

    int32_t vals[2];

    list.count = 2;
    list.list = vals;

    vals[0] = 0;
    vals[1] = 100000;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.queryAttributeEnumValuesCapability(switchId, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_SWITCHING_MODE, &list));

    // set count without list;

    list.list = nullptr;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.queryAttributeEnumValuesCapability(switchId, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_SWITCHING_MODE, &list));

    // non enum attribute

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.queryAttributeEnumValuesCapability(switchId, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_BCAST_CPU_FLOOD_ENABLE, &list));

    // invalid attribute

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.queryAttributeEnumValuesCapability(switchId, SAI_OBJECT_TYPE_SWITCH, 10000, &list));
}

TEST(Meta, queryStatsCapability)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_stat_capability_list_t queue_stats_capability;
    sai_stat_capability_t stat_initializer;
    stat_initializer.stat_enum = 0;
    stat_initializer.stat_modes = 0;
    std::vector<sai_stat_capability_t> qstat_cap_list(20, stat_initializer);
    queue_stats_capability.count = 15;
    queue_stats_capability.list = qstat_cap_list.data();


    EXPECT_EQ(SAI_STATUS_SUCCESS, m.queryStatsCapability(switchId, SAI_OBJECT_TYPE_QUEUE, &queue_stats_capability));

    queue_stats_capability.list = nullptr;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.queryStatsCapability(switchId, SAI_OBJECT_TYPE_QUEUE, &queue_stats_capability));

}

TEST(Meta, queryStatsStCapability)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_stat_st_capability_list_t queue_stats_capability;
    sai_stat_st_capability_t stat_initializer;
    stat_initializer.capability.stat_enum = 0;
    stat_initializer.capability.stat_modes = 0;
    stat_initializer.minimal_polling_interval = 0;
    std::vector<sai_stat_st_capability_t> qstat_cap_list(20, stat_initializer);
    queue_stats_capability.count = 15;
    queue_stats_capability.list = qstat_cap_list.data();

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.queryStatsStCapability(switchId, SAI_OBJECT_TYPE_QUEUE, &queue_stats_capability));

    queue_stats_capability.list = nullptr;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.queryStatsStCapability(switchId, SAI_OBJECT_TYPE_QUEUE, &queue_stats_capability));
}

TEST(Meta, meta_validate_stats)
{
    MockMeta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_stat_id_t counter_ids[2];

    counter_ids[0] = SAI_VLAN_STAT_IN_OCTETS;
    counter_ids[1] = SAI_VLAN_STAT_IN_PACKETS;

    uint64_t counters[2];

    m.meta_unittests_enable(true);

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.call_meta_validate_stats(SAI_OBJECT_TYPE_VLAN, vlanId, 2, counter_ids, counters, SAI_STATS_MODE_READ));

    // invalid mode

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.call_meta_validate_stats(SAI_OBJECT_TYPE_VLAN, vlanId, 2, counter_ids, counters, (sai_stats_mode_t)7));
#pragma GCC diagnostic pop

    // invalid counter

    counter_ids[0] = 10000;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.call_meta_validate_stats(SAI_OBJECT_TYPE_VLAN, vlanId, 2, counter_ids, counters, SAI_STATS_MODE_READ));

    // object with no stats

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.call_meta_validate_stats(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, vrId, 2, counter_ids, counters, SAI_STATS_MODE_READ));
}

TEST(Meta, quad_generic_programmable_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    std::string table_name = "test_table";
    std::string json_value = "test_json";

    sai_attribute_t attrs[2];
    attrs[0].id = SAI_GENERIC_PROGRAMMABLE_ATTR_OBJECT_NAME;
    attrs[0].value.s8list.count = (uint32_t)table_name.size();
    attrs[0].value.s8list.list = (int8_t *)const_cast<char *>(table_name.c_str());

    attrs[1].id = SAI_GENERIC_PROGRAMMABLE_ATTR_ENTRY;
    attrs[1].value.s8list.count = (uint32_t)json_value.size();
    attrs[1].value.s8list.list = (int8_t *)const_cast<char *>(json_value.c_str());

    sai_object_id_t objId = 0;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_GENERIC_PROGRAMMABLE, &objId, switchId, 2, attrs));

    attr.id = SAI_GENERIC_PROGRAMMABLE_ATTR_ENTRY;
    attr.value.s8list.count = (uint32_t)json_value.size();
    attr.value.s8list.list = (int8_t *)const_cast<char *>(json_value.c_str());
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(SAI_OBJECT_TYPE_GENERIC_PROGRAMMABLE, objId, &attr));

    attr.id = SAI_GENERIC_PROGRAMMABLE_ATTR_ENTRY;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(SAI_OBJECT_TYPE_GENERIC_PROGRAMMABLE, objId, 1, &attr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(SAI_OBJECT_TYPE_GENERIC_PROGRAMMABLE, objId));
}


TEST(Meta, quad_my_sid_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
    attrs[0].value.s32 = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_E;

    sai_my_sid_entry_t e;

    memset(&e, 0, sizeof(e));

    e.switch_id = switchId;
    e.vr_id = vrId;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(&e, 1, attrs));

    attr.id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
    attr.value.s32 = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_X;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(&e, &attr));

    attr.id = SAI_MCAST_FDB_ENTRY_ATTR_GROUP_ID;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(&e, 1, &attr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(&e));
}

TEST(Meta, quad_bulk_route_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    // create

    sai_route_entry_t e[2];

    memset(e, 0, sizeof(e));

    e[0].switch_id = switchId;
    e[1].switch_id = switchId;

    e[0].vr_id = vrId;
    e[1].vr_id = vrId;

    e[0].destination.addr.ip4 = 1;
    e[1].destination.addr.ip4 = 2;

    uint32_t attr_count[2];

    attr_count[0] = 0;
    attr_count[1] = 0;

    sai_attribute_t list1[2];
    sai_attribute_t list2[2];

    std::vector<const sai_attribute_t*> alist;

    alist.push_back(list1);
    alist.push_back(list2);

    const sai_attribute_t **attr_list = alist.data();

    sai_status_t statuses[2];

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkCreate(2, e, attr_count, attr_list, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // set

    sai_attribute_t setlist[2];

    setlist[0].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    setlist[0].value.s32 = SAI_PACKET_ACTION_DROP;

    setlist[1].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    setlist[1].value.s32 = SAI_PACKET_ACTION_DROP;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkSet(2, e, setlist, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // remove

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkRemove(2, e, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));
}

sai_object_id_t create_port(
        _In_ Meta &m,
        _In_ sai_object_id_t switch_id)
{
    SWSS_LOG_ENTER();
    sai_object_id_t port;

    static uint32_t id = 1;
    id++;
    sai_attribute_t attrs[9] = { };

    uint32_t list[1] = { id };

    attrs[0].id = SAI_PORT_ATTR_HW_LANE_LIST;
    attrs[0].value.u32list.count = 1;
    attrs[0].value.u32list.list = list;

    attrs[1].id = SAI_PORT_ATTR_SPEED;
    attrs[1].value.u32 = 10000;

    auto status = m.create(SAI_OBJECT_TYPE_PORT, &port, switch_id, 2, attrs);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    return port;
}

sai_object_id_t create_rif(
        _In_ Meta &m,
        _In_ sai_object_id_t switch_id,
        _In_ sai_object_id_t port_id,
        _In_ sai_object_id_t vr_id)
{
    SWSS_LOG_ENTER();
    sai_object_id_t rif;

    sai_attribute_t attrs[9] = { };

    attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
    attrs[0].value.oid = vr_id;

    attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    attrs[1].value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;

    attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
    attrs[2].value.oid = port_id;

    auto status = m.create(SAI_OBJECT_TYPE_ROUTER_INTERFACE, &rif, switch_id, 3, attrs);
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);

    return rif;
}

TEST(Meta, quad_bulk_neighbor_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    sai_object_id_t portId = create_port(m, switchId);
    sai_object_id_t rifId = create_rif(m, switchId, portId, vrId);

    // create

    sai_neighbor_entry_t e[2];

    memset(e, 0, sizeof(e));

    e[0].switch_id = switchId;
    e[1].switch_id = switchId;

    e[0].ip_address.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    e[0].ip_address.addr.ip4 = htonl(0x0a00000e);
    e[1].ip_address.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    e[1].ip_address.addr.ip4 = htonl(0x0a00000f);

    e[0].rif_id = rifId;
    e[1].rif_id = rifId;

    uint32_t attr_count[2];

    attr_count[0] = 2;
    attr_count[1] = 2;

    sai_attribute_t list1[2];
    sai_attribute_t list2[2];
    sai_mac_t mac1 = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    sai_mac_t mac2 = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};

    list1[0].id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
    memcpy(list1[0].value.mac, mac1, 6);
    list1[1].id = SAI_NEIGHBOR_ENTRY_ATTR_PACKET_ACTION;
    list1[1].value.s32 = SAI_PACKET_ACTION_FORWARD;

    list2[0].id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
    memcpy(list2[0].value.mac, mac2, 6);
    list2[1].id = SAI_NEIGHBOR_ENTRY_ATTR_PACKET_ACTION;
    list2[1].value.s32 = SAI_PACKET_ACTION_FORWARD;

    std::vector<const sai_attribute_t*> alist;

    alist.push_back(list1);
    alist.push_back(list2);

    const sai_attribute_t **attr_list = alist.data();

    sai_status_t statuses[2];

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkCreate(2, e, attr_count, attr_list, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // set
    sai_attribute_t setlist[2];

    setlist[0].id = SAI_NEIGHBOR_ENTRY_ATTR_PACKET_ACTION;
    setlist[0].value.s32 = SAI_PACKET_ACTION_FORWARD;

    setlist[1].id = SAI_NEIGHBOR_ENTRY_ATTR_PACKET_ACTION;
    setlist[1].value.s32 = SAI_PACKET_ACTION_FORWARD;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkSet(2, e, setlist, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // remove
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkRemove(2, e, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

}

TEST(Meta, quad_bulk_nat_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    // create

    sai_nat_entry_t e[2];

    memset(e, 0, sizeof(e));

    e[0].switch_id = switchId;
    e[1].switch_id = switchId;

    e[0].vr_id = vrId;
    e[1].vr_id = vrId;

    e[0].nat_type = SAI_NAT_TYPE_SOURCE_NAT;
    e[1].nat_type = SAI_NAT_TYPE_DESTINATION_NAT;

    uint32_t attr_count[2];

    attr_count[0] = 0;
    attr_count[1] = 0;

    sai_attribute_t list1[2];
    sai_attribute_t list2[2];

    std::vector<const sai_attribute_t*> alist;

    alist.push_back(list1);
    alist.push_back(list2);

    const sai_attribute_t **attr_list = alist.data();

    sai_status_t statuses[2];

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkCreate(2, e, attr_count, attr_list, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // set

    sai_attribute_t setlist[2];

    setlist[0].id = SAI_NAT_ENTRY_ATTR_NAT_TYPE;
    setlist[0].value.s32 = SAI_NAT_TYPE_NONE;

    setlist[1].id = SAI_NAT_ENTRY_ATTR_NAT_TYPE;
    setlist[1].value.s32 = SAI_NAT_TYPE_NONE;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkSet(2, e, setlist, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // remove

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkRemove(2, e, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));
}

TEST(Meta, getStats)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_stat_id_t counter_ids[2];

    counter_ids[0] = SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS;
    counter_ids[1] = SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS;

    uint64_t counters[2];

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.getStats(SAI_OBJECT_TYPE_SWITCH, switchId, 2, counter_ids, counters));
}

TEST(Meta, getStatsExt)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_stat_id_t counter_ids[2];

    counter_ids[0] = SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS;
    counter_ids[1] = SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS;

    uint64_t counters[2];

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.getStatsExt(SAI_OBJECT_TYPE_SWITCH, switchId, 2, counter_ids, SAI_STATS_MODE_READ, counters));
}

TEST(Meta, clearStats)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_stat_id_t counter_ids[2];

    counter_ids[0] = SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS;
    counter_ids[1] = SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.clearStats(SAI_OBJECT_TYPE_SWITCH, switchId, 2, counter_ids));
}

TEST(Meta, quad_bulk_my_sid_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    // create

    sai_my_sid_entry_t e[2];

    memset(e, 0, sizeof(e));

    e[0].switch_id = switchId;
    e[1].switch_id = switchId;

    e[0].vr_id = vrId;
    e[1].vr_id = vrId;

    e[0].locator_block_len = 1;
    e[1].locator_block_len = 2;

    uint32_t attr_count[2];

    attr_count[0] = 1;
    attr_count[1] = 1;

    sai_attribute_t list1[2];
    sai_attribute_t list2[2];

    list1[0].id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
    list1[0].value.s32 = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_E;

    list2[0].id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
    list2[0].value.s32 = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_E;

    std::vector<const sai_attribute_t*> alist;

    alist.push_back(list1);
    alist.push_back(list2);

    const sai_attribute_t **attr_list = alist.data();

    sai_status_t statuses[2];

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkCreate(2, e, attr_count, attr_list, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // set

    sai_attribute_t setlist[2];

    setlist[0].id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
    setlist[0].value.s32 = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_X;

    setlist[1].id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
    setlist[1].value.s32 = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_X;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkSet(2, e, setlist, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // remove

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkRemove(2, e, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));
}

TEST(Meta, quad_bulk_inseg_entry)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t vlanId = 0;

    attr.id = SAI_VLAN_ATTR_VLAN_ID;
    attr.value.u16 = 2;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VLAN, &vlanId, switchId, 1, &attr));

    sai_object_id_t vrId = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, &vrId, switchId, 0, &attr));

    // create

    sai_inseg_entry_t e[2];

    memset(e, 0, sizeof(e));

    e[0].switch_id = switchId;
    e[1].switch_id = switchId;

    e[0].label = 1;
    e[1].label = 2;

    uint32_t attr_count[2];

    attr_count[0] = 1;
    attr_count[1] = 1;

    sai_attribute_t list1[2];
    sai_attribute_t list2[2];

    list1[0].id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;
    list1[0].value.s32 = SAI_PACKET_ACTION_FORWARD;

    list2[0].id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;
    list2[0].value.s32 = SAI_PACKET_ACTION_FORWARD;

    std::vector<const sai_attribute_t*> alist;

    alist.push_back(list1);
    alist.push_back(list2);

    const sai_attribute_t **attr_list = alist.data();

    sai_status_t statuses[2];

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkCreate(2, e, attr_count, attr_list, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // set

    sai_attribute_t setlist[2];

    setlist[0].id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;
    setlist[0].value.s32 = SAI_PACKET_ACTION_DROP;

    setlist[1].id = SAI_L2MC_ENTRY_ATTR_PACKET_ACTION;
    setlist[1].value.s32 = SAI_PACKET_ACTION_DROP;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkSet(2, e, setlist, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));

    // remove

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.bulkRemove(2, e, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses));
}

TEST(Meta, logSet)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.logSet(SAI_API_SWITCH, SAI_LOG_LEVEL_NOTICE));

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.logSet((sai_api_t)1000, SAI_LOG_LEVEL_NOTICE));

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.logSet(SAI_API_SWITCH, (sai_log_level_t)1000));
#pragma GCC diagnostic pop

}

TEST(Meta, meta_sai_on_switch_shutdown_request)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    m.meta_sai_on_switch_shutdown_request(0);
    m.meta_sai_on_switch_shutdown_request(switchId);
    m.meta_sai_on_switch_shutdown_request(0x21000000000001);
}

TEST(Meta, meta_sai_on_switch_state_change)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    m.meta_sai_on_switch_state_change(0, SAI_SWITCH_OPER_STATUS_UP);
    m.meta_sai_on_switch_state_change(switchId, SAI_SWITCH_OPER_STATUS_UP);
    m.meta_sai_on_switch_state_change(0x21000000000001, SAI_SWITCH_OPER_STATUS_UP);

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
    m.meta_sai_on_switch_state_change(0, (sai_switch_oper_status_t)1000);
    m.meta_sai_on_switch_state_change(switchId, (sai_switch_oper_status_t)1000);
    m.meta_sai_on_switch_state_change(0x21000000000001, (sai_switch_oper_status_t)1000);
#pragma GCC diagnostic pop
}

TEST(Meta, populate)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    swss::TableDump dump;

    dump["SAI_OBJECT_TYPE_ACL_TABLE:oid:0x7000000000626"]["SAI_ACL_TABLE_ATTR_FIELD_ACL_IP_TYPE"] = "true";
    dump["SAI_OBJECT_TYPE_ROUTE_ENTRY:{\"dest\":\"10.0.0.0/32\",\"switch_id\":\"oid:0x21000000000000\",\"vr\":\"oid:0x3000000000022\"}"]
        ["SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID"] = "oid:0x60000000005cf";
    dump["SAI_OBJECT_TYPE_VLAN:oid:0x2600000000002f"]["SAI_VLAN_ATTR_VLAN_ID"] = "2";
    dump["SAI_OBJECT_TYPE_SWITCH:oid:0x21000000000000"]["SAI_SWITCH_ATTR_PORT_LIST"] =
           "2:oid:0x1000000000002,oid:0x1000000000003";
    dump["SAI_OBJECT_TYPE_ACL_ENTRY:oid:0x8000000000635"]["SAI_ACL_ENTRY_ATTR_FIELD_SRC_PORT"] = "oid:0x1000000000003";
    dump["SAI_OBJECT_TYPE_ACL_ENTRY:oid:0x8000000000635"]["SAI_ACL_ENTRY_ATTR_FIELD_OUT_PORTS"] = "2:oid:0x1000000000002,oid:0x1000000000003";
    dump["SAI_OBJECT_TYPE_ACL_ENTRY:oid:0x8000000000635"]["SAI_ACL_ENTRY_ATTR_ACTION_REDIRECT"] = "oid:0x1000000000003";
    dump["SAI_OBJECT_TYPE_ACL_ENTRY:oid:0x8000000000635"]["SAI_ACL_ENTRY_ATTR_ACTION_REDIRECT_LIST"] = "2:oid:0x1000000000002,oid:0x1000000000003";

    m.populate(dump);
}

TEST(Meta, bulkGetClearStats)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());
    EXPECT_EQ(SAI_STATUS_NOT_IMPLEMENTED, m.bulkGetStats(SAI_NULL_OBJECT_ID,
                                                         SAI_OBJECT_TYPE_PORT,
                                                         0,
                                                         nullptr,
                                                         0,
                                                         nullptr,
                                                         SAI_STATS_MODE_BULK_READ,
                                                         nullptr,
                                                         nullptr));
    EXPECT_EQ(SAI_STATUS_NOT_IMPLEMENTED, m.bulkClearStats(SAI_NULL_OBJECT_ID,
                                                           SAI_OBJECT_TYPE_PORT,
                                                           0,
                                                           nullptr,
                                                           0,
                                                           nullptr,
                                                           SAI_STATS_MODE_BULK_CLEAR,
                                                           nullptr));
}

TEST(Meta, quad_ars)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t ars;

    std::vector<sai_attribute_t> attrs;

    attr.id = SAI_ARS_ATTR_MODE;
    attr.value.u32 = SAI_ARS_MODE_FLOWLET_QUALITY;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_IDLE_TIME;
    attr.value.u32 = 100;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_MAX_FLOWS;
    attr.value.u32 = 500;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_MON_ENABLE;
    attr.value.booldata = true;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_SAMPLEPACKET_ENABLE;
    attr.value.oid = SAI_NULL_OBJECT_ID;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_MAX_ALT_MEMEBERS_PER_GROUP;
    attr.value.u32 = 15;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_MAX_PRIMARY_MEMEBERS_PER_GROUP;
    attr.value.u32 = 14;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_PRIMARY_PATH_QUALITY_THRESHOLD;
    attr.value.u32 = 14;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_ALTERNATE_PATH_COST;
    attr.value.u32 = 1;
    attrs.push_back(attr);

    attr.id = SAI_ARS_ATTR_ALTERNATE_PATH_BIAS;
    attr.value.u32 = 1;
    attrs.push_back(attr);

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_ARS, &ars, switchId, (uint32_t)attrs.size(), attrs.data()));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(SAI_OBJECT_TYPE_ARS, ars, (uint32_t)attrs.size(), attrs.data()));

    attr.id = SAI_ARS_ATTR_ALTERNATE_PATH_BIAS;
    attr.value.u32 = 1;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(SAI_OBJECT_TYPE_ARS, ars, &attr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(SAI_OBJECT_TYPE_ARS, ars));
}

TEST(Meta, quad_ars_profile)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    sai_object_id_t ars_profile;

    std::vector<sai_attribute_t> attrs;

    attr.id = SAI_ARS_PROFILE_ATTR_ALGO;
    attr.value.u32 = SAI_ARS_PROFILE_ALGO_EWMA;
    attrs.push_back(attr);

    attr.id = SAI_ARS_PROFILE_ATTR_SAMPLING_INTERVAL;
    attr.value.u32 = 15;
    attrs.push_back(attr);

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_ARS_PROFILE, &ars_profile, switchId, (uint32_t)attrs.size(), attrs.data()));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(SAI_OBJECT_TYPE_ARS_PROFILE, ars_profile, (uint32_t)attrs.size(), attrs.data()));

    attr.id = SAI_ARS_PROFILE_ATTR_ARS_RANDOM_SEED;
    attr.value.u32 = 1;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(SAI_OBJECT_TYPE_ARS_PROFILE, ars_profile, &attr));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(SAI_OBJECT_TYPE_ARS_PROFILE, ars_profile));
}

TEST(Meta, bulkGet)
{
    Meta sai(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t oids[1] = {0};
    uint32_t attrcount[1] = {0};
    sai_attribute_t* attrs[1] = {0};
    sai_status_t statuses[1] = {0};

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER,
            sai.bulkGet(
                SAI_OBJECT_TYPE_PORT,
                1,
                oids,
                attrcount,
                attrs,
                SAI_BULK_OP_ERROR_MODE_STOP_ON_ERROR,
                statuses));
}

TEST(Meta, remove_flow_entry)
{
    Meta sai(std::make_shared<MetaTestSaiInterface>());

    sai_flow_entry_t* e = nullptr;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, sai.remove(e));
}

TEST(Meta, remove_meter_bucket_entry)
{
    Meta sai(std::make_shared<MetaTestSaiInterface>());

    sai_meter_bucket_entry_t* e = nullptr;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, sai.remove(e));
}

TEST(Meta, remove_prefix_compression_entry)
{
    Meta sai(std::make_shared<MetaTestSaiInterface>());

    sai_prefix_compression_entry_t* e = nullptr;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, sai.remove(e));
}

TEST(Meta, isPortObjectIdValid)
{
    EXPECT_EQ(Meta::isPortObjectIdValid(SAI_OBJECT_TYPE_PORT), true);
    EXPECT_EQ(Meta::isPortObjectIdValid(SAI_OBJECT_TYPE_BRIDGE_PORT), true);
    EXPECT_EQ(Meta::isPortObjectIdValid(SAI_OBJECT_TYPE_LAG), true);

    EXPECT_EQ(Meta::isPortObjectIdValid(SAI_OBJECT_TYPE_TUNNEL),false);
    EXPECT_EQ(Meta::isPortObjectIdValid(SAI_OBJECT_TYPE_NULL), false);
    EXPECT_EQ(Meta::isPortObjectIdValid(SAI_OBJECT_TYPE_VLAN), false);
}

TEST(Meta, getValidPortObjectTypes)
{
    auto v = Meta::getValidPortObjectTypes();

    EXPECT_EQ(v.size(), 3);

    auto s = boost::algorithm::join(v, ",");

    EXPECT_EQ(s, "PORT,LAG,BRIDGE_PORT");
}

TEST(Meta, validate_uint32_range_on_create)
{
    SWSS_LOG_ENTER();

    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switch_id = 0;
    sai_attribute_t attr[2];

    // Create switch first
    attr[0].id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr[0].value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switch_id, SAI_NULL_OBJECT_ID, 1, attr));

    // Use SAI_ACL_RANGE_ATTR_LIMIT which is UINT32_RANGE with CREATE_ONLY flag
    sai_object_id_t acl_range_id;

    // Test case 1: Valid range (min <= max) during CREATE
    attr[0].id = SAI_ACL_RANGE_ATTR_TYPE;
    attr[0].value.s32 = SAI_ACL_RANGE_TYPE_L4_DST_PORT_RANGE;
    attr[1].id = SAI_ACL_RANGE_ATTR_LIMIT;
    attr[1].value.u32range.min = 1024;
    attr[1].value.u32range.max = 65535;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_ACL_RANGE, &acl_range_id, switch_id, 2, attr));

    // Test case 2: Valid range with equal values (min == max)
    attr[1].value.u32range.min = 8472;
    attr[1].value.u32range.max = 8472;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_ACL_RANGE, &acl_range_id, switch_id, 2, attr));

    // Test case 3: Invalid range (min > max) - should fail validation
    attr[1].value.u32range.min = 65535;
    attr[1].value.u32range.max = 1024;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.create(SAI_OBJECT_TYPE_ACL_RANGE, &acl_range_id, switch_id, 2, attr));

    // Test case 4: Invalid range with large difference (min > max)
    attr[1].value.u32range.min = 4294967295;
    attr[1].value.u32range.max = 0;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.create(SAI_OBJECT_TYPE_ACL_RANGE, &acl_range_id, switch_id, 2, attr));

    // Test case 5: Valid range at boundaries
    attr[1].value.u32range.min = 0;
    attr[1].value.u32range.max = 4294967295;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_ACL_RANGE, &acl_range_id, switch_id, 2, attr));
}

// Comprehensive test for all meta validation functions with range types
TEST(Meta, meta_validation_functions_uint16_range)
{
    SWSS_LOG_ENTER();

    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switch_id = 0;
    sai_attribute_t attr[2];

    // ========== Test 1: meta_generic_validation_create ==========
    // Create switch with INIT_SWITCH attribute
    attr[0].id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr[0].value.booldata = true;

    // This calls meta_generic_validation_create internally
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switch_id, SAI_NULL_OBJECT_ID, 1, attr));

    // ========== Test 2: meta_generic_validation_get ==========
    // Get a READ_ONLY UINT16_RANGE attribute - this calls meta_generic_validation_get
    sai_attribute_t get_attr;
    get_attr.id = SAI_SWITCH_ATTR_FAST_LINKUP_POLLING_TIMEOUT_RANGE;

    // Note: The get may succeed or fail depending on the implementation
    // We're testing that the validation function is called
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(SAI_OBJECT_TYPE_SWITCH, switch_id, 1, &get_attr));
}

// Test meta_generic_validation_post_create and post_remove with range attributes
TEST(Meta, meta_validation_post_create_remove_uint16_range)
{
    SWSS_LOG_ENTER();

    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switch_id = 0;
    sai_attribute_t attr[2];

    // Create switch
    attr[0].id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr[0].value.booldata = true;

    // This calls meta_generic_validation_create
    // On success, calls meta_generic_validation_post_create
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switch_id, SAI_NULL_OBJECT_ID, 1, attr));

    // Create an ACL_RANGE object with UINT32_RANGE attribute
    sai_object_id_t acl_range_id;
    attr[0].id = SAI_ACL_RANGE_ATTR_TYPE;
    attr[0].value.s32 = SAI_ACL_RANGE_TYPE_OUTER_VLAN;
    attr[1].id = SAI_ACL_RANGE_ATTR_LIMIT;
    attr[1].value.u32range.min = 100;
    attr[1].value.u32range.max = 200;

    // This calls meta_generic_validation_create with range validation
    // On success, calls meta_generic_validation_post_create
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_ACL_RANGE, &acl_range_id, switch_id, 2, attr));

    // Verify the object was created by trying to get it
    sai_attribute_t get_attr;
    get_attr.id = SAI_ACL_RANGE_ATTR_LIMIT;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(SAI_OBJECT_TYPE_ACL_RANGE, acl_range_id, 1, &get_attr));

    // Remove the ACL range object
    // This calls meta_generic_validation_remove
    // On success, calls meta_generic_validation_post_remove
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(SAI_OBJECT_TYPE_ACL_RANGE, acl_range_id));

    // Verify the object was removed
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, m.remove(SAI_OBJECT_TYPE_ACL_RANGE, acl_range_id));
}

TEST(Meta, meta_validation_uint64_range_list)
{
    SWSS_LOG_ENTER();

    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switch_id = 0;
    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switch_id, SAI_NULL_OBJECT_ID, 1, &attr));

    // Create TAM_INT object with all mandatory attributes + UINT64_RANGE_LIST
    // TYPE must be CSIG_COMPACT or CSIG_WIDE for QUANT_BAND_UINT64_RANGE_LIST validonly.
    // INT_PRESENCE_TYPE = PB requires PB1 and PB2 as conditional mandatory attrs.
    std::vector<sai_attribute_t> tam_int_attrs;

    attr.id = SAI_TAM_INT_ATTR_TYPE;
    attr.value.s32 = SAI_TAM_INT_TYPE_CSIG_COMPACT;
    tam_int_attrs.push_back(attr);

    attr.id = SAI_TAM_INT_ATTR_DEVICE_ID;
    attr.value.u32 = 1;
    tam_int_attrs.push_back(attr);

    attr.id = SAI_TAM_INT_ATTR_INT_PRESENCE_TYPE;
    attr.value.s32 = SAI_TAM_INT_PRESENCE_TYPE_PB;
    tam_int_attrs.push_back(attr);

    attr.id = SAI_TAM_INT_ATTR_INT_PRESENCE_PB1;
    attr.value.u32 = 0;
    tam_int_attrs.push_back(attr);

    attr.id = SAI_TAM_INT_ATTR_INT_PRESENCE_PB2;
    attr.value.u32 = 0;
    tam_int_attrs.push_back(attr);

    attr.id = SAI_TAM_INT_ATTR_INLINE;
    attr.value.booldata = true;
    tam_int_attrs.push_back(attr);

    // Add UINT64_RANGE_LIST (CREATE_AND_SET, validonly for CSIG types)
    sai_u64_range_t ranges[] = {{100, 200}, {300, 400}};
    attr.id = SAI_TAM_INT_ATTR_QUANT_BAND_UINT64_RANGE_LIST;
    attr.value.u64rangelist.count = 2;
    attr.value.u64rangelist.list = ranges;
    tam_int_attrs.push_back(attr);

    sai_object_id_t tam_int_id;
    // Create exercises meta_generic_validation_create (UINT64_RANGE_LIST path)
    // and meta_generic_validation_post_create
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_TAM_INT, &tam_int_id, switch_id,
        (uint32_t)tam_int_attrs.size(), tam_int_attrs.data()));

    // Add UINT64_RANGE_LIST (CREATE_AND_SET, invalid ranges)
    sai_u64_range_t ranges_inv[] = {{200, 100}, {400, 500}};
    attr.id = SAI_TAM_INT_ATTR_QUANT_BAND_UINT64_RANGE_LIST;
    attr.value.u64rangelist.count = 2;
    attr.value.u64rangelist.list = ranges_inv;
    tam_int_attrs.push_back(attr);

    // Create exercises meta_generic_validation_create (invalid parameter check)
    // and meta_generic_validation_post_create
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.create(SAI_OBJECT_TYPE_TAM_INT, &tam_int_id, switch_id,
        (uint32_t)tam_int_attrs.size(), tam_int_attrs.data()));

    // Set exercises meta_generic_validation_set (UINT64_RANGE_LIST path)
    sai_attribute_t set_attr;
    sai_u64_range_t new_ranges[] = {{500, 600}};
    set_attr.id = SAI_TAM_INT_ATTR_QUANT_BAND_UINT64_RANGE_LIST;
    set_attr.value.u64rangelist.count = 1;
    set_attr.value.u64rangelist.list = new_ranges;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.set(SAI_OBJECT_TYPE_TAM_INT, tam_int_id, &set_attr));

    // Set exercises meta_generic_validation_set (invalid ranges)
    sai_attribute_t set_attr_inv;
    sai_u64_range_t new_ranges_inv[] = {{600, 100}};
    set_attr_inv.id = SAI_TAM_INT_ATTR_QUANT_BAND_UINT64_RANGE_LIST;
    set_attr_inv.value.u64rangelist.count = 1;
    set_attr_inv.value.u64rangelist.list = new_ranges_inv;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, m.set(SAI_OBJECT_TYPE_TAM_INT, tam_int_id, &set_attr_inv));

    // Get exercises meta_generic_validation_get (UINT64_RANGE_LIST path)
    // and meta_generic_validation_post_get
    sai_u64_range_t get_ranges[2];
    sai_attribute_t get_attr;
    get_attr.id = SAI_TAM_INT_ATTR_QUANT_BAND_UINT64_RANGE_LIST;
    get_attr.value.u64rangelist.count = 2;
    get_attr.value.u64rangelist.list = get_ranges;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.get(SAI_OBJECT_TYPE_TAM_INT, tam_int_id, 1, &get_attr));

    // Remove exercises meta_generic_validation_post_remove (UINT64_RANGE_LIST path)
    EXPECT_EQ(SAI_STATUS_SUCCESS, m.remove(SAI_OBJECT_TYPE_TAM_INT, tam_int_id));
}

TEST(Meta, meta_sai_on_port_state_change_snoop)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    // Port OID not in local DB — hits the snoop path (SWSS_LOG_INFO)
    sai_port_oper_status_notification_t data;
    data.port_id = 0x100000000001a; // encodes as SAI_OBJECT_TYPE_PORT
    data.port_state = SAI_PORT_OPER_STATUS_UP;

    m.meta_sai_on_port_state_change(1, &data);

    // SAI_NULL_OBJECT_ID — hits the invalid type error path
    data.port_id = SAI_NULL_OBJECT_ID;
    m.meta_sai_on_port_state_change(1, &data);

    // Port that IS in the DB — should NOT hit the snoop path
    sai_object_id_t portId = create_port(m, switchId);
    data.port_id = portId;
    data.port_state = SAI_PORT_OPER_STATUS_UP;
    m.meta_sai_on_port_state_change(1, &data);

    // count > 0 with NULL data pointer — hits the NULL guard
    m.meta_sai_on_port_state_change(1, nullptr);

    // count == 0 — no-op
    m.meta_sai_on_port_state_change(0, nullptr);
}

TEST(Meta, meta_sai_on_port_host_tx_ready_change_snoop)
{
    Meta m(std::make_shared<MetaTestSaiInterface>());

    sai_object_id_t switchId = 0;

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_INIT_SWITCH;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m.create(SAI_OBJECT_TYPE_SWITCH, &switchId, SAI_NULL_OBJECT_ID, 1, &attr));

    // Port OID not in local DB — hits the snoop path (SWSS_LOG_INFO)
    m.meta_sai_on_port_host_tx_ready_change(
            0x100000000001a, // encodes as SAI_OBJECT_TYPE_PORT, not in local DB
            switchId,
            SAI_PORT_HOST_TX_READY_STATUS_READY);

    // SAI_NULL_OBJECT_ID — hits the unexpected type error path
    m.meta_sai_on_port_host_tx_ready_change(
            SAI_NULL_OBJECT_ID,
            switchId,
            SAI_PORT_HOST_TX_READY_STATUS_READY);

    // Invalid enum value — early return, drops notification
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
    m.meta_sai_on_port_host_tx_ready_change(
            0x100000000001a,
            switchId,
            (sai_port_host_tx_ready_status_t)9999);
#pragma GCC diagnostic pop

    // Port that IS in the DB — should NOT hit the snoop path
    sai_object_id_t portId = create_port(m, switchId);
    m.meta_sai_on_port_host_tx_ready_change(
            portId,
            switchId,
            SAI_PORT_HOST_TX_READY_STATUS_NOT_READY);
}
