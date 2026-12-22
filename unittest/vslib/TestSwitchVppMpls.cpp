#include "SwitchVppTestHarness.h"

#include "ResourceLimiter.h"
#include "meta/sai_serialize.h"

#include <sys/socket.h>

#include <string>
#include <vector>

using namespace saivs;
using namespace saivs_test;

/*
 * SAI_OBJECT_TYPE_INSEG_ENTRY on VPP (SwitchVppMpls.cpp).
 *
 * Each in-segment entry is one VPP MPLS FIB path in table 0, keyed by
 * {label, eos}. A pop programs the eos=1 entry with an implicit-null out
 * label; a swap/push also programs eos=0 so a non-bottom label is handled.
 */

namespace
{
    const uint32_t MPLS_IMPLICIT_NULL = 3;
    const uint32_t RECURSIVE_SW_IF_INDEX = ~0u;

    sai_attribute_t s32Attr(
            sai_attr_id_t id,
            int32_t value)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr = {};
        attr.id = id;
        attr.value.s32 = value;

        return attr;
    }

    sai_attribute_t u8Attr(
            sai_attr_id_t id,
            uint8_t value)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr = {};
        attr.id = id;
        attr.value.u8 = value;

        return attr;
    }

    class SwitchVppMplsTest : public SwitchVppTest
    {
        protected:

            void SetUp() override
            {
                SwitchVppTest::SetUp();
                m_sw->nbr_env_read = true;
                m_sw->nbr_active = true;

                m_port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);
                ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                            SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(m_port), m_switchId, 0, nullptr));
                ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort("bobm0", "Ethernet0", m_port));

                m_rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
                sai_attribute_t rifAttrs[3] = {};
                rifAttrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
                rifAttrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;
                rifAttrs[1].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
                rifAttrs[1].value.oid = m_port;
                rifAttrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
                rifAttrs[2].value.oid = m_defaultVr;
                ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                            SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(m_rif), m_switchId, 3, rifAttrs));
            }

            /*
             * A next hop of the type given on m_rif, with the label stack given
             * unless it is null, and the extra attributes given.
             */
            sai_object_id_t addNextHop(
                    int32_t type,
                    const char *address,
                    std::vector<uint32_t> *labels = nullptr,
                    std::vector<sai_attribute_t> extra = {})
            {
                SWSS_LOG_ENTER();

                std::vector<sai_attribute_t> attrs(3);
                attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
                attrs[0].value.s32 = type;
                attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
                sai_deserialize_ip_address(address, attrs[1].value.ipaddr);
                attrs[2].id = SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID;
                attrs[2].value.oid = m_rif;

                if (labels)
                {
                    sai_attribute_t attr = {};
                    attr.id = SAI_NEXT_HOP_ATTR_LABELSTACK;
                    attr.value.u32list.count = static_cast<uint32_t>(labels->size());
                    attr.value.u32list.list = labels->data();
                    attrs.push_back(attr);
                }

                attrs.insert(attrs.end(), extra.begin(), extra.end());

                return addNextHop(attrs);
            }

            sai_object_id_t addNextHop(
                    const std::vector<sai_attribute_t>& attrs)
            {
                SWSS_LOG_ENTER();

                auto nh = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);

                EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                            SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh), m_switchId,
                            static_cast<uint32_t>(attrs.size()), attrs.data()));

                return nh;
            }

            std::string insegId(
                    uint32_t label) const
            {
                SWSS_LOG_ENTER();

                sai_inseg_entry_t entry = {};
                entry.switch_id = m_switchId;
                entry.label = label;

                return sai_serialize_inseg_entry(entry);
            }

            /* An in-segment entry for the label, forwarding to the next hop unless it is null */
            sai_status_t createInseg(
                    uint32_t label,
                    sai_object_id_t nextHop,
                    std::vector<sai_attribute_t> extra = {})
            {
                SWSS_LOG_ENTER();

                std::vector<sai_attribute_t> attrs;

                if (nextHop != SAI_NULL_OBJECT_ID)
                {
                    sai_attribute_t attr = {};
                    attr.id = SAI_INSEG_ENTRY_ATTR_NEXT_HOP_ID;
                    attr.value.oid = nextHop;
                    attrs.push_back(attr);
                }

                attrs.insert(attrs.end(), extra.begin(), extra.end());

                return m_sw->create(SAI_OBJECT_TYPE_INSEG_ENTRY, insegId(label), m_switchId,
                        static_cast<uint32_t>(attrs.size()), attrs.data());
            }

            sai_status_t removeInseg(
                    uint32_t label)
            {
                SWSS_LOG_ENTER();

                return m_sw->remove(SAI_OBJECT_TYPE_INSEG_ENTRY, insegId(label));
            }

            bool insegExists(
                    uint32_t label) const
            {
                SWSS_LOG_ENTER();

                auto it = m_sw->m_objectHash.find(SAI_OBJECT_TYPE_INSEG_ENTRY);

                return it != m_sw->m_objectHash.end() && it->second.count(insegId(label)) != 0;
            }

            const std::vector<VppMplsRouteCall>& mplsRouteCalls() const
            {
                SWSS_LOG_ENTER();

                return vppMock().mplsRouteCalls;
            }

            sai_object_id_t m_port = SAI_NULL_OBJECT_ID;
            sai_object_id_t m_rif = SAI_NULL_OBJECT_ID;
    };

}

