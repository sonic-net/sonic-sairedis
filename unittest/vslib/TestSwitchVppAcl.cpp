#include "SwitchVppAclTest.h"

using namespace saivs;
using namespace saivs_test;

/*
 * ACL tables, entries, ranges, counters and table groups, through to the ACL
 * plugin calls they make.
 */
class SwitchVppAclCoreTest : public SwitchVppAclTest
{
};

//
// Tables.
//

TEST_F(SwitchVppAclCoreTest, TableCreateAddsAPlaceholderAcl)
{
    auto table = createTable();

    ASSERT_EQ(1u, vppMock().aclCalls.size());

    const auto& call = vppMock().aclCalls[0];

    EXPECT_FALSE(call.is_replace);
    EXPECT_EQ("sonic_acl_" + sai_serialize_object_id(table), call.name);
    EXPECT_TRUE(isPlaceholder(call.rules));

    EXPECT_EQ(call.index, aclIndex(table));
    EXPECT_TRUE(isPlaceholder(aclRules(table)));
    EXPECT_TRUE(inStore(SAI_OBJECT_TYPE_ACL_TABLE, table));
}

TEST_F(SwitchVppAclCoreTest, EachTableGetsItsOwnAcl)
{
    auto ingress = createTable(SAI_ACL_STAGE_INGRESS);
    auto egress = createTable(SAI_ACL_STAGE_EGRESS);

    ASSERT_EQ(2u, vppMock().aclCalls.size());
    EXPECT_NE(aclIndex(ingress), aclIndex(egress));
    EXPECT_EQ(2u, vppMock().acls.size());
}

TEST_F(SwitchVppAclCoreTest, TableCreateVppRejectsRecordsNoAcl)
{
    vppMock().aclAddReplaceResult = -1;

    auto table = allocate(SAI_OBJECT_TYPE_ACL_TABLE);

    EXPECT_EQ(SAI_STATUS_FAILURE, create(SAI_OBJECT_TYPE_ACL_TABLE, table,
                tableAttrs(SAI_ACL_STAGE_INGRESS, ipv4Fields())));

    EXPECT_EQ(1u, vppMock().aclCalls.size());
    EXPECT_EQ(~0u, aclIndex(table));
    EXPECT_TRUE(vppMock().acls.empty());
}

TEST_F(SwitchVppAclCoreTest, PbhTableDoesNotReachTheAclPlugin)
{
    vppMock().enabledFeatures.insert("pbh");

    auto table = createTable(SAI_ACL_STAGE_INGRESS, {
            SAI_ACL_TABLE_ATTR_FIELD_GRE_KEY,
            SAI_ACL_TABLE_ATTR_FIELD_INNER_ETHER_TYPE });

    EXPECT_TRUE(m_sw->m_pbh.isPbhTable(table));
    EXPECT_EQ(1u, vppMock().pbhTableCalls.size());
    EXPECT_TRUE(vppMock().aclCalls.empty());
    EXPECT_EQ(~0u, aclIndex(table));

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE, table));

    EXPECT_TRUE(vppMock().aclDels.empty());
}

TEST_F(SwitchVppAclCoreTest, TableRemoveDeletesItsAcl)
{
    auto table = createTable();
    auto index = aclIndex(table);

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE, table));

    EXPECT_EQ(std::vector<uint32_t>{ index }, vppMock().aclDels);
    EXPECT_TRUE(vppMock().acls.empty());
    EXPECT_EQ(~0u, aclIndex(table));
    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_TABLE, table));
}

TEST_F(SwitchVppAclCoreTest, TableRemoveVppRejectsKeepsItsAcl)
{
    auto table = createTable();
    auto index = aclIndex(table);

    vppMock().aclDelResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, remove(SAI_OBJECT_TYPE_ACL_TABLE, table));

    // VPP still holds the ACL, so its index is kept to delete it later
    EXPECT_EQ(std::vector<uint32_t>{ index }, vppMock().aclDels);
    EXPECT_EQ(index, aclIndex(table));
    EXPECT_EQ(1u, vppMock().acls.count(index));
}

//
// Entries.
//

