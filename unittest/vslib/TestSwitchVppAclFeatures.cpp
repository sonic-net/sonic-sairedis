#include "SwitchVppAclTest.h"

#include <cerrno>
#include <functional>

using namespace saivs;
using namespace saivs_test;

/*
 * The VPP features ACL changes drive besides the ACL plugin: the sonic_ext ip2me
 * feature, turned on for the interfaces a dropping ingress table is bound to;
 * the sonic_ext egress mirror feature, turned on while any rule mirrors at
 * egress; and the tunnel termination ACL that tunnel-terminated entries go to.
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

        // A router interface on port, a VLAN sub-interface with vlan, stored
        // without going through VPP
        sai_object_id_t createRif(
                sai_object_id_t port,
                uint16_t vlan = 0)
        {
            SWSS_LOG_ENTER();

            auto rif = allocate(SAI_OBJECT_TYPE_ROUTER_INTERFACE);
            std::vector<sai_attribute_t> attrs(1);

            attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
            attrs[0].value.oid = port;

            if (vlan)
            {
                sai_attribute_t attr = {};

                attr.id = SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID;
                attr.value.u16 = vlan;
                attrs.push_back(attr);
            }

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE,
                        sai_serialize_object_id(rif), m_switchId, (uint32_t)attrs.size(), attrs.data()));

            return rif;
        }

        // An IP next hop to ip through rif, stored without going through VPP
        sai_object_id_t createNextHop(
                sai_object_id_t rif,
                const char *ip)
        {
            SWSS_LOG_ENTER();

            auto nextHop = allocate(SAI_OBJECT_TYPE_NEXT_HOP);
            std::vector<sai_attribute_t> attrs(3);

            attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
            attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_IP;
            attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
            attrs[2].id = SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID;
            attrs[2].value.oid = rif;

            auto& addr = attrs[1].value.ipaddr;

            if (inet_pton(AF_INET, ip, &addr.addr.ip4) == 1)
            {
                addr.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
            }
            else
            {
                EXPECT_EQ(1, inet_pton(AF_INET6, ip, addr.addr.ip6));
                addr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
            }

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_NEXT_HOP,
                        sai_serialize_object_id(nextHop), m_switchId, (uint32_t)attrs.size(), attrs.data()));

            return nextHop;
        }

        // The attributes of a tunnel-terminated entry matching the destination
        // field given, redirected to nextHop
        static std::vector<sai_attribute_t> tuntermAttrs(
                const sai_attribute_t& dst,
                sai_object_id_t nextHop)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t terminated = {};

            terminated.id = SAI_ACL_ENTRY_ATTR_FIELD_TUNNEL_TERMINATED;
            terminated.value.aclfield.enable = true;
            terminated.value.aclfield.data.booldata = true;

            sai_attribute_t redirect = {};

            redirect.id = SAI_ACL_ENTRY_ATTR_ACTION_REDIRECT;
            redirect.value.aclaction.enable = true;
            redirect.value.aclaction.parameter.oid = nextHop;

            return { terminated, dst, redirect };
        }

        sai_object_id_t tuntermEntry(
                sai_object_id_t table,
                sai_object_id_t nextHop,
                uint32_t priority = 10,
                const char *dst = "10.1.0.0")
        {
            SWSS_LOG_ENTER();

            return newEntry(table, priority, tuntermAttrs(
                        ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, dst, "255.255.0.0"), nextHop));
        }

        // The index of the tunnel termination ACL VPP holds for a table, or ~0
        // for none
        uint32_t tuntermIndex(
                sai_object_id_t table) const
        {
            SWSS_LOG_ENTER();

            auto it = m_sw->m_tunterm_acl_swindex_map.find(table);

            return it == m_sw->m_tunterm_acl_swindex_map.end() ? ~0u : it->second;
        }

        // An address, as text
        static std::string address(
                const vpp_ip_addr_t& addr)
        {
            SWSS_LOG_ENTER();

            char text[INET6_ADDRSTRLEN] = {};

            if (addr.sa_family == AF_INET)
            {
                inet_ntop(AF_INET, &addr.addr.ip4.sin_addr, text, sizeof(text));
            }
            else if (addr.sa_family == AF_INET6)
            {
                inet_ntop(AF_INET6, &addr.addr.ip6.sin6_addr, text, sizeof(text));
            }

            return text;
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

//
// Tunnel termination.
//

class SwitchVppAclTuntermTest : public SwitchVppAclFeaturesTest
{
    protected:

        void SetUp() override
        {
            SWSS_LOG_ENTER();

            SwitchVppAclFeaturesTest::SetUp();

            if (HasFatalFailure())
            {
                return;
            }

            m_rif = createRif(m_port);
            m_nextHop = createNextHop(m_rif, "10.0.0.2");
        }

        sai_object_id_t m_rif = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_nextHop = SAI_NULL_OBJECT_ID;
};

TEST_F(SwitchVppAclTuntermTest, TunnelTerminatedEntryGoesToTheTunnelTerminationAcl)
{
    auto table = createTable();

    tuntermEntry(table, m_nextHop);

    ASSERT_EQ(1u, vppMock().tuntermCalls.size());
    EXPECT_EQ(1u, vppMock().tuntermCalls[0].rules.size());
    EXPECT_NE(~0u, tuntermIndex(table));

    // and not to the regular ACL, where its redirect has no meaning
    EXPECT_TRUE(isPlaceholder(aclRules(table)));
}

TEST_F(SwitchVppAclTuntermTest, RemovingTheLastTunnelTerminatedEntryDeletesItsAcl)
{
    auto table = createTable();
    auto entry = tuntermEntry(table, m_nextHop);
    auto index = tuntermIndex(table);

    ASSERT_NE(~0u, index);

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    EXPECT_EQ(std::vector<uint32_t>{ index }, vppMock().tuntermDels);
    EXPECT_EQ(~0u, tuntermIndex(table));
    EXPECT_TRUE(vppMock().tuntermAcls.empty());
}

TEST_F(SwitchVppAclTuntermTest, FirstEntryAddsATuntermAclForTheTable)
{
    auto table = createTable();

    tuntermEntry(table, m_nextHop);

    ASSERT_EQ(1u, vppMock().tuntermCalls.size());

    const auto& call = vppMock().tuntermCalls[0];

    EXPECT_FALSE(call.is_replace);
    EXPECT_EQ("tunterm_sonic_acl_" + sai_serialize_object_id(table), call.name);
    EXPECT_EQ(call.index, tuntermIndex(table));

    ASSERT_EQ(1u, call.rules.size());

    const auto& rule = call.rules[0];

    EXPECT_EQ("10.1.0.0/255.255.0.0", prefix(rule.dst_prefix, rule.dst_prefix_mask));
    EXPECT_EQ("10.0.0.2", address(rule.next_hop_ip));
    EXPECT_EQ(1, rule.ip_protocol);
    EXPECT_STREQ(ACL_PORT_HWIF, rule.hwif_name);
}

TEST_F(SwitchVppAclTuntermTest, Ipv6EntryAndNextHop)
{
    auto table = createTable();
    auto nextHop = createNextHop(m_rif, "fc00::2");

    newEntry(table, 10, tuntermAttrs(
                ipv6Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IPV6, "fc01::", "ffff:ffff::"), nextHop));

    auto rules = vppMock().tuntermAcls[tuntermIndex(table)];

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ("fc01::/ffff:ffff::", prefix(rules[0].dst_prefix, rules[0].dst_prefix_mask));
    EXPECT_EQ("fc00::2", address(rules[0].next_hop_ip));
    EXPECT_EQ(2, rules[0].ip_protocol);
}

TEST_F(SwitchVppAclTuntermTest, InnerDstIpIsTheDestination)
{
    auto table = createTable();

    newEntry(table, 10, tuntermAttrs(
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_INNER_DST_IP, "10.3.0.0", "255.255.255.0"), m_nextHop));

    auto rules = vppMock().tuntermAcls[tuntermIndex(table)];

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ("10.3.0.0/255.255.255.0", prefix(rules[0].dst_prefix, rules[0].dst_prefix_mask));
}

TEST_F(SwitchVppAclTuntermTest, NextHopOnAVlanRifUsesItsSubInterface)
{
    auto table = createTable();
    auto nextHop = createNextHop(createRif(m_port, 100), "10.0.0.6");

    tuntermEntry(table, nextHop);

    auto rules = vppMock().tuntermAcls[tuntermIndex(table)];

    ASSERT_EQ(1u, rules.size());
    EXPECT_STREQ("Ethernet0.100", rules[0].hwif_name);
}

TEST_F(SwitchVppAclTuntermTest, SecondEntryReplacesInPriorityOrder)
{
    auto table = createTable();

    tuntermEntry(table, m_nextHop, 10, "10.1.0.0");
    auto index = tuntermIndex(table);

    tuntermEntry(table, m_nextHop, 20, "10.2.0.0");

    ASSERT_EQ(2u, vppMock().tuntermCalls.size());

    const auto& call = vppMock().tuntermCalls[1];

    EXPECT_TRUE(call.is_replace);
    EXPECT_EQ(index, call.index);
    EXPECT_EQ(index, tuntermIndex(table));

    ASSERT_EQ(2u, call.rules.size());
    EXPECT_EQ("10.2.0.0", address(call.rules[0].dst_prefix));
    EXPECT_EQ("10.1.0.0", address(call.rules[1].dst_prefix));
}

TEST_F(SwitchVppAclTuntermTest, RegularEntriesStayInTheRegularAcl)
{
    auto table = createTable();

    tuntermEntry(table, m_nextHop, 10);
    denyEntry(table, 20);

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ(VPP_ACL_ACTION_API_DENY, rules[0].action);
    EXPECT_EQ("20.0.0.1", address(rules[0].dst_prefix));

    ASSERT_EQ(2u, vppMock().tuntermCalls.size());
    EXPECT_EQ(1u, vppMock().tuntermCalls[1].rules.size());
    EXPECT_EQ("10.1.0.0", address(vppMock().tuntermCalls[1].rules[0].dst_prefix));
}

TEST_F(SwitchVppAclTuntermTest, AddVppRejectsIsNotCreated)
{
    auto table = createTable();
    auto entry = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

    vppMock().tuntermAddReplaceResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, createEntry(entry, table, 10, tuntermAttrs(
                    ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "10.1.0.0", "255.255.0.0"), m_nextHop)));

    EXPECT_EQ(1u, vppMock().tuntermCalls.size());
    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
    EXPECT_TRUE(entriesOf(table).empty());
    EXPECT_EQ(~0u, tuntermIndex(table));
}

TEST_F(SwitchVppAclTuntermTest, TableRemoveDeletesTheTuntermAclAndForgetsItsPorts)
{
    auto table = createTable();

    bindTable(table, m_port);
    tuntermEntry(table, m_nextHop);

    auto index = tuntermIndex(table);

    ASSERT_NE(~0u, index);
    ASSERT_EQ(1u, m_sw->m_acl_tbl_hw_ports_map.count(table));

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE, table));

    EXPECT_EQ(std::vector<uint32_t>{ index }, vppMock().tuntermDels);
    EXPECT_EQ(~0u, tuntermIndex(table));
    EXPECT_EQ(0u, m_sw->m_acl_tbl_hw_ports_map.count(table));
}

TEST_F(SwitchVppAclTuntermTest, DeleteVppRejectsKeepsTheEntryAndTheIndex)
{
    auto table = createTable();
    auto entry = tuntermEntry(table, m_nextHop);
    auto index = tuntermIndex(table);

    vppMock().tuntermDelResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    EXPECT_EQ(std::vector<uint32_t>{ index }, vppMock().tuntermDels);
    EXPECT_EQ(index, tuntermIndex(table));
    EXPECT_EQ(1u, vppMock().tuntermAcls.count(index));
    EXPECT_TRUE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
    EXPECT_EQ(std::list<sai_object_id_t>{ entry }, entriesOf(table));
}

static const char * const SECOND_PORT_HWIF = "Ethernet4";

TEST_F(SwitchVppAclTuntermTest, FirstEntryInABoundTableBindsItToEachPort)
{
    auto table = createTable();
    auto group = bindTable(table, m_port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(addPort(SECOND_PORT_HWIF), group));

    tuntermEntry(table, m_nextHop);

    EXPECT_EQ((std::set<std::string>{ ACL_PORT_HWIF, SECOND_PORT_HWIF }),
            vppMock().tuntermBinds[tuntermIndex(table)]);
}

TEST_F(SwitchVppAclTuntermTest, BindingAndUnbindingTheTableBindsAndUnbindsItsTuntermAcl)
{
    auto table = createTable();

    tuntermEntry(table, m_nextHop);

    auto index = tuntermIndex(table);

    EXPECT_TRUE(vppMock().tuntermBinds[index].empty());

    bindTable(table, m_port);

    EXPECT_EQ(std::set<std::string>{ ACL_PORT_HWIF }, vppMock().tuntermBinds[index]);
    EXPECT_TRUE(m_sw->m_acl_tunterm_pending.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(m_port, SAI_NULL_OBJECT_ID));

    EXPECT_TRUE(vppMock().tuntermBinds[index].empty());
    // the bind, then the unbind
    EXPECT_EQ(2u, callCount("vpp_tunterm_acl_interface_add_del", ACL_PORT_HWIF));
    EXPECT_TRUE(m_sw->m_acl_tunterm_pending.empty());
}

TEST_F(SwitchVppAclTuntermTest, RemovingTheLastEntryUnbindsEachPortBeforeTheDelete)
{
    auto table = createTable();
    auto group = bindTable(table, m_port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(addPort(SECOND_PORT_HWIF), group));

    auto entry = tuntermEntry(table, m_nextHop);
    auto index = tuntermIndex(table);
    auto first = vppMock().calls.size();

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    std::vector<std::string> tunterm;

    for (auto i = first; i < vppMock().calls.size(); i++)
    {
        const auto& call = vppMock().calls[i];

        if (call.api == "vpp_tunterm_acl_interface_add_del")
        {
            EXPECT_FALSE(call.flag);
            EXPECT_EQ(index, call.id);
            tunterm.push_back(call.name);
        }
        else if (call.api == "vpp_tunterm_acl_del")
        {
            EXPECT_EQ(index, call.id);
            tunterm.push_back("delete");
        }
    }

    EXPECT_EQ((std::vector<std::string>{ ACL_PORT_HWIF, SECOND_PORT_HWIF, "delete" }), tunterm);
    EXPECT_EQ(~0u, tuntermIndex(table));
}

TEST_F(SwitchVppAclTuntermTest, UnbindVppRejectsKeepsTheTuntermAcl)
{
    auto table = createTable();

    bindTable(table, m_port);

    auto entry = tuntermEntry(table, m_nextHop);
    auto index = tuntermIndex(table);

    vppMock().tuntermBindFailures.insert(std::make_tuple(index, std::string(ACL_PORT_HWIF), false));

    EXPECT_EQ(SAI_STATUS_FAILURE, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    EXPECT_TRUE(vppMock().tuntermDels.empty());
    EXPECT_EQ(index, tuntermIndex(table));
    EXPECT_TRUE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
}

TEST_F(SwitchVppAclTuntermTest, BindVppRejectsFailsTheFirstEntry)
{
    auto table = createTable();

    bindTable(table, m_port);

    auto entry = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

    vppMock().tuntermBindFailures.insert(
            std::make_tuple(vppMock().nextTuntermIndex, std::string(ACL_PORT_HWIF), true));

    EXPECT_EQ(SAI_STATUS_FAILURE, createEntry(entry, table, 10, tuntermAttrs(
                    ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "10.1.0.0", "255.255.0.0"), m_nextHop)));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
    EXPECT_TRUE(entriesOf(table).empty());
}