TEST_F(SwitchVppMplsTest, popProgramsAttachedEosEntryWithUniformImplicitNull)
{
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_IP, "10.0.0.1");

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));
    EXPECT_TRUE(insegExists(100));

    EXPECT_EQ(std::vector<uint32_t>{0}, vppMock().mplsTableCalls);

    ASSERT_EQ(1u, mplsRouteCalls().size());
    const auto& call = mplsRouteCalls()[0];
    EXPECT_TRUE(call.isAdd);
    EXPECT_EQ(0u, call.tableId);
    EXPECT_EQ(100u, call.label);
    EXPECT_EQ(1u, call.eos);
    EXPECT_EQ(AF_INET, call.eosProtoAf);
    EXPECT_EQ("10.0.0.1", call.nextHop);
    EXPECT_EQ("bobm0", call.hwifName);
    EXPECT_EQ(RECURSIVE_SW_IF_INDEX, call.swIfIndex);

    // The SAI default pop TTL mode is uniform
    ASSERT_EQ(1u, call.labels.size());
    EXPECT_EQ(MPLS_IMPLICIT_NULL, call.labels[0].label);
    EXPECT_EQ(0u, call.labels[0].ttl);
    EXPECT_EQ(0u, call.labels[0].exp);
    EXPECT_EQ(1u, call.labels[0].is_uniform);
}

TEST_F(SwitchVppMplsTest, popTtlModeSelectsDispositionMode)
{
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_IP, "10.0.0.1");

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh,
                {s32Attr(SAI_INSEG_ENTRY_ATTR_POP_TTL_MODE, SAI_INSEG_ENTRY_POP_TTL_MODE_PIPE)}));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(101, nh,
                {s32Attr(SAI_INSEG_ENTRY_ATTR_POP_TTL_MODE, SAI_INSEG_ENTRY_POP_TTL_MODE_UNIFORM)}));

    ASSERT_EQ(2u, mplsRouteCalls().size());
    ASSERT_EQ(1u, mplsRouteCalls()[0].labels.size());
    EXPECT_EQ(0u, mplsRouteCalls()[0].labels[0].is_uniform);
    ASSERT_EQ(1u, mplsRouteCalls()[1].labels.size());
    EXPECT_EQ(1u, mplsRouteCalls()[1].labels[0].is_uniform);

    // VPP has one MPLS table, created once
    EXPECT_EQ(1u, vppMock().mplsTableCalls.size());
}

TEST_F(SwitchVppMplsTest, popToIpv6NextHopExposesIpv6Payload)
{
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_IP, "2001:db8::1");

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));

    ASSERT_EQ(1u, mplsRouteCalls().size());
    EXPECT_EQ(AF_INET6, mplsRouteCalls()[0].eosProtoAf);
    EXPECT_EQ("2001:db8::1", mplsRouteCalls()[0].nextHop);
}