TEST_F(SwitchVppAclCoreTest, FirstEntryReplacesThePlaceholderInPlace)
{
    auto table = createTable();
    auto index = aclIndex(table);

    auto entry = newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.0", "255.255.255.0"),
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IP, "20.0.0.1"),
            u8Field(SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL, IPPROTO_TCP),
            u16Field(SAI_ACL_ENTRY_ATTR_FIELD_L4_DST_PORT, 22),
            packetAction(SAI_PACKET_ACTION_DROP) });

    ASSERT_EQ(2u, vppMock().aclCalls.size());

    const auto& call = vppMock().aclCalls[1];

    EXPECT_TRUE(call.is_replace);
    EXPECT_EQ(index, call.index);
    EXPECT_EQ(index, aclIndex(table));

    ASSERT_EQ(1u, call.rules.size());

    const auto& rule = call.rules[0];

    EXPECT_EQ(VPP_ACL_ACTION_API_DENY, rule.action);
    EXPECT_EQ("10.0.0.0/255.255.255.0", prefix(rule.src_prefix, rule.src_prefix_mask));
    EXPECT_EQ("20.0.0.1/255.255.255.255", prefix(rule.dst_prefix, rule.dst_prefix_mask));
    EXPECT_EQ(IPPROTO_TCP, rule.proto);
    EXPECT_EQ(22, rule.dstport_or_icmpcode_first);
    EXPECT_EQ(22, rule.dstport_or_icmpcode_last);
    EXPECT_STREQ("", rule.in_hwif_name);

    EXPECT_EQ(std::list<sai_object_id_t>{ entry }, entriesOf(table));
    EXPECT_TRUE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
}

TEST_F(SwitchVppAclCoreTest, ForwardEntryIsAPermitRule)
{
    auto table = createTable();

    newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_FORWARD) });

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ(VPP_ACL_ACTION_API_PERMIT, rules[0].action);
}

TEST_F(SwitchVppAclCoreTest, RulesAreOrderedByPriorityHighestFirst)
{
    auto table = createTable();

    for (auto priority: { 10, 30, 20 })
    {
        auto src = "10.0.0." + std::to_string(priority);

        newEntry(table, priority, {
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, src.c_str()),
                packetAction(SAI_PACKET_ACTION_DROP) });
    }

    auto rules = aclRules(table);

    ASSERT_EQ(3u, rules.size());
    EXPECT_EQ("10.0.0.30/255.255.255.255", prefix(rules[0].src_prefix, rules[0].src_prefix_mask));
    EXPECT_EQ("10.0.0.20/255.255.255.255", prefix(rules[1].src_prefix, rules[1].src_prefix_mask));
    EXPECT_EQ("10.0.0.10/255.255.255.255", prefix(rules[2].src_prefix, rules[2].src_prefix_mask));
}

TEST_F(SwitchVppAclCoreTest, EntryWithoutAddressesTakesTheIpFamilyOfItsTable)
{
    const std::vector<std::pair<std::vector<sai_acl_table_attr_t>, std::vector<int>>> cases = {
        { ipv4Fields(), { AF_INET } },
        { { SAI_ACL_TABLE_ATTR_FIELD_SRC_IPV6, SAI_ACL_TABLE_ATTR_FIELD_DST_IPV6 }, { AF_INET6 } },
        { { SAI_ACL_TABLE_ATTR_FIELD_SRC_IP, SAI_ACL_TABLE_ATTR_FIELD_SRC_IPV6 }, { AF_INET, AF_INET6 } },
        // a table matching on neither family, such as a VLAN one, takes both
        { { SAI_ACL_TABLE_ATTR_FIELD_OUTER_VLAN_ID }, { AF_INET, AF_INET6 } },
    };

    for (const auto& c: cases)
    {
        auto table = createTable(SAI_ACL_STAGE_INGRESS, c.first);

        newEntry(table, 10, {
                u8Field(SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL, IPPROTO_UDP),
                packetAction(SAI_PACKET_ACTION_FORWARD) });

        auto rules = aclRules(table);

        ASSERT_EQ(c.second.size(), rules.size());

        for (size_t i = 0; i < rules.size(); i++)
        {
            EXPECT_EQ(c.second[i], rules[i].src_prefix.sa_family);
            EXPECT_EQ(c.second[i], rules[i].dst_prefix.sa_family);
            EXPECT_EQ(IPPROTO_UDP, rules[i].proto);
        }
    }
}

