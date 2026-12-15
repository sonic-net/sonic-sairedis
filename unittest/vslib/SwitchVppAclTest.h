#pragma once

#include "SwitchVppTestHarness.h"

#include "meta/sai_serialize.h"

#include <arpa/inet.h>

#include <cstring>
#include <list>
#include <string>
#include <vector>

namespace saivs_test
{
    static const char * const ACL_PORT_HWIF = "Ethernet0";

    /*
     * The ACL objects orchagent creates on a VPP switch - tables, entries,
     * ranges, counters and table groups - created, set and removed through
     * SwitchVpp, with the ACL plugin calls answered by vppMock(). The switch
     * has one port, on ACL_PORT_HWIF, that table groups can be bound to.
     */
    class SwitchVppAclTest : public SwitchVppTest
    {
        protected:

            void SetUp() override
            {
                SWSS_LOG_ENTER();

                SwitchVppTest::SetUp();

                if (HasFatalFailure())
                {
                    return;
                }

                m_port = addPort(ACL_PORT_HWIF);
            }

            sai_object_id_t allocate(
                    sai_object_type_t type)
            {
                SWSS_LOG_ENTER();

                return m_mgr->allocateNewObjectId(type, m_switchId);
            }

            sai_status_t create(
                    sai_object_type_t type,
                    sai_object_id_t oid,
                    const std::vector<sai_attribute_t>& attrs)
            {
                SWSS_LOG_ENTER();

                return m_sw->create(type, sai_serialize_object_id(oid), m_switchId,
                        (uint32_t)attrs.size(), attrs.data());
            }

            sai_status_t remove(
                    sai_object_type_t type,
                    sai_object_id_t oid)
            {
                SWSS_LOG_ENTER();

                return m_sw->remove(type, sai_serialize_object_id(oid));
            }

            sai_status_t set(
                    sai_object_type_t type,
                    sai_object_id_t oid,
                    const sai_attribute_t& attr)
            {
                SWSS_LOG_ENTER();

                return m_sw->set(type, sai_serialize_object_id(oid), &attr);
            }

            bool inStore(
                    sai_object_type_t type,
                    sai_object_id_t oid) const
            {
                SWSS_LOG_ENTER();

                const auto& objects = m_sw->m_objectHash.at(type);

                return objects.find(sai_serialize_object_id(oid)) != objects.end();
            }

