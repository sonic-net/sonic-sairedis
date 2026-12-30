#include "SwitchVppAclTest.h"

#include <cerrno>
#include <functional>

using namespace saivs;
using namespace saivs_test;

/*
 * The VPP features ACL changes drive besides the ACL plugin: the sonic_ext ip2me
 * feature, turned on for the interfaces a dropping ingress table is bound to,
 * and the sonic_ext egress mirror feature, turned on while any rule mirrors at
 * egress.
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

        // A mirror session on the VPP interface sw_if_index, seeded without the
        // GRE tunnel a real one is built on
        sai_object_id_t mirrorSession(
                uint32_t sw_if_index)
        {
            SWSS_LOG_ENTER();

            auto session = allocate(SAI_OBJECT_TYPE_MIRROR_SESSION);

            m_sw->m_mirror_sessions[session] = {};
            m_sw->m_mirror_sessions[session].sw_if_index = sw_if_index;

            return session;
        }

        sai_object_id_t mirrorEntry(
                sai_object_id_t table,
                sai_acl_entry_attr_t action,
                sai_object_id_t session,
                uint32_t priority = 10)
        {
            SWSS_LOG_ENTER();

            return newEntry(table, priority, {
                    ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.3"),
                    oidListAction(action, { session }) });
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

//
// Egress mirror.
//

static const uint32_t MIRROR_SW_IF_INDEX = 7;

class SwitchVppAclMirrorTest : public SwitchVppAclFeaturesTest
{
    protected:

        static size_t toggles()
        {
            SWSS_LOG_ENTER();

            return callCount("vpp_sonic_ext_egress_mirror_enable_disable");
        }

        // rule permits and mirrors to sw_if_index with flags
        static void expectMirror(
                const vpp_acl_rule_t& rule,
                uint32_t sw_if_index,
                uint32_t flags)
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(VPP_ACL_ACTION_API_PERMIT, rule.action);
            EXPECT_TRUE(rule.mirror);
            EXPECT_EQ(sw_if_index, rule.mirror_sw_if_index);
            EXPECT_EQ(flags, rule.mirror_flags);
        }

        // Creating entry in table fails before any VPP ACL call
        void expectRejected(
                sai_object_id_t table,
                const std::vector<sai_attribute_t>& attrs)
        {
            SWSS_LOG_ENTER();

            auto entry = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);
            auto aclCalls = vppMock().aclCalls.size();

            EXPECT_NE(SAI_STATUS_SUCCESS, createEntry(entry, table, 10, attrs));

            EXPECT_EQ(aclCalls, vppMock().aclCalls.size());
            EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
            EXPECT_TRUE(entriesOf(table).empty());
            EXPECT_TRUE(isPlaceholder(aclRules(table)));
        }
};

TEST_F(SwitchVppAclMirrorTest, MirrorIngressMirrorsWithoutDeferring)
{
    auto table = createTable();
    auto session = mirrorSession(MIRROR_SW_IF_INDEX);

    mirrorEntry(table, SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_INGRESS, session);

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    expectMirror(rules[0], MIRROR_SW_IF_INDEX, 0);
    EXPECT_EQ(0u, toggles());
    EXPECT_EQ(0u, m_sw->m_acl_deferred_mirror_count);
}

TEST_F(SwitchVppAclMirrorTest, MirrorEgressDefersAndEnablesTheFeature)
{
    auto table = createTable();
    auto session = mirrorSession(MIRROR_SW_IF_INDEX);

    mirrorEntry(table, SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_EGRESS, session);

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    expectMirror(rules[0], MIRROR_SW_IF_INDEX, VPP_ACL_MIRROR_F_DEFERRED);
    EXPECT_EQ(1u, toggles());
    EXPECT_TRUE(vppMock().egressMirrorEnabled);
    EXPECT_EQ(1u, m_sw->m_acl_deferred_mirror_count);
    EXPECT_EQ(1u, m_sw->m_acl_deferred_mirror_count_map[table]);
}

TEST_F(SwitchVppAclMirrorTest, MirrorEgressInEgressTableMirrorsWithoutDeferring)
{
    auto table = createTable(SAI_ACL_STAGE_EGRESS);
    auto session = mirrorSession(MIRROR_SW_IF_INDEX);

    mirrorEntry(table, SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_EGRESS, session);

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    expectMirror(rules[0], MIRROR_SW_IF_INDEX, 0);
    EXPECT_EQ(0u, toggles());
    EXPECT_EQ(0u, m_sw->m_acl_deferred_mirror_count);
}

TEST_F(SwitchVppAclMirrorTest, FeatureStaysOnUntilTheLastEgressMirrorGoes)
{
    auto first = createTable();
    auto second = createTable();
    auto session = mirrorSession(MIRROR_SW_IF_INDEX);

    auto entry = mirrorEntry(first, SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_EGRESS, session);
    mirrorEntry(second, SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_EGRESS, session);

    EXPECT_EQ(1u, toggles());
    EXPECT_EQ(2u, m_sw->m_acl_deferred_mirror_count);

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    EXPECT_EQ(1u, toggles());
    EXPECT_TRUE(vppMock().egressMirrorEnabled);
    EXPECT_EQ(1u, m_sw->m_acl_deferred_mirror_count);
    EXPECT_EQ(0u, m_sw->m_acl_deferred_mirror_count_map.count(first));

    // the last one goes with its table
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE, second));

    EXPECT_EQ(2u, toggles());
    EXPECT_FALSE(vppMock().egressMirrorEnabled);
    EXPECT_EQ(0u, m_sw->m_acl_deferred_mirror_count);
    EXPECT_TRUE(m_sw->m_acl_deferred_mirror_count_map.empty());
}

TEST_F(SwitchVppAclMirrorTest, RemovingTheLastEgressMirrorEntryDisablesTheFeature)
{
    auto table = createTable();
    auto session = mirrorSession(MIRROR_SW_IF_INDEX);

    auto entry = mirrorEntry(table, SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_EGRESS, session);

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    EXPECT_EQ(2u, toggles());
    EXPECT_FALSE(vppMock().egressMirrorEnabled);
    EXPECT_EQ(0u, m_sw->m_acl_deferred_mirror_count);
    EXPECT_TRUE(isPlaceholder(aclRules(table)));
}

TEST_F(SwitchVppAclMirrorTest, PacketActionDoesNotOverrideTheMirror)
{
    auto table = createTable();
    auto session = mirrorSession(MIRROR_SW_IF_INDEX);

    newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.3"),
            packetAction(SAI_PACKET_ACTION_DROP),
            oidListAction(SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_INGRESS, { session }) });

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    expectMirror(rules[0], MIRROR_SW_IF_INDEX, 0);
}

TEST_F(SwitchVppAclMirrorTest, UnknownSessionRejectsTheEntry)
{
    auto table = createTable();
    auto unknown = allocate(SAI_OBJECT_TYPE_MIRROR_SESSION);

    expectRejected(table, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.3"),
            oidListAction(SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_EGRESS, { unknown }) });

    EXPECT_EQ(0u, toggles());
}

TEST_F(SwitchVppAclMirrorTest, EmptySessionListRejectsTheEntry)
{
    auto table = createTable();

    expectRejected(table, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.3"),
            oidListAction(SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_INGRESS, {}) });
}

TEST_F(SwitchVppAclMirrorTest, NoSonicExtAclApiFailsTheEntryAsNotSupported)
{
    auto table = createTable();
    auto session = mirrorSession(MIRROR_SW_IF_INDEX);
    auto entry = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

    vppMock().aclAddReplaceResult = -ENOTSUP;

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, createEntry(entry, table, 10, {
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.3"),
                oidListAction(SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_INGRESS, { session }) }));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
    EXPECT_TRUE(entriesOf(table).empty());
    EXPECT_TRUE(isPlaceholder(aclRules(table)));
}

TEST_F(SwitchVppAclMirrorTest, ToggleVppRejectsFailsTheCreateAndIsRetried)
{
    auto table = createTable();
    auto other = createTable();
    auto session = mirrorSession(MIRROR_SW_IF_INDEX);
    auto entry = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

    vppMock().egressMirrorResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, createEntry(entry, table, 10, {
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.3"),
                oidListAction(SAI_ACL_ENTRY_ATTR_ACTION_MIRROR_EGRESS, { session }) }));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
    EXPECT_EQ(1u, toggles());
    EXPECT_FALSE(m_sw->m_acl_egress_mirror_feature_enabled);

    // the next change to any table tries again
    vppMock().egressMirrorResult = 0;

    permitEntry(other);

    EXPECT_EQ(2u, toggles());
    EXPECT_TRUE(vppMock().egressMirrorEnabled);
    EXPECT_TRUE(m_sw->m_acl_egress_mirror_feature_enabled);
}