TEST_F(SwitchVppAclCoreTest, UntranslatableEntryIsRejectedWithoutAVppCall)
{
    auto table = createTable();

    auto kept = newEntry(table, 20, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto rules = aclRules(table);
    auto calls = vppMock().aclCalls.size();

    // an IPv4 and an IPv6 address: no single rule can match both
    auto rejected = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

    EXPECT_NE(SAI_STATUS_SUCCESS, createEntry(rejected, table, 10, {
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.2"),
                ipv6Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IPV6, "2001:db8::1"),
                packetAction(SAI_PACKET_ACTION_DROP) }));

    EXPECT_EQ(calls, vppMock().aclCalls.size());
    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, rejected));
    EXPECT_EQ(std::list<sai_object_id_t>{ kept }, entriesOf(table));
    EXPECT_EQ(1u, aclRules(table).size());
    EXPECT_EQ(0, memcmp(rules.data(), aclRules(table).data(), sizeof(vpp_acl_rule_t)));
}

TEST_F(SwitchVppAclCoreTest, EntryVppRejectsIsNotCreatedAndLaterEntriesLeaveItOut)
{
    auto table = createTable();
    auto index = aclIndex(table);

    auto first = newEntry(table, 30, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    vppMock().aclAddReplaceResult = -1;

    auto rejected = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

    EXPECT_EQ(SAI_STATUS_FAILURE, createEntry(rejected, table, 20, {
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.2"),
                packetAction(SAI_PACKET_ACTION_DROP) }));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, rejected));
    EXPECT_EQ(std::list<sai_object_id_t>{ first }, entriesOf(table));
    EXPECT_EQ(1u, vppMock().acls.at(index).size());

    vppMock().aclAddReplaceResult = 0;

    auto third = newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.3"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto rules = aclRules(table);

    ASSERT_EQ(2u, rules.size());
    EXPECT_EQ("10.0.0.1/255.255.255.255", prefix(rules[0].src_prefix, rules[0].src_prefix_mask));
    EXPECT_EQ("10.0.0.3/255.255.255.255", prefix(rules[1].src_prefix, rules[1].src_prefix_mask));
    EXPECT_EQ((std::list<sai_object_id_t>{ first, third }), entriesOf(table));
}

TEST_F(SwitchVppAclCoreTest, EntryWithoutTableIsRejectedWithoutAVppCall)
{
    createTable();

    auto calls = vppMock().aclCalls.size();
    auto entry = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

    EXPECT_EQ(SAI_STATUS_FAILURE, create(SAI_OBJECT_TYPE_ACL_ENTRY, entry, {
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
                packetAction(SAI_PACKET_ACTION_DROP) }));

    EXPECT_EQ(calls, vppMock().aclCalls.size());
    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
}

TEST_F(SwitchVppAclCoreTest, EntrySetReprogramsTheTableInPlace)
{
    auto table = createTable();
    auto index = aclIndex(table);

    auto entry = newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    ASSERT_EQ(SAI_STATUS_SUCCESS, set(SAI_OBJECT_TYPE_ACL_ENTRY, entry,
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.9")));

    const auto& call = vppMock().aclCalls.back();

    EXPECT_TRUE(call.is_replace);
    EXPECT_EQ(index, call.index);
    ASSERT_EQ(1u, call.rules.size());
    EXPECT_EQ("10.0.0.9/255.255.255.255", prefix(call.rules[0].src_prefix, call.rules[0].src_prefix_mask));
}

TEST_F(SwitchVppAclCoreTest, EntrySetVppRejectsKeepsTheOldValue)
{
    auto table = createTable();

    auto entry = newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    vppMock().aclAddReplaceResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, set(SAI_OBJECT_TYPE_ACL_ENTRY, entry,
                ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.9")));

    sai_attribute_t attr = {};

    attr.id = SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_ACL_ENTRY, sai_serialize_object_id(entry), 1, &attr));
    EXPECT_EQ(ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1").value.aclfield.data.ip4,
            attr.value.aclfield.data.ip4);

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ("10.0.0.1/255.255.255.255", prefix(rules[0].src_prefix, rules[0].src_prefix_mask));

    // the next change is built from the old value
    vppMock().aclAddReplaceResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, set(SAI_OBJECT_TYPE_ACL_ENTRY, entry,
                packetAction(SAI_PACKET_ACTION_FORWARD)));

    rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ("10.0.0.1/255.255.255.255", prefix(rules[0].src_prefix, rules[0].src_prefix_mask));
    EXPECT_EQ(VPP_ACL_ACTION_API_PERMIT, rules[0].action);
}

