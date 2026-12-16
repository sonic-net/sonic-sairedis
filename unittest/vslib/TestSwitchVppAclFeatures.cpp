#include "SwitchVppAclTest.h"

#include <functional>

using namespace saivs;
using namespace saivs_test;

/*
 * The VPP features ACL changes drive besides the ACL plugin: the sonic_ext ip2me
 * feature, turned on for the interfaces a dropping ingress table is bound to.
 */
class SwitchVppAclFeaturesTest : public SwitchVppAclTest
{
    protected:

        // A group of the table's stage holding only the table, bound to port
        sai_object_id_t bindTable(
                sai_object_id_t table,
                sai_object_id_t port,
                bool ingress = true)
        {
            SWSS_LOG_ENTER();

            auto group = createGroup(ingress ? SAI_ACL_STAGE_INGRESS : SAI_ACL_STAGE_EGRESS);

            newMember(group, table, 10);

            EXPECT_EQ(SAI_STATUS_SUCCESS, bindGroup(port, group, ingress));

            return group;
        }

        sai_object_id_t denyEntry(
                sai_object_id_t table,
                uint32_t priority = 10)
        {
            SWSS_LOG_ENTER();

            return newEntry(table, priority, {
                    ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.1"),
                    packetAction(SAI_PACKET_ACTION_DROP) });
        }

        sai_object_id_t permitEntry(
                sai_object_id_t table,
                uint32_t priority = 10)
        {
            SWSS_LOG_ENTER();

            return newEntry(table, priority, {
                    ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.2"),
                    packetAction(SAI_PACKET_ACTION_FORWARD) });
        }

        // The calls of the API named api, for name
        static size_t callCount(
                const std::string& api,
                const std::string& name = "")
        {
            SWSS_LOG_ENTER();

            return vppMock().callsTo(api, name).size();
        }
};

//
// IP2ME drop table.
//

/*
 * sonicExtFeatureEnabled() keeps VPP's first answer for the rest of the
 * process, and other tests may already have asked about ip2me, so each of
 * these runs in a process of its own.
 */
class SwitchVppAclIp2meTest : public SwitchVppAclFeaturesTest
{
    protected:

        void inOwnProcess(
                bool ip2me,
                const std::function<void()>& test)
        {
            SWSS_LOG_ENTER();

            ::testing::FLAGS_gtest_death_test_style = "threadsafe";

            ASSERT_EXIT({
                if (ip2me)
                {
                    vppMock().enabledFeatures.insert("ip2me");
                }

                test();

                _exit(::testing::Test::HasFailure() ? 1 : 0);
            }, ::testing::ExitedWithCode(0), "");
        }

        static size_t ip2meCalls()
        {
            SWSS_LOG_ENTER();

            return callCount("vpp_sonic_ext_ip2me_enable_disable", ACL_PORT_HWIF);
        }

        static bool ip2meOn()
        {
            SWSS_LOG_ENTER();

            return vppMock().ip2meEnabled.count(ACL_PORT_HWIF) != 0;
        }
};

TEST_F(SwitchVppAclIp2meTest, DenyInABoundIngressTableEnablesIp2me)
{
    inOwnProcess(true, [this]() {
        auto table = createTable();

        bindTable(table, m_port);
        EXPECT_FALSE(ip2meOn());

        denyEntry(table);

        EXPECT_TRUE(ip2meOn());
        EXPECT_EQ(1u, ip2meCalls());
        EXPECT_EQ(1u, m_sw->m_ip2me_drop_tables.count(table));
        EXPECT_EQ(1u, m_sw->m_ip2me_enabled_ports.count(ACL_PORT_HWIF));
    });
}

TEST_F(SwitchVppAclIp2meTest, PermitOnlyTableLeavesIp2meOff)
{
    inOwnProcess(true, [this]() {
        auto table = createTable();

        bindTable(table, m_port);
        permitEntry(table);

        EXPECT_FALSE(ip2meOn());
        EXPECT_EQ(0u, ip2meCalls());
        EXPECT_TRUE(m_sw->m_ip2me_drop_tables.empty());
    });
}

TEST_F(SwitchVppAclIp2meTest, EgressDenyTableLeavesIp2meOff)
{
    inOwnProcess(true, [this]() {
        auto table = createTable(SAI_ACL_STAGE_EGRESS);

        bindTable(table, m_port, false);
        denyEntry(table);

        // the table is a drop table, but only ingress tables guard ip2me traffic
        EXPECT_EQ(1u, m_sw->m_ip2me_drop_tables.count(table));
        EXPECT_FALSE(ip2meOn());
        EXPECT_EQ(0u, ip2meCalls());
    });
}