TEST_F(SwitchVppMplsTest, mplsNextHopWithoutLabelsIsPop)
{
    std::vector<uint32_t> noLabels;
    auto unlabelled = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1");
    auto emptyStack = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.2", &noLabels);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, unlabelled));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(101, emptyStack));

    ASSERT_EQ(2u, mplsRouteCalls().size());
    for (const auto& call : mplsRouteCalls())
    {
        EXPECT_EQ(1u, call.eos);
        ASSERT_EQ(1u, call.labels.size());
        EXPECT_EQ(MPLS_IMPLICIT_NULL, call.labels[0].label);
    }
}

TEST_F(SwitchVppMplsTest, swapProgramsNonEosAndEosEntries)
{
    std::vector<uint32_t> labels = {200};
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));

    ASSERT_EQ(2u, mplsRouteCalls().size());
    EXPECT_EQ(0u, mplsRouteCalls()[0].eos);
    EXPECT_EQ(1u, mplsRouteCalls()[1].eos);

    for (const auto& call : mplsRouteCalls())
    {
        EXPECT_TRUE(call.isAdd);
        EXPECT_EQ(100u, call.label);
        EXPECT_EQ("bobm0", call.hwifName);

        // The out label takes the SAI defaults: uniform, with the default TTL
        ASSERT_EQ(1u, call.labels.size());
        EXPECT_EQ(200u, call.labels[0].label);
        EXPECT_EQ(MPLS_DEFAULT_OUT_TTL, call.labels[0].ttl);
        EXPECT_EQ(0u, call.labels[0].exp);
        EXPECT_EQ(1u, call.labels[0].is_uniform);
    }
}

TEST_F(SwitchVppMplsTest, pushKeepsLabelOrderAndPipeTtlAndExp)
{
    std::vector<uint32_t> labels = {200, 300, 400};
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels, {
            s32Attr(SAI_NEXT_HOP_ATTR_OUTSEG_TTL_MODE, SAI_OUTSEG_TTL_MODE_PIPE),
            u8Attr(SAI_NEXT_HOP_ATTR_OUTSEG_TTL_VALUE, 10),
            s32Attr(SAI_NEXT_HOP_ATTR_OUTSEG_EXP_MODE, SAI_OUTSEG_EXP_MODE_PIPE),
            u8Attr(SAI_NEXT_HOP_ATTR_OUTSEG_EXP_VALUE, 5)});

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));

    ASSERT_EQ(2u, mplsRouteCalls().size());
    const auto& stack = mplsRouteCalls()[1].labels;
    ASSERT_EQ(3u, stack.size());
    for (size_t i = 0; i < stack.size(); i++)
    {
        EXPECT_EQ(labels[i], stack[i].label);
        EXPECT_EQ(10u, stack[i].ttl);
        EXPECT_EQ(5u, stack[i].exp);
        EXPECT_EQ(0u, stack[i].is_uniform);
    }
}

TEST_F(SwitchVppMplsTest, outsegValuesOnlyApplyInPipeMode)
{
    // TTL and EXP values are only valid in pipe mode, which neither has here
    std::vector<uint32_t> labels = {200};
    auto uniform = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels, {
            u8Attr(SAI_NEXT_HOP_ATTR_OUTSEG_TTL_VALUE, 10),
            u8Attr(SAI_NEXT_HOP_ATTR_OUTSEG_EXP_VALUE, 5)});

    // Pipe TTL without a value keeps the default TTL; EXP stays uniform
    auto pipeTtl = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.2", &labels, {
            s32Attr(SAI_NEXT_HOP_ATTR_OUTSEG_TTL_MODE, SAI_OUTSEG_TTL_MODE_PIPE),
            s32Attr(SAI_NEXT_HOP_ATTR_OUTSEG_EXP_MODE, SAI_OUTSEG_EXP_MODE_UNIFORM),
            u8Attr(SAI_NEXT_HOP_ATTR_OUTSEG_EXP_VALUE, 5)});

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, uniform));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(101, pipeTtl));

    ASSERT_EQ(4u, mplsRouteCalls().size());

    const auto& uniformLabel = mplsRouteCalls()[1].labels.at(0);
    EXPECT_EQ(MPLS_DEFAULT_OUT_TTL, uniformLabel.ttl);
    EXPECT_EQ(0u, uniformLabel.exp);
    EXPECT_EQ(1u, uniformLabel.is_uniform);

    const auto& pipeTtlLabel = mplsRouteCalls()[3].labels.at(0);
    EXPECT_EQ(MPLS_DEFAULT_OUT_TTL, pipeTtlLabel.ttl);
    EXPECT_EQ(0u, pipeTtlLabel.exp);
    EXPECT_EQ(0u, pipeTtlLabel.is_uniform);
}