TEST_F(SwitchVppAclCoreTest, EntrySetToAnUntranslatableValueKeepsTheOldValue)
{
    auto table = createTable();

    auto entry = newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto calls = vppMock().aclCalls.size();

    EXPECT_NE(SAI_STATUS_SUCCESS, set(SAI_OBJECT_TYPE_ACL_ENTRY, entry,
                ipv6Field(SAI_ACL_ENTRY_ATTR_FIELD_DST_IPV6, "2001:db8::1")));

    EXPECT_EQ(calls, vppMock().aclCalls.size());

    sai_attribute_t attr = {};

    attr.id = SAI_ACL_ENTRY_ATTR_FIELD_DST_IPV6;

    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_ACL_ENTRY, sai_serialize_object_id(entry), 1, &attr));
}

TEST_F(SwitchVppAclCoreTest, EntryRemoveDropsItsRules)
{
    auto table = createTable();

    auto removed = newEntry(table, 20, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });
    auto kept = newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.2"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, removed));

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ("10.0.0.2/255.255.255.255", prefix(rules[0].src_prefix, rules[0].src_prefix_mask));
    EXPECT_TRUE(vppMock().aclCalls.back().is_replace);
    EXPECT_EQ(std::list<sai_object_id_t>{ kept }, entriesOf(table));
    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, removed));
}

TEST_F(SwitchVppAclCoreTest, LastEntryRemoveBringsThePlaceholderBack)
{
    auto table = createTable();
    auto index = aclIndex(table);

    auto entry = newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    const auto& call = vppMock().aclCalls.back();

    // replaced, so the ports the table is bound to stop matching the old rule
    EXPECT_TRUE(call.is_replace);
    EXPECT_EQ(index, call.index);
    EXPECT_TRUE(isPlaceholder(call.rules));
    EXPECT_EQ(index, aclIndex(table));
    EXPECT_TRUE(entriesOf(table).empty());
}

TEST_F(SwitchVppAclCoreTest, EntryRemoveVppRejectsKeepsTheEntry)
{
    auto table = createTable();

    auto entry = newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    vppMock().aclAddReplaceResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    EXPECT_TRUE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
    EXPECT_EQ(std::list<sai_object_id_t>{ entry }, entriesOf(table));
    EXPECT_EQ(1u, aclRules(table).size());
    EXPECT_FALSE(isPlaceholder(aclRules(table)));

    vppMock().aclAddReplaceResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_ENTRY, entry));

    EXPECT_TRUE(isPlaceholder(aclRules(table)));
}

TEST_F(SwitchVppAclCoreTest, TableWithEntriesRemoveDeletesItsAclAndForgetsTheEntries)
{
    auto table = createTable();
    auto index = aclIndex(table);

    newEntry(table, 20, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });
    newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.2"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE, table));

    EXPECT_EQ(std::vector<uint32_t>{ index }, vppMock().aclDels);
    EXPECT_EQ(0u, m_sw->m_acl_tbl_rules_map.count(table));
    EXPECT_TRUE(vppMock().acls.empty());
}

TEST_F(SwitchVppAclCoreTest, InPortsEntryIsProgrammedOncePerPort)
{
    auto other = addPort("Ethernet4");
    auto table = createTable();

    newEntry(table, 10, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_IN_PORTS, { other, m_port }),
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto rules = aclRules(table);

    ASSERT_EQ(2u, rules.size());
    EXPECT_STREQ("Ethernet0", rules[0].in_hwif_name);
    EXPECT_STREQ("Ethernet4", rules[1].in_hwif_name);

    for (const auto& rule: rules)
    {
        EXPECT_EQ("10.0.0.1/255.255.255.255", prefix(rule.src_prefix, rule.src_prefix_mask));
        EXPECT_EQ(VPP_ACL_ACTION_API_DENY, rule.action);
    }
}