TEST_F(SwitchVppAclIp2meTest, BindingATableThatAlreadyDeniesEnablesIp2me)
{
    inOwnProcess(true, [this]() {
        auto table = createTable();

        denyEntry(table);
        EXPECT_FALSE(ip2meOn());

        bindTable(table, m_port);

        EXPECT_TRUE(ip2meOn());
        EXPECT_EQ(1u, ip2meCalls());
    });
}

TEST_F(SwitchVppAclIp2meTest, RemovingTheLastDenyDisablesIp2me)
{
    inOwnProcess(true, [this]() {
        auto table = createTable();

        bindTable(table, m_port);

        auto first = denyEntry(table, 10);
        auto second = denyEntry(table, 20);

        ASSERT_TRUE(ip2meOn());

        ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, first));
        EXPECT_TRUE(ip2meOn());

        ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, second));

        EXPECT_FALSE(ip2meOn());
        EXPECT_EQ(2u, ip2meCalls());
        EXPECT_TRUE(m_sw->m_ip2me_drop_tables.empty());
        EXPECT_TRUE(m_sw->m_ip2me_enabled_ports.empty());
    });
}

TEST_F(SwitchVppAclIp2meTest, UnbindingTheDenyTableDisablesIp2me)
{
    inOwnProcess(true, [this]() {
        auto table = createTable();

        bindTable(table, m_port);
        denyEntry(table);
        ASSERT_TRUE(ip2meOn());

        ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(m_port, SAI_NULL_OBJECT_ID));

        EXPECT_FALSE(ip2meOn());
        EXPECT_EQ(2u, ip2meCalls());
        // still a drop table, just no longer bound
        EXPECT_EQ(1u, m_sw->m_ip2me_drop_tables.count(table));
    });
}

TEST_F(SwitchVppAclIp2meTest, RemovingTheDenyTableDisablesIp2me)
{
    inOwnProcess(true, [this]() {
        auto table = createTable();

        bindTable(table, m_port);
        denyEntry(table);
        ASSERT_TRUE(ip2meOn());

        ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE, table));

        EXPECT_FALSE(ip2meOn());
        EXPECT_TRUE(m_sw->m_ip2me_drop_tables.empty());
    });
}

TEST_F(SwitchVppAclIp2meTest, TwoDenyTablesOnAPortEnableIp2meOnce)
{
    inOwnProcess(true, [this]() {
        auto first = createTable();
        auto second = createTable();
        auto group = createGroup();

        newMember(group, first, 10);
        newMember(group, second, 20);
        ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(m_port, group));

        denyEntry(first);
        auto deny = denyEntry(second);

        EXPECT_TRUE(ip2meOn());
        EXPECT_EQ(1u, ip2meCalls());

        // the other table still drops, so ip2me stays on without a call
        ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, deny));

        EXPECT_TRUE(ip2meOn());
        EXPECT_EQ(1u, ip2meCalls());
        EXPECT_EQ(std::set<sai_object_id_t>{ first }, m_sw->m_ip2me_drop_tables);
    });
}

TEST_F(SwitchVppAclIp2meTest, FeatureOffNeverCallsIp2me)
{
    inOwnProcess(false, [this]() {
        auto table = createTable();

        bindTable(table, m_port);
        denyEntry(table);

        EXPECT_EQ("ip2me", vppMock().queriedFeature);
        EXPECT_EQ(0u, ip2meCalls());
        EXPECT_FALSE(ip2meOn());
        // the drop table is still tracked, in case the port list is rebuilt
        EXPECT_EQ(1u, m_sw->m_ip2me_drop_tables.count(table));
    });
}

TEST_F(SwitchVppAclIp2meTest, EnableVppRejectsIsRetriedOnTheNextPolicyApply)
{
    inOwnProcess(true, [this]() {
        auto table = createTable();
        auto group = bindTable(table, m_port);

        vppMock().ip2meFailures.insert({ ACL_PORT_HWIF, true });

        // ip2me is best effort: the entry is programmed even so
        denyEntry(table);

        EXPECT_EQ(1u, ip2meCalls());
        EXPECT_FALSE(ip2meOn());
        EXPECT_TRUE(m_sw->m_ip2me_enabled_ports.empty());

        vppMock().ip2meFailures.clear();

        // binding the same group again leaves the port's ACL list as it is,
        // which still retries ip2me
        auto listCalls = vppMock().aclListCalls.size();

        ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(m_port, group));

        EXPECT_EQ(listCalls, vppMock().aclListCalls.size());
        EXPECT_EQ(2u, ip2meCalls());
        EXPECT_TRUE(ip2meOn());
        EXPECT_EQ(1u, m_sw->m_ip2me_enabled_ports.count(ACL_PORT_HWIF));
    });
}