TEST_F(SwitchVppMplsTest, labelStackUpToVppMaximumIsAccepted)
{
    std::vector<uint32_t> labels;
    for (uint32_t i = 0; i < VPP_MPLS_MAX_LABELS; i++)
    {
        labels.push_back(1000 + i);
    }
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));

    ASSERT_EQ(2u, mplsRouteCalls().size());
    ASSERT_EQ(static_cast<size_t>(VPP_MPLS_MAX_LABELS), mplsRouteCalls()[1].labels.size());
    EXPECT_EQ(labels.back(), mplsRouteCalls()[1].labels.back().label);
}

TEST_F(SwitchVppMplsTest, labelStackDeeperThanVppMaximumIsRejected)
{
    // Programming it without its labels would turn the swap into a pop
    std::vector<uint32_t> labels(VPP_MPLS_MAX_LABELS + 1, 200);
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels);

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, createInseg(100, nh));
    EXPECT_TRUE(mplsRouteCalls().empty());
    EXPECT_FALSE(insegExists(100));
}

TEST_F(SwitchVppMplsTest, unsupportedNextHopTypeIsRejected)
{
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP, "10.0.0.1");

    EXPECT_EQ(SAI_STATUS_NOT_IMPLEMENTED, createInseg(100, nh));
    EXPECT_TRUE(mplsRouteCalls().empty());
    EXPECT_FALSE(insegExists(100));
}

TEST_F(SwitchVppMplsTest, nextHopWithoutTypeOrIpIsRejected)
{
    sai_attribute_t typeOnly = {};
    typeOnly.id = SAI_NEXT_HOP_ATTR_TYPE;
    typeOnly.value.s32 = SAI_NEXT_HOP_TYPE_MPLS;
    auto noIp = addNextHop({typeOnly});

    sai_attribute_t ipOnly = {};
    ipOnly.id = SAI_NEXT_HOP_ATTR_IP;
    sai_deserialize_ip_address("10.0.0.1", ipOnly.value.ipaddr);
    auto noType = addNextHop({ipOnly});

    EXPECT_NE(SAI_STATUS_SUCCESS, createInseg(100, noIp));
    EXPECT_NE(SAI_STATUS_SUCCESS, createInseg(101, noType));
    EXPECT_TRUE(mplsRouteCalls().empty());
    EXPECT_FALSE(insegExists(100));
    EXPECT_FALSE(insegExists(101));
}

TEST_F(SwitchVppMplsTest, nextHopWithoutRouterInterfaceIsRecursive)
{
    std::vector<sai_attribute_t> attrs(2);
    attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
    attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_IP;
    attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
    sai_deserialize_ip_address("10.0.0.1", attrs[1].value.ipaddr);
    auto noRif = addNextHop(attrs);

    // A RIF on a port VPP has no interface for
    auto port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port), m_switchId, 0, nullptr));
    auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
    sai_attribute_t rifAttrs[3] = {};
    rifAttrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    rifAttrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;
    rifAttrs[1].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
    rifAttrs[1].value.oid = port;
    rifAttrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
    rifAttrs[2].value.oid = m_defaultVr;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif), m_switchId, 3, rifAttrs));
    attrs.resize(3);
    attrs[2].id = SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID;
    attrs[2].value.oid = rif;
    auto unknownPort = addNextHop(attrs);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, noRif));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(101, unknownPort));

    ASSERT_EQ(2u, mplsRouteCalls().size());
    for (const auto& call : mplsRouteCalls())
    {
        EXPECT_EQ("", call.hwifName);
        EXPECT_EQ(RECURSIVE_SW_IF_INDEX, call.swIfIndex);
    }
}