TEST_F(SwitchVppAclCoreTest, InPortsEntryIsLimitedToThePortsVppKnows)
{
    auto unknown = allocate(SAI_OBJECT_TYPE_PORT);
    auto table = createTable();

    newEntry(table, 20, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_IN_PORTS, { unknown, m_port }),
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_STREQ("Ethernet0", rules[0].in_hwif_name);

    // With none of its ports known the entry gets no rule, rather than one
    // that would match on every port the table is bound to
    newEntry(table, 10, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_IN_PORTS, { unknown }),
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.2"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ("10.0.0.1/255.255.255.255", prefix(rules[0].src_prefix, rules[0].src_prefix_mask));
}

TEST_F(SwitchVppAclCoreTest, InPortsEntryInAnEgressTableGetsNoRule)
{
    auto table = createTable(SAI_ACL_STAGE_EGRESS);

    newEntry(table, 20, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_IN_PORTS, { m_port }),
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    // bound outbound, VPP would match the port packets leave by instead
    EXPECT_TRUE(isPlaceholder(aclRules(table)));

    newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.2"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ("10.0.0.2/255.255.255.255", prefix(rules[0].src_prefix, rules[0].src_prefix_mask));
    EXPECT_STREQ("", rules[0].in_hwif_name);
}

TEST_F(SwitchVppAclCoreTest, RangeCreateAndRemoveDoNotReachVpp)
{
    auto range = createRange(SAI_ACL_RANGE_TYPE_L4_SRC_PORT_RANGE, 1000, 2000);

    EXPECT_TRUE(inStore(SAI_OBJECT_TYPE_ACL_RANGE, range));

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_RANGE, range));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_RANGE, range));
    EXPECT_TRUE(vppMock().calls.empty());
}

TEST_F(SwitchVppAclCoreTest, PortRangeWithoutProtocolBecomesAUdpAndATcpRule)
{
    auto table = createTable();
    auto range = createRange(SAI_ACL_RANGE_TYPE_L4_SRC_PORT_RANGE, 1000, 2000);

    newEntry(table, 10, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_ACL_RANGE_TYPE, { range }),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto rules = aclRules(table);

    ASSERT_EQ(2u, rules.size());
    EXPECT_EQ(IPPROTO_UDP, rules[0].proto);
    EXPECT_EQ(IPPROTO_TCP, rules[1].proto);

    for (const auto& rule: rules)
    {
        EXPECT_EQ(1000, rule.srcport_or_icmptype_first);
        EXPECT_EQ(2000, rule.srcport_or_icmptype_last);
        EXPECT_EQ(AF_INET, rule.src_prefix.sa_family);
        EXPECT_EQ(VPP_ACL_ACTION_API_DENY, rule.action);
    }
}

TEST_F(SwitchVppAclCoreTest, PortRangeWithAProtocolIsOneRule)
{
    auto table = createTable();
    auto range = createRange(SAI_ACL_RANGE_TYPE_L4_DST_PORT_RANGE, 5000, 6000);

    newEntry(table, 20, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_ACL_RANGE_TYPE, { range }),
            u8Field(SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL, IPPROTO_TCP),
            packetAction(SAI_PACKET_ACTION_DROP) });
    newEntry(table, 10, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_ACL_RANGE_TYPE, { range }),
            u8Field(SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL, IPPROTO_UDP),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto rules = aclRules(table);

    ASSERT_EQ(2u, rules.size());
    EXPECT_EQ(IPPROTO_TCP, rules[0].proto);
    EXPECT_EQ(IPPROTO_UDP, rules[1].proto);

    for (const auto& rule: rules)
    {
        EXPECT_EQ(5000, rule.dstport_or_icmpcode_first);
        EXPECT_EQ(6000, rule.dstport_or_icmpcode_last);
    }
}