            // A port, stored without going through VPP, on the VPP interface hwif
            sai_object_id_t addPort(
                    const std::string& hwif)
            {
                SWSS_LOG_ENTER();

                auto port = allocate(SAI_OBJECT_TYPE_PORT);

                EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_PORT,
                            sai_serialize_object_id(port), m_switchId, 0, nullptr));
                EXPECT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(hwif, hwif, port));

                return port;
            }

            /*
             * Tables.
             */

            // The match fields of an IPv4 table, as orchagent's L3 table has
            static std::vector<sai_acl_table_attr_t> ipv4Fields()
            {
                SWSS_LOG_ENTER();

                return {
                    SAI_ACL_TABLE_ATTR_FIELD_SRC_IP,
                    SAI_ACL_TABLE_ATTR_FIELD_DST_IP,
                    SAI_ACL_TABLE_ATTR_FIELD_IP_PROTOCOL,
                    SAI_ACL_TABLE_ATTR_FIELD_L4_SRC_PORT,
                    SAI_ACL_TABLE_ATTR_FIELD_L4_DST_PORT,
                };
            }

            static std::vector<sai_attribute_t> tableAttrs(
                    sai_acl_stage_t stage,
                    const std::vector<sai_acl_table_attr_t>& fields)
            {
                SWSS_LOG_ENTER();

                std::vector<sai_attribute_t> attrs;
                sai_attribute_t attr = {};

                attr.id = SAI_ACL_TABLE_ATTR_ACL_STAGE;
                attr.value.s32 = stage;
                attrs.push_back(attr);

                for (auto field: fields)
                {
                    attr = {};
                    attr.id = field;
                    attr.value.booldata = true;
                    attrs.push_back(attr);
                }

                return attrs;
            }

            sai_object_id_t createTable(
                    sai_acl_stage_t stage = SAI_ACL_STAGE_INGRESS,
                    const std::vector<sai_acl_table_attr_t>& fields = ipv4Fields())
            {
                SWSS_LOG_ENTER();

                auto table = allocate(SAI_OBJECT_TYPE_ACL_TABLE);

                EXPECT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_ACL_TABLE, table, tableAttrs(stage, fields)));

                return table;
            }

            // The index of the ACL VPP holds for a table, or ~0 for none
            uint32_t aclIndex(
                    sai_object_id_t table) const
            {
                SWSS_LOG_ENTER();

                auto it = m_sw->m_acl_swindex_map.find(table);

                return it == m_sw->m_acl_swindex_map.end() ? ~0u : it->second;
            }

            // The rules of the ACL VPP holds for a table
            std::vector<vpp_acl_rule_t> aclRules(
                    sai_object_id_t table) const
            {
                SWSS_LOG_ENTER();

                auto it = vppMock().acls.find(aclIndex(table));

                return it == vppMock().acls.end() ? std::vector<vpp_acl_rule_t>{} : it->second;
            }

            // What a table with no rule left holds: VPP refuses an ACL with no
            // rule, so a permit for destination 0.0.0.0/32, which matches nothing
            static bool isPlaceholder(
                    const std::vector<vpp_acl_rule_t>& rules)
            {
                SWSS_LOG_ENTER();

                return rules.size() == 1 &&
                    rules[0].action == VPP_ACL_ACTION_API_PERMIT &&
                    prefix(rules[0].dst_prefix, rules[0].dst_prefix_mask) == "0.0.0.0/255.255.255.255" &&
                    rules[0].src_prefix.sa_family == 0;
            }

            /*
             * Entries.
             */

            sai_status_t createEntry(
                    sai_object_id_t entry,
                    sai_object_id_t table,
                    uint32_t priority,
                    std::vector<sai_attribute_t> attrs)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = SAI_ACL_ENTRY_ATTR_PRIORITY;
                attr.value.u32 = priority;
                attrs.insert(attrs.begin(), attr);

                attr.id = SAI_ACL_ENTRY_ATTR_TABLE_ID;
                attr.value.oid = table;
                attrs.insert(attrs.begin(), attr);

                return create(SAI_OBJECT_TYPE_ACL_ENTRY, entry, attrs);
            }

            sai_object_id_t newEntry(
                    sai_object_id_t table,
                    uint32_t priority,
                    const std::vector<sai_attribute_t>& attrs)
            {
                SWSS_LOG_ENTER();

                auto entry = allocate(SAI_OBJECT_TYPE_ACL_ENTRY);

                EXPECT_EQ(SAI_STATUS_SUCCESS, createEntry(entry, table, priority, attrs));

                return entry;
            }

            // The entries listed under a table, in the order they were added
            std::list<sai_object_id_t> entriesOf(
                    sai_object_id_t table) const
            {
                SWSS_LOG_ENTER();

                auto it = m_sw->m_acl_tbl_rules_map.find(table);

                return it == m_sw->m_acl_tbl_rules_map.end() ? std::list<sai_object_id_t>{} : it->second;
            }

            static sai_attribute_t ipv4Field(
                    sai_acl_entry_attr_t id,
                    const char *addr,
                    const char *mask = "255.255.255.255")
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = id;
                attr.value.aclfield.enable = true;
                EXPECT_EQ(1, inet_pton(AF_INET, addr, &attr.value.aclfield.data.ip4));
                EXPECT_EQ(1, inet_pton(AF_INET, mask, &attr.value.aclfield.mask.ip4));

                return attr;
            }

            static sai_attribute_t ipv6Field(
                    sai_acl_entry_attr_t id,
                    const char *addr,
                    const char *mask = "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff")
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = id;
                attr.value.aclfield.enable = true;
                EXPECT_EQ(1, inet_pton(AF_INET6, addr, attr.value.aclfield.data.ip6));
                EXPECT_EQ(1, inet_pton(AF_INET6, mask, attr.value.aclfield.mask.ip6));

                return attr;
            }

            static sai_attribute_t u8Field(
                    sai_acl_entry_attr_t id,
                    uint8_t data,
                    uint8_t mask = 0xff)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = id;
                attr.value.aclfield.enable = true;
                attr.value.aclfield.data.u8 = data;
                attr.value.aclfield.mask.u8 = mask;

                return attr;
            }

            static sai_attribute_t u16Field(
                    sai_acl_entry_attr_t id,
                    uint16_t data,
                    uint16_t mask = 0xffff)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = id;
                attr.value.aclfield.enable = true;
                attr.value.aclfield.data.u16 = data;
                attr.value.aclfield.mask.u16 = mask;

                return attr;
            }

            static sai_attribute_t s32Field(
                    sai_acl_entry_attr_t id,
                    int32_t data)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = id;
                attr.value.aclfield.enable = true;
                attr.value.aclfield.data.s32 = data;

                return attr;
            }

            // An object list field, such as IN_PORTS or ACL_RANGE_TYPE. The list
            // is kept by the fixture, so the attribute stays valid for the test.
            sai_attribute_t oidListField(
                    sai_acl_entry_attr_t id,
                    const std::vector<sai_object_id_t>& oids)
            {
                SWSS_LOG_ENTER();

                m_lists.push_back(oids);

                sai_attribute_t attr = {};

                attr.id = id;
                attr.value.aclfield.enable = true;
                attr.value.aclfield.data.objlist.count = (uint32_t)m_lists.back().size();
                attr.value.aclfield.data.objlist.list = m_lists.back().data();

                return attr;
            }

            static sai_attribute_t packetAction(
                    sai_packet_action_t action)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = SAI_ACL_ENTRY_ATTR_ACTION_PACKET_ACTION;
                attr.value.aclaction.enable = true;
                attr.value.aclaction.parameter.s32 = action;

                return attr;
            }

            static sai_attribute_t counterAction(
                    sai_object_id_t counter)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = SAI_ACL_ENTRY_ATTR_ACTION_COUNTER;
                attr.value.aclaction.enable = true;
                attr.value.aclaction.parameter.oid = counter;

                return attr;
            }

            // An object list action, such as MIRROR_INGRESS, kept like oidListField()
            sai_attribute_t oidListAction(
                    sai_acl_entry_attr_t id,
                    const std::vector<sai_object_id_t>& oids)
            {
                SWSS_LOG_ENTER();

                m_lists.push_back(oids);

                sai_attribute_t attr = {};

                attr.id = id;
                attr.value.aclaction.enable = true;
                attr.value.aclaction.parameter.objlist.count = (uint32_t)m_lists.back().size();
                attr.value.aclaction.parameter.objlist.list = m_lists.back().data();

                return attr;
            }

            // "address/mask", as text
            static std::string prefix(
                    const vpp_ip_addr_t& addr,
                    const vpp_ip_addr_t& mask)
            {
                SWSS_LOG_ENTER();

                char a[INET6_ADDRSTRLEN] = {};
                char m[INET6_ADDRSTRLEN] = {};

                if (addr.sa_family == AF_INET)
                {
                    inet_ntop(AF_INET, &addr.addr.ip4.sin_addr, a, sizeof(a));
                    inet_ntop(AF_INET, &mask.addr.ip4.sin_addr, m, sizeof(m));
                }
                else if (addr.sa_family == AF_INET6)
                {
                    inet_ntop(AF_INET6, &addr.addr.ip6.sin6_addr, a, sizeof(a));
                    inet_ntop(AF_INET6, &mask.addr.ip6.sin6_addr, m, sizeof(m));
                }

                return std::string(a) + "/" + m;
            }

            /*
             * Ranges and counters.
             */

            sai_object_id_t createRange(
                    sai_acl_range_type_t type,
                    uint32_t min,
                    uint32_t max)
            {
                SWSS_LOG_ENTER();

                auto range = allocate(SAI_OBJECT_TYPE_ACL_RANGE);
                std::vector<sai_attribute_t> attrs(2);

                attrs[0].id = SAI_ACL_RANGE_ATTR_TYPE;
                attrs[0].value.s32 = type;
                attrs[1].id = SAI_ACL_RANGE_ATTR_LIMIT;
                attrs[1].value.u32range.min = min;
                attrs[1].value.u32range.max = max;

                EXPECT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_ACL_RANGE, range, attrs));

                return range;
            }

            sai_object_id_t createCounter(
                    sai_object_id_t table)
            {
                SWSS_LOG_ENTER();

                auto counter = allocate(SAI_OBJECT_TYPE_ACL_COUNTER);
                std::vector<sai_attribute_t> attrs(3);

                attrs[0].id = SAI_ACL_COUNTER_ATTR_TABLE_ID;
                attrs[0].value.oid = table;
                attrs[1].id = SAI_ACL_COUNTER_ATTR_ENABLE_PACKET_COUNT;
                attrs[1].value.booldata = true;
                attrs[2].id = SAI_ACL_COUNTER_ATTR_ENABLE_BYTE_COUNT;
                attrs[2].value.booldata = true;

                EXPECT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_ACL_COUNTER, counter, attrs));

                return counter;
            }

            static vpp_ace_stats_t ruleStats(
                    uint64_t packets,
                    uint64_t bytes)
            {
                SWSS_LOG_ENTER();

                vpp_ace_stats_t stats = {};

                stats.packets = packets;
                stats.bytes = bytes;

                return stats;
            }

            // Reads a counter's packets and bytes, as the flex counter poll does
            sai_status_t readCounter(
                    sai_object_id_t counter,
                    uint64_t& packets,
                    uint64_t& bytes)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attrs[2] = {};

                attrs[0].id = SAI_ACL_COUNTER_ATTR_PACKETS;
                attrs[1].id = SAI_ACL_COUNTER_ATTR_BYTES;

                auto status = m_sw->get(SAI_OBJECT_TYPE_ACL_COUNTER,
                        sai_serialize_object_id(counter), 2, attrs);

                packets = attrs[0].value.u64;
                bytes = attrs[1].value.u64;

                return status;
            }

            /*
             * Table groups.
             */

            sai_object_id_t createGroup(
                    sai_acl_stage_t stage = SAI_ACL_STAGE_INGRESS)
            {
                SWSS_LOG_ENTER();

                auto group = allocate(SAI_OBJECT_TYPE_ACL_TABLE_GROUP);
                sai_attribute_t attr = {};

                attr.id = SAI_ACL_TABLE_GROUP_ATTR_ACL_STAGE;
                attr.value.s32 = stage;

                EXPECT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_ACL_TABLE_GROUP, group, { attr }));

                return group;
            }

            sai_status_t createMember(
                    sai_object_id_t member,
                    sai_object_id_t group,
                    sai_object_id_t table,
                    uint32_t priority)
            {
                SWSS_LOG_ENTER();

                std::vector<sai_attribute_t> attrs(3);

                attrs[0].id = SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_GROUP_ID;
                attrs[0].value.oid = group;
                attrs[1].id = SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_ID;
                attrs[1].value.oid = table;
                attrs[2].id = SAI_ACL_TABLE_GROUP_MEMBER_ATTR_PRIORITY;
                attrs[2].value.u32 = priority;

                return create(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER, member, attrs);
            }

            sai_object_id_t newMember(
                    sai_object_id_t group,
                    sai_object_id_t table,
                    uint32_t priority)
            {
                SWSS_LOG_ENTER();

                auto member = allocate(SAI_OBJECT_TYPE_ACL_TABLE_GROUP_MEMBER);

                EXPECT_EQ(SAI_STATUS_SUCCESS, createMember(member, group, table, priority));

                return member;
            }

            // Binds a table group to a port, or unbinds with SAI_NULL_OBJECT_ID
            sai_status_t bindGroup(
                    sai_object_id_t port,
                    sai_object_id_t group,
                    bool ingress = true)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr = {};

                attr.id = ingress ? SAI_PORT_ATTR_INGRESS_ACL : SAI_PORT_ATTR_EGRESS_ACL;
                attr.value.oid = group;

                return set(SAI_OBJECT_TYPE_PORT, port, attr);
            }

            sai_object_id_t m_port = SAI_NULL_OBJECT_ID;

            // The object lists the attributes made by oidListField() point to
            std::list<std::vector<sai_object_id_t>> m_lists;
    };
}