TEST_F(SwitchVppMplsTest, nonForwardingEntryIsOnlyStored)
{
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_IP, "10.0.0.1");

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh,
                {s32Attr(SAI_INSEG_ENTRY_ATTR_PACKET_ACTION, SAI_PACKET_ACTION_DROP)}));
    EXPECT_TRUE(insegExists(100));
    EXPECT_TRUE(vppMock().mplsTableCalls.empty());
    EXPECT_TRUE(mplsRouteCalls().empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, removeInseg(100));
    EXPECT_FALSE(insegExists(100));
    EXPECT_TRUE(mplsRouteCalls().empty());
}

TEST_F(SwitchVppMplsTest, entryWithoutNextHopIsOnlyStored)
{
    // Neither no next hop nor a next hop group resolves to a single next hop
    auto group = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, m_switchId);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(101, group));
    EXPECT_TRUE(insegExists(100));
    EXPECT_TRUE(insegExists(101));
    EXPECT_TRUE(vppMock().mplsTableCalls.empty());
    EXPECT_TRUE(mplsRouteCalls().empty());
}

TEST_F(SwitchVppMplsTest, withoutLinuxNlEntryIsOnlyStored)
{
    m_sw->nbr_active = false;
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_IP, "10.0.0.1");

    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));
    EXPECT_TRUE(insegExists(100));
    EXPECT_TRUE(mplsRouteCalls().empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, removeInseg(100));
    EXPECT_FALSE(insegExists(100));
    EXPECT_TRUE(mplsRouteCalls().empty());
}

TEST_F(SwitchVppMplsTest, removeDeletesEveryProgrammedEosEntry)
{
    std::vector<uint32_t> labels = {200};
    auto swap = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels);
    auto pop = addNextHop(SAI_NEXT_HOP_TYPE_IP, "10.0.0.2");
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, swap));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(101, pop));
    vppMock().mplsRouteCalls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, removeInseg(100));
    EXPECT_FALSE(insegExists(100));
    ASSERT_EQ(2u, mplsRouteCalls().size());
    EXPECT_FALSE(mplsRouteCalls()[0].isAdd);
    EXPECT_EQ(0u, mplsRouteCalls()[0].eos);
    EXPECT_FALSE(mplsRouteCalls()[1].isAdd);
    EXPECT_EQ(1u, mplsRouteCalls()[1].eos);
    EXPECT_EQ(200u, mplsRouteCalls()[1].labels.at(0).label);

    vppMock().mplsRouteCalls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, removeInseg(101));
    EXPECT_FALSE(insegExists(101));
    ASSERT_EQ(1u, mplsRouteCalls().size());
    EXPECT_FALSE(mplsRouteCalls()[0].isAdd);
    EXPECT_EQ(1u, mplsRouteCalls()[0].eos);
    EXPECT_EQ(101u, mplsRouteCalls()[0].label);
}

TEST_F(SwitchVppMplsTest, entryVppFailsToRemoveIsKept)
{
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_IP, "10.0.0.1");
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));

    vppMock().mplsRouteResults = {0, -1};
    EXPECT_EQ(SAI_STATUS_FAILURE, removeInseg(100));
    EXPECT_TRUE(insegExists(100));

    ASSERT_EQ(SAI_STATUS_SUCCESS, removeInseg(100));
    EXPECT_FALSE(insegExists(100));
    EXPECT_EQ(3u, mplsRouteCalls().size());
}

TEST_F(SwitchVppMplsTest, failedAddUndoesEntriesAlreadyProgrammed)
{
    std::vector<uint32_t> labels = {200};
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels);

    // eos=0 is programmed, eos=1 fails, so eos=0 is removed again
    vppMock().mplsRouteResults = {0, -1};
    EXPECT_EQ(SAI_STATUS_FAILURE, createInseg(100, nh));
    EXPECT_FALSE(insegExists(100));

    ASSERT_EQ(3u, mplsRouteCalls().size());
    EXPECT_TRUE(mplsRouteCalls()[0].isAdd);
    EXPECT_EQ(0u, mplsRouteCalls()[0].eos);
    EXPECT_TRUE(mplsRouteCalls()[1].isAdd);
    EXPECT_EQ(1u, mplsRouteCalls()[1].eos);
    EXPECT_FALSE(mplsRouteCalls()[2].isAdd);
    EXPECT_EQ(0u, mplsRouteCalls()[2].eos);
}