TEST_F(SwitchVppAclCoreTest, SourceAndDestinationRangesShareARule)
{
    auto table = createTable();
    auto src = createRange(SAI_ACL_RANGE_TYPE_L4_SRC_PORT_RANGE, 1000, 2000);
    auto dst = createRange(SAI_ACL_RANGE_TYPE_L4_DST_PORT_RANGE, 5000, 6000);

    newEntry(table, 10, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_ACL_RANGE_TYPE, { src, dst }),
            u8Field(SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL, IPPROTO_TCP),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ(1000, rules[0].srcport_or_icmptype_first);
    EXPECT_EQ(2000, rules[0].srcport_or_icmptype_last);
    EXPECT_EQ(5000, rules[0].dstport_or_icmpcode_first);
    EXPECT_EQ(6000, rules[0].dstport_or_icmpcode_last);
}

TEST_F(SwitchVppAclCoreTest, PortRangeWithANonPortProtocolIsRejectedWithoutAVppCall)
{
    auto table = createTable();
    auto range = createRange(SAI_ACL_RANGE_TYPE_L4_SRC_PORT_RANGE, 1000, 2000);
    auto calls = vppMock().aclCalls.size();
    auto entry = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

    EXPECT_NE(SAI_STATUS_SUCCESS, createEntry(entry, table, 10, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_ACL_RANGE_TYPE, { range }),
            u8Field(SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL, IPPROTO_ICMP),
            packetAction(SAI_PACKET_ACTION_DROP) }));

    EXPECT_EQ(calls, vppMock().aclCalls.size());
    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_ENTRY, entry));
    EXPECT_TRUE(isPlaceholder(aclRules(table)));
}

TEST_F(SwitchVppAclCoreTest, EntryRangeSetReprogramsTheTable)
{
    auto table = createTable();
    auto narrow = createRange(SAI_ACL_RANGE_TYPE_L4_DST_PORT_RANGE, 5000, 5100);
    auto wide = createRange(SAI_ACL_RANGE_TYPE_L4_DST_PORT_RANGE, 5000, 6000);

    auto entry = newEntry(table, 10, {
            oidListField(SAI_ACL_ENTRY_ATTR_FIELD_ACL_RANGE_TYPE, { narrow }),
            u8Field(SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL, IPPROTO_TCP),
            packetAction(SAI_PACKET_ACTION_DROP) });

    ASSERT_EQ(SAI_STATUS_SUCCESS, set(SAI_OBJECT_TYPE_ACL_ENTRY, entry,
                oidListField(SAI_ACL_ENTRY_ATTR_FIELD_ACL_RANGE_TYPE, { wide })));

    auto rules = aclRules(table);

    ASSERT_EQ(1u, rules.size());
    EXPECT_EQ(5000, rules[0].dstport_or_icmpcode_first);
    EXPECT_EQ(6000, rules[0].dstport_or_icmpcode_last);
}

TEST_F(SwitchVppAclCoreTest, CounterReadsTheRuleOfItsEntry)
{
    auto table = createTable();
    auto counter = createCounter(table);

    newEntry(table, 20, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });
    newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.2"),
            packetAction(SAI_PACKET_ACTION_DROP),
            counterAction(counter) });

    auto index = aclIndex(table);

    vppMock().ruleStats[{ index, 0 }] = ruleStats(7, 700);
    vppMock().ruleStats[{ index, 1 }] = ruleStats(5, 500);

    uint64_t packets = 0, bytes = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, readCounter(counter, packets, bytes));

    EXPECT_EQ(5u, packets);
    EXPECT_EQ(500u, bytes);

    ASSERT_EQ(1u, vppMock().ruleStatsCalls.size());
    EXPECT_EQ(VPP_RULE_STATS_ACL, vppMock().ruleStatsCalls[0].type);
    EXPECT_EQ(index, vppMock().ruleStatsCalls[0].table_index);
    EXPECT_EQ(1u, vppMock().ruleStatsCalls[0].rule_index);
}

