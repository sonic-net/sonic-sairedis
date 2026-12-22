#include "SwitchVppTestHarness.h"

#include "ResourceLimiter.h"
#include "meta/sai_serialize.h"

#include <gtest/gtest.h>

#include <deque>
#include <vector>

using namespace saivs;
using namespace saivs_test;

namespace
{
    struct PolicerAddCall
    {
        uint64_t cir;
        uint32_t index;
        bool is_replace;
    };

    std::vector<PolicerAddCall> policer_add_calls;
    std::vector<uint32_t> policer_del_calls;

    // Return codes handed to successive calls; empty means success.
    std::deque<int> policer_add_results;
    std::deque<int> policer_del_results;

    uint32_t next_policer_index;

    int nextResult(std::deque<int>& results)
    {
        SWSS_LOG_ENTER();

        if (results.empty())
        {
            return 0;
        }

        int result = results.front();
        results.pop_front();
        return result;
    }
}

extern "C" int __wrap_vpp_policer_add_replace(vpp_policer_t *in_policer, uint32_t *policer_index, bool is_replace)
{
    SWSS_LOG_ENTER();

    int ret = nextResult(policer_add_results);

    if (ret == 0 && !is_replace)
    {
        *policer_index = next_policer_index++;
    }

    policer_add_calls.push_back({in_policer->cir, *policer_index, is_replace});

    return ret;
}

extern "C" int __wrap_vpp_policer_del(uint32_t policer_index)
{
    SWSS_LOG_ENTER();

    policer_del_calls.push_back(policer_index);
    return nextResult(policer_del_results);
}

namespace
{
    class SwitchVppPolicerTest : public SwitchVppTest
    {
        protected:

            void SetUp() override
            {
                SwitchVppTest::SetUp();

                policer_add_calls.clear();
                policer_del_calls.clear();
                policer_add_results.clear();
                policer_del_results.clear();
                next_policer_index = 7;
            }

            void TearDown() override
            {
                m_sw->m_switchConfig->m_resourceLimiter.reset();

                SwitchVppTest::TearDown();
            }

            sai_status_t createPolicer(
                    sai_object_id_t policer,
                    uint64_t cir)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr;
                std::vector<sai_attribute_t> attrs;

                attr.id = SAI_POLICER_ATTR_METER_TYPE;
                attr.value.s32 = SAI_METER_TYPE_PACKETS;
                attrs.push_back(attr);
                attr.id = SAI_POLICER_ATTR_MODE;
                attr.value.s32 = SAI_POLICER_MODE_SR_TCM;
                attrs.push_back(attr);
                attr.id = SAI_POLICER_ATTR_CIR;
                attr.value.u64 = cir;
                attrs.push_back(attr);
                attr.id = SAI_POLICER_ATTR_CBS;
                attr.value.u64 = cir;
                attrs.push_back(attr);

                return m_sw->create(SAI_OBJECT_TYPE_POLICER, sai_serialize_object_id(policer),
                        m_switchId, (uint32_t)attrs.size(), attrs.data());
            }

            sai_status_t setCir(
                    sai_object_id_t policer,
                    uint64_t cir)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr;
                attr.id = SAI_POLICER_ATTR_CIR;
                attr.value.u64 = cir;
                return m_sw->set(SAI_OBJECT_TYPE_POLICER, sai_serialize_object_id(policer), &attr);
            }

            uint64_t cachedCir(
                    sai_object_id_t policer)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr;
                attr.id = SAI_POLICER_ATTR_CIR;
                attr.value.u64 = 0;
                EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_POLICER, policer, 1, &attr));
                return attr.value.u64;
            }

            sai_object_id_t newPolicerId()
            {
                SWSS_LOG_ENTER();

                return m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_POLICER, m_switchId);
            }
    };
}

TEST_F(SwitchVppPolicerTest, createRecordsVppPolicer)
{
    auto policer = newPolicerId();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createPolicer(policer, 100));

    ASSERT_EQ(1u, policer_add_calls.size());
    EXPECT_FALSE(policer_add_calls[0].is_replace);
    ASSERT_EQ(1u, m_sw->m_policer_map.count(policer));
    EXPECT_EQ(7u, m_sw->m_policer_map[policer].vpp_policer_index);
    EXPECT_TRUE(policer_del_calls.empty());
}

/*
 * The VPP policer made for a create that fails later is deleted and
 * forgotten.
 */
TEST_F(SwitchVppPolicerTest, failedCreateDeletesVppPolicer)
{
    m_sw->m_switchConfig->m_resourceLimiter = std::make_shared<ResourceLimiter>(0);
    m_sw->m_switchConfig->m_resourceLimiter->setObjectTypeLimit(SAI_OBJECT_TYPE_POLICER, 0);

    auto policer = newPolicerId();

    EXPECT_EQ(SAI_STATUS_INSUFFICIENT_RESOURCES, createPolicer(policer, 100));

    ASSERT_EQ(1u, policer_add_calls.size());
    EXPECT_EQ((std::vector<uint32_t>{7}), policer_del_calls);
    EXPECT_TRUE(m_sw->m_policer_map.empty());
}

TEST_F(SwitchVppPolicerTest, failedVppCreateRecordsNothing)
{
    policer_add_results.push_back(-1);

    auto policer = newPolicerId();

    EXPECT_EQ(SAI_STATUS_FAILURE, createPolicer(policer, 100));

    EXPECT_TRUE(policer_del_calls.empty());
    EXPECT_TRUE(m_sw->m_policer_map.empty());
}

/*
 * A set replaces the VPP policer in place with all the attributes, and is
 * cached only if VPP took it.
 */
TEST_F(SwitchVppPolicerTest, setReplacesVppPolicer)
{
    auto policer = newPolicerId();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createPolicer(policer, 100));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setCir(policer, 200));

    ASSERT_EQ(2u, policer_add_calls.size());
    EXPECT_TRUE(policer_add_calls[1].is_replace);
    EXPECT_EQ(7u, policer_add_calls[1].index);
    EXPECT_EQ(200u, policer_add_calls[1].cir);
    EXPECT_EQ(200u, cachedCir(policer));

    policer_add_results.push_back(-1);

    EXPECT_EQ(SAI_STATUS_FAILURE, setCir(policer, 300));
    EXPECT_EQ(200u, cachedCir(policer));
    EXPECT_EQ(7u, m_sw->m_policer_map[policer].vpp_policer_index);
}

TEST_F(SwitchVppPolicerTest, setOfUnknownPolicerFails)
{
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, setCir(newPolicerId(), 200));
    EXPECT_TRUE(policer_add_calls.empty());
}

TEST_F(SwitchVppPolicerTest, failedRemoveKeepsPolicer)
{
    auto policer = newPolicerId();
    auto sid = sai_serialize_object_id(policer);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createPolicer(policer, 100));

    policer_del_results.push_back(-1);

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_POLICER, sid));
    EXPECT_EQ(1u, m_sw->m_policer_map.count(policer));
    EXPECT_EQ(100u, cachedCir(policer));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_POLICER, sid));
    EXPECT_EQ((std::vector<uint32_t>{7, 7}), policer_del_calls);
    EXPECT_TRUE(m_sw->m_policer_map.empty());
}
