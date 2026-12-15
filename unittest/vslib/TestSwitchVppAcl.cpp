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