TEST_F(SwitchVppAclCoreTest, CounterOfAnEntryWithSeveralRulesSumsThem)
{
    auto table = createTable();
    auto counter = createCounter(table);

    // no protocol, so one rule for UDP and one for TCP
    newEntry(table, 10, {
            u16Field(SAI_ACL_ENTRY_ATTR_FIELD_L4_DST_PORT, 53),
            packetAction(SAI_PACKET_ACTION_DROP),
            counterAction(counter) });

    auto index = aclIndex(table);

    ASSERT_EQ(2u, aclRules(table).size());

    vppMock().ruleStats[{ index, 0 }] = ruleStats(3, 300);
    vppMock().ruleStats[{ index, 1 }] = ruleStats(4, 400);

    uint64_t packets = 0, bytes = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, readCounter(counter, packets, bytes));

    EXPECT_EQ(7u, packets);
    EXPECT_EQ(700u, bytes);
}

TEST_F(SwitchVppAclCoreTest, CounterLeavesOutARuleVppFailsToRead)
{
    auto table = createTable();
    auto counter = createCounter(table);

    newEntry(table, 10, {
            u16Field(SAI_ACL_ENTRY_ATTR_FIELD_L4_DST_PORT, 53),
            packetAction(SAI_PACKET_ACTION_DROP),
            counterAction(counter) });

    auto index = aclIndex(table);

    vppMock().ruleStatsFailures.insert({ index, 0 });
    vppMock().ruleStats[{ index, 1 }] = ruleStats(4, 400);

    uint64_t packets = 0, bytes = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, readCounter(counter, packets, bytes));

    EXPECT_EQ(4u, packets);
    EXPECT_EQ(400u, bytes);
    EXPECT_EQ(2u, vppMock().ruleStatsCalls.size());
}

TEST_F(SwitchVppAclCoreTest, CounterFollowsItsEntryWhenAHigherPriorityEntryIsAdded)
{
    auto table = createTable();
    auto counter = createCounter(table);

    newEntry(table, 10, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.2"),
            packetAction(SAI_PACKET_ACTION_DROP),
            counterAction(counter) });
    newEntry(table, 20, {
            ipv4Field(SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP, "10.0.0.1"),
            packetAction(SAI_PACKET_ACTION_DROP) });

    auto index = aclIndex(table);

    vppMock().ruleStats[{ index, 0 }] = ruleStats(7, 700);
    vppMock().ruleStats[{ index, 1 }] = ruleStats(5, 500);

    uint64_t packets = 0, bytes = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, readCounter(counter, packets, bytes));

    EXPECT_EQ(5u, packets);
    EXPECT_EQ(500u, bytes);
}

TEST_F(SwitchVppAclCoreTest, CounterWithoutAnEntryIsNotReadable)
{
    auto table = createTable();
    auto counter = createCounter(table);

    uint64_t packets = 0, bytes = 0;

    EXPECT_EQ(SAI_STATUS_FAILURE, readCounter(counter, packets, bytes));
    EXPECT_TRUE(vppMock().ruleStatsCalls.empty());
}

TEST_F(SwitchVppAclCoreTest, MemberOfAnUnboundGroupIsRecordedWithoutAVppCall)
{
    auto group = createGroup();
    auto table = createTable();
    auto calls = vppMock().calls.size();

    auto member = newMember(group, table, 10);

    EXPECT_EQ(calls, vppMock().calls.size());
    EXPECT_TRUE(vppMock().aclListCalls.empty());
    EXPECT_TRUE(inStore(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, member));
    EXPECT_EQ(std::list<sai_object_id_t>{ member }, m_sw->m_acl_tbl_grp_mbr_map[group]);
}

TEST_F(SwitchVppAclCoreTest, MembersOfABoundGroupAreListedOnThePortByPriority)
{
    auto group = createGroup();
    auto low = createTable();
    auto high = createTable();

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(m_port, group));

    newMember(group, low, 10);
    newMember(group, high, 20);

    auto& lists = vppMock().aclLists[ACL_PORT_HWIF];

    EXPECT_EQ((std::vector<uint32_t>{ aclIndex(high), aclIndex(low), m_sw->m_acl_default_swindex }),
            lists.ingress);
    EXPECT_TRUE(lists.egress.empty());
}