TEST_F(SwitchVppMplsTest, failedRemoveRestoresEntriesAlreadyRemoved)
{
    std::vector<uint32_t> labels = {200};
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));
    vppMock().mplsRouteCalls.clear();

    // eos=0 is removed, eos=1 fails, so eos=0 is added back
    vppMock().mplsRouteResults = {0, -1};
    EXPECT_EQ(SAI_STATUS_FAILURE, removeInseg(100));
    EXPECT_TRUE(insegExists(100));

    ASSERT_EQ(3u, mplsRouteCalls().size());
    EXPECT_FALSE(mplsRouteCalls()[0].isAdd);
    EXPECT_EQ(0u, mplsRouteCalls()[0].eos);
    EXPECT_FALSE(mplsRouteCalls()[1].isAdd);
    EXPECT_EQ(1u, mplsRouteCalls()[1].eos);
    EXPECT_TRUE(mplsRouteCalls()[2].isAdd);
    EXPECT_EQ(0u, mplsRouteCalls()[2].eos);
    EXPECT_EQ("bobm0", mplsRouteCalls()[2].hwifName);
    EXPECT_EQ(200u, mplsRouteCalls()[2].labels.at(0).label);
}

TEST_F(SwitchVppMplsTest, firstFailedAddLeavesNothingToUndo)
{
    std::vector<uint32_t> labels = {200};
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels);

    vppMock().mplsRouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE, createInseg(100, nh));
    EXPECT_FALSE(insegExists(100));
    ASSERT_EQ(1u, mplsRouteCalls().size());
    EXPECT_TRUE(mplsRouteCalls()[0].isAdd);
}

TEST_F(SwitchVppMplsTest, entryNotStoredUndoesVppProgramming)
{
    std::vector<uint32_t> labels = {200};
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_MPLS, "10.0.0.1", &labels);

    m_sw->m_switchConfig->m_resourceLimiter = std::make_shared<ResourceLimiter>(0);
    m_sw->m_switchConfig->m_resourceLimiter->setObjectTypeLimit(SAI_OBJECT_TYPE_INSEG_ENTRY, 0);

    EXPECT_EQ(SAI_STATUS_INSUFFICIENT_RESOURCES, createInseg(100, nh));
    EXPECT_FALSE(insegExists(100));

    // Undone newest first
    ASSERT_EQ(4u, mplsRouteCalls().size());
    EXPECT_TRUE(mplsRouteCalls()[0].isAdd);
    EXPECT_TRUE(mplsRouteCalls()[1].isAdd);
    EXPECT_FALSE(mplsRouteCalls()[2].isAdd);
    EXPECT_EQ(1u, mplsRouteCalls()[2].eos);
    EXPECT_FALSE(mplsRouteCalls()[3].isAdd);
    EXPECT_EQ(0u, mplsRouteCalls()[3].eos);

    m_sw->m_switchConfig->m_resourceLimiter.reset();
}

TEST_F(SwitchVppMplsTest, mplsTableIsCreatedUntilVppTakesIt)
{
    auto nh = addNextHop(SAI_NEXT_HOP_TYPE_IP, "10.0.0.1");

    vppMock().mplsTableResult = -1;
    EXPECT_EQ(SAI_STATUS_FAILURE, createInseg(100, nh));
    EXPECT_FALSE(insegExists(100));
    EXPECT_TRUE(mplsRouteCalls().empty());

    vppMock().mplsTableResult = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(100, nh));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createInseg(101, nh));
    EXPECT_EQ((std::vector<uint32_t>{0, 0}), vppMock().mplsTableCalls);
    EXPECT_EQ(2u, mplsRouteCalls().size());
}