TEST_F(SwitchVppAclCoreTest, MemberOfAnEgressGroupIsListedOnTheEgressSide)
{
    auto group = createGroup(SAI_ACL_STAGE_EGRESS);
    auto table = createTable(SAI_ACL_STAGE_EGRESS);

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(m_port, group, false));

    newMember(group, table, 10);

    auto& lists = vppMock().aclLists[ACL_PORT_HWIF];

    EXPECT_EQ((std::vector<uint32_t>{ aclIndex(table), m_sw->m_acl_default_swindex }), lists.egress);
    EXPECT_TRUE(lists.ingress.empty());
}

TEST_F(SwitchVppAclCoreTest, MemberRemoveRebuildsThePortList)
{
    auto group = createGroup();
    auto low = createTable();
    auto high = createTable();

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(m_port, group));

    auto lowMember = newMember(group, low, 10);
    auto highMember = newMember(group, high, 20);

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, highMember));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, highMember));
    EXPECT_EQ((std::vector<uint32_t>{ aclIndex(low), m_sw->m_acl_default_swindex }),
            vppMock().aclLists[ACL_PORT_HWIF].ingress);

    // with no table left the port has no ACL at all, not even the default permit
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, lowMember));

    EXPECT_TRUE(vppMock().aclLists[ACL_PORT_HWIF].ingress.empty());
    EXPECT_TRUE(m_sw->m_acl_tbl_grp_mbr_map[group].empty());
}

TEST_F(SwitchVppAclCoreTest, MemberVppRejectsIsNotCreatedAndThePortListIsKept)
{
    auto group = createGroup();
    auto table = createTable();
    auto other = createTable();

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindGroup(m_port, group));

    newMember(group, table, 10);

    auto before = vppMock().aclLists[ACL_PORT_HWIF].ingress;
    auto member = allocate(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER);

    vppMock().aclListResult = -1;

    EXPECT_NE(SAI_STATUS_SUCCESS, createMember(member, group, other, 20));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, member));
    EXPECT_EQ(1u, m_sw->m_acl_tbl_grp_mbr_map[group].size());
    EXPECT_EQ(before, vppMock().aclLists[ACL_PORT_HWIF].ingress);
}

TEST_F(SwitchVppAclCoreTest, RemovingAMemberItsGroupDoesNotListFails)
{
    auto group = createGroup();
    auto table = createTable();
    auto member = allocate(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER);
    std::vector<sai_attribute_t> attrs(2);

    attrs[0].id = SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_GROUP_ID;
    attrs[0].value.oid = group;
    attrs[1].id = SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_ID;
    attrs[1].value.oid = table;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER,
                sai_serialize_object_id(member), m_switchId, (uint32_t)attrs.size(), attrs.data()));

    EXPECT_EQ(SAI_STATUS_FAILURE, remove(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, member));

    EXPECT_TRUE(inStore(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, member));
}

TEST_F(SwitchVppAclCoreTest, MemberOfAGroupWithAnUnsupportedStageIsNotCreated)
{
    auto group = createGroup(SAI_ACL_STAGE_PRE_INGRESS);
    auto table = createTable();
    auto member = allocate(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER);

    EXPECT_EQ(SAI_STATUS_FAILURE, createMember(member, group, table, 10));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, member));
    EXPECT_EQ(0u, m_sw->m_acl_tbl_grp_mbr_map.count(group));
}

TEST_F(SwitchVppAclCoreTest, MemberOfAGroupWithoutAStageIsNotCreated)
{
    auto group = allocate(SAI_OBJECT_TYPE_ACL_TABLE_GROUP);
    auto table = createTable();
    auto member = allocate(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER);

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_ACL_TABLE_GROUP, group, {}));

    EXPECT_EQ(SAI_STATUS_FAILURE, createMember(member, group, table, 10));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, member));
}

TEST_F(SwitchVppAclCoreTest, EmptyGroupRemoveMakesNoVppCall)
{
    auto group = createGroup();
    auto calls = vppMock().calls.size();

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_ACL_TABLE_GROUP, group));

    EXPECT_FALSE(inStore(SAI_OBJECT_TYPE_ACL_TABLE_GROUP, group));
    EXPECT_EQ(calls, vppMock().calls.size());
    EXPECT_TRUE(vppMock().aclListCalls.empty());
}
