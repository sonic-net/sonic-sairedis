/*
 * Unit tests for NotificationProcessor::process_on_bfd_session_state_change.
 *
 * Covers the BFD stale-session filtering: notifications for BFD sessions
 * whose RID is no longer present in the local ASIC DB must be skipped, and
 * the notification forwarded to the OrchAgent must only contain sessions
 * that still exist. These lines are required by the "Check PR diff
 * coverage" CI gate (diff-cover, 80% threshold on changed lines).
 *
 * No Redis / SAI VS environment is needed: all external dependencies
 * (BaseRedisClient, NotificationProducerBase) are stubbed, and the vendor
 * SAI interface is the existing DummySaiInterface from meta/.
 */
#include "gtest/gtest.h"

#include "syncd/NotificationProcessor.h"
#include "syncd/VirtualOidTranslator.h"
#include "syncd/BaseRedisClient.h"
#include "syncd/NotificationProducerBase.h"

#include "lib/VirtualObjectIdManager.h"
#include "lib/OidIndexGenerator.h"
#include "lib/SwitchConfigContainer.h"
#include "meta/DummySaiInterface.h"
#include "meta/sai_serialize.h"

#include "swss/logger.h"
#include "swss/table.h"

#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace syncd;
using namespace sairedis;

namespace
{
    /*
     * Minimal OidIndexGenerator stub. Never used by these tests (no unknown
     * RID is ever translated), but required to construct the manager.
     */
    class StubOidIndexGenerator: public sairedis::OidIndexGenerator
    {
        public:

            uint64_t increment() override
            {
                return ++m_index;
            }

            std::vector<uint64_t> incrementBy(_In_ uint64_t count) override
            {
                std::vector<uint64_t> indexes;

                for (uint64_t i = 0; i < count; i++)
                    indexes.push_back(++m_index);

                return indexes;
            }

            void reset() override
            {
                m_index = 0;
            }

        private:

            uint64_t m_index = 0;
    };

    /*
     * In-memory BaseRedisClient stub. Only getVidForRid() is functional:
     * it answers from a pre-seeded rid->vid map, so a RID absent from the
     * map behaves exactly like a removed BFD session (no VID anywhere).
     */
    class StubRedisClient: public syncd::BaseRedisClient
    {
        public:

            void setVidForRid(_In_ sai_object_id_t rid, _In_ sai_object_id_t vid)
            {
                m_ridToVid[rid] = vid;
            }

            bool isRedisEnabled() const override
            {
                return false;
            }

            void clearLaneMap(_In_ sai_object_id_t) const override
            {
            }

            std::unordered_map<sai_uint32_t, sai_object_id_t> getLaneMap(
                    _In_ sai_object_id_t) const override
            {
                return {};
            }

            void saveLaneMap(_In_ sai_object_id_t,
                    _In_ const std::unordered_map<sai_uint32_t, sai_object_id_t>&) const override
            {
            }

            std::unordered_map<sai_object_id_t, sai_object_id_t> getVidToRidMap(
                    _In_ sai_object_id_t) const override
            {
                return {};
            }

            std::unordered_map<sai_object_id_t, sai_object_id_t> getRidToVidMap(
                    _In_ sai_object_id_t) const override
            {
                return {};
            }

            std::unordered_map<sai_object_id_t, sai_object_id_t> getVidToRidMap() const override
            {
                return {};
            }

            std::unordered_map<sai_object_id_t, sai_object_id_t> getRidToVidMap() const override
            {
                return {};
            }

            void setDummyAsicStateObject(_In_ sai_object_id_t) override
            {
            }

            void setDummyAsicStateObjects(_In_ size_t, _In_ const sai_object_id_t*) override
            {
            }

            void saveColdBootDiscoveredVids(_In_ sai_object_id_t,
                    _In_ const std::set<sai_object_id_t>&) override
            {
            }

            std::shared_ptr<std::string> getSwitchHiddenAttribute(
                    _In_ sai_object_id_t, _In_ const std::string&) override
            {
                return nullptr;
            }

            void saveSwitchHiddenAttribute(_In_ sai_object_id_t,
                    _In_ const std::string&, _In_ sai_object_id_t) override
            {
            }

            std::set<sai_object_id_t> getColdVids(_In_ sai_object_id_t) override
            {
                return {};
            }

            void setPortLanes(_In_ sai_object_id_t, _In_ sai_object_id_t,
                    _In_ const std::vector<uint32_t>&) override
            {
            }

            size_t getAsicObjectsSize(_In_ sai_object_id_t) const override
            {
                return 0;
            }

            int removePortFromLanesMap(_In_ sai_object_id_t, _In_ sai_object_id_t) const override
            {
                return 0;
            }

            void removeAsicObject(_In_ sai_object_id_t) const override
            {
            }

            void removeAsicObject(_In_ const sai_object_meta_key_t&) override
            {
            }

            void removeTempAsicObject(_In_ const sai_object_meta_key_t&) override
            {
            }

            void removeAsicObjects(_In_ const std::vector<std::string>&) override
            {
            }

            void removeTempAsicObjects(_In_ const std::vector<std::string>&) override
            {
            }

            void createAsicObject(_In_ const sai_object_meta_key_t&,
                    _In_ const std::vector<swss::FieldValueTuple>&) override
            {
            }

            void createTempAsicObject(_In_ const sai_object_meta_key_t&,
                    _In_ const std::vector<swss::FieldValueTuple>&) override
            {
            }

            void createAsicObjects(
                    _In_ const std::unordered_map<std::string, std::vector<swss::FieldValueTuple>>&) override
            {
            }

            void createTempAsicObjects(
                    _In_ const std::unordered_map<std::string, std::vector<swss::FieldValueTuple>>&) override
            {
            }

            void setVidAndRidMap(
                    _In_ const std::unordered_map<sai_object_id_t, sai_object_id_t>&) override
            {
            }

            std::vector<std::string> getAsicStateKeys() const override
            {
                return {};
            }

            std::vector<std::string> getAsicStateSwitchesKeys() const override
            {
                return {};
            }

            void removeColdVid(_In_ sai_object_id_t) override
            {
            }

            std::unordered_map<std::string, std::string> getAttributesFromAsicKey(
                    _In_ const std::string&) const override
            {
                return {};
            }

            bool hasNoHiddenKeysDefined() const override
            {
                return false;
            }

            void removeVidAndRid(_In_ sai_object_id_t, _In_ sai_object_id_t) override
            {
            }

            void removeVidsAndRids(_In_ size_t, _In_ const sai_object_id_t*,
                    _In_ const sai_object_id_t*) override
            {
            }

            void insertVidAndRid(_In_ sai_object_id_t, _In_ sai_object_id_t) override
            {
            }

            void insertVidsAndRids(_In_ size_t, _In_ const sai_object_id_t*,
                    _In_ const sai_object_id_t*) override
            {
            }

            sai_object_id_t getVidForRid(_In_ sai_object_id_t rid) override
            {
                auto it = m_ridToVid.find(rid);

                return it == m_ridToVid.end() ? SAI_NULL_OBJECT_ID : it->second;
            }

            sai_object_id_t getRidForVid(_In_ sai_object_id_t) override
            {
                return SAI_NULL_OBJECT_ID;
            }

            void getVidsForRids(_In_ size_t count, _In_ const sai_object_id_t* rids,
                    _Out_ sai_object_id_t* vids) override
            {
                for (size_t i = 0; i < count; i++)
                    vids[i] = getVidForRid(rids[i]);
            }

            void removeAsicStateTable() override
            {
            }

            void removeTempAsicStateTable() override
            {
            }

            std::map<sai_object_id_t, swss::TableDump> getAsicView() override
            {
                return {};
            }

            std::map<sai_object_id_t, swss::TableDump> getTempAsicView() override
            {
                return {};
            }

            void setAsicObject(_In_ const sai_object_meta_key_t&,
                    _In_ const std::string&, _In_ const std::string&) override
            {
            }

            void setTempAsicObject(_In_ const sai_object_meta_key_t&,
                    _In_ const std::string&, _In_ const std::string&) override
            {
            }

            void processFlushEvent(_In_ sai_object_id_t, _In_ sai_object_id_t,
                    _In_ sai_object_id_t, _In_ sai_fdb_flush_entry_type_t) override
            {
            }

        private:

            std::map<sai_object_id_t, sai_object_id_t> m_ridToVid;
    };

    /*
     * Records every notification the processor forwards to the OrchAgent.
     */
    class RecordingProducer: public syncd::NotificationProducerBase
    {
        public:

            void send(_In_ const std::string& op, _In_ const std::string& data,
                    _In_ const std::vector<swss::FieldValueTuple>&) override
            {
                ops.push_back(op);
                datas.push_back(data);
            }

            std::vector<std::string> ops;
            std::vector<std::string> datas;
    };

    class NotificationProcessorBfdTest: public ::testing::Test
    {
        protected:

            void SetUp() override
            {
                swss::Logger::getInstance().setMinPrio(swss::Logger::SWSS_DEBUG);

                m_client = std::make_shared<StubRedisClient>();
                m_producer = std::make_shared<RecordingProducer>();

                m_processor = std::make_shared<NotificationProcessor>(
                        m_producer,
                        m_client,
                        [](const swss::KeyOpFieldsValuesTuple&) {});

                auto oidGenerator = std::make_shared<StubOidIndexGenerator>();
                auto switchConfigs = std::make_shared<SwitchConfigContainer>();
                auto vendorSai = std::make_shared<saimeta::DummySaiInterface>();
                auto manager = std::make_shared<VirtualObjectIdManager>(
                        0, switchConfigs, oidGenerator);

                /* m_translator is public (TODO to private) on purpose */
                m_processor->m_translator = std::make_shared<VirtualOidTranslator>(
                        m_client, manager, vendorSai);
            }

            /*
             * Feed a serialized BFD session state notification through the
             * public synchronous processing entry point.
             */
            void processBfdNotification(
                    _In_ uint32_t count,
                    _In_ const sai_bfd_session_state_notification_t *data) const
            {
                std::string serialized = sai_serialize_bfd_session_state_ntf(count, data);

                swss::KeyOpFieldsValuesTuple item;

                std::get<0>(item) = SAI_SWITCH_NOTIFICATION_NAME_BFD_SESSION_STATE_CHANGE;
                std::get<1>(item) = serialized;
                std::get<2>(item) = {};

                m_processor->syncProcessNotification(item);
            }

            std::shared_ptr<StubRedisClient> m_client;
            std::shared_ptr<RecordingProducer> m_producer;
            std::shared_ptr<NotificationProcessor> m_processor;
    };
}

/*
 * A notification that contains only sessions removed from the local ASIC DB
 * must be fully swallowed: no notification is forwarded to the OrchAgent.
 * Before the fix this path threw while translating a stale RID.
 */
TEST_F(NotificationProcessorBfdTest, RemovedSessionsAreSkipped)
{
    const sai_object_id_t staleRid = 0x30000000000001;

    sai_bfd_session_state_notification_t data[2];

    memset(data, 0, sizeof(data));

    data[0].bfd_session_id = staleRid;
    data[0].session_state = SAI_BFD_SESSION_STATE_DOWN;
    data[1].bfd_session_id = staleRid;
    data[1].session_state = SAI_BFD_SESSION_STATE_UP;

    processBfdNotification(2, data);

    EXPECT_TRUE(m_producer->ops.empty());
    EXPECT_TRUE(m_producer->datas.empty());
}

/*
 * A mixed notification must drop the removed sessions and forward only the
 * valid ones, with the RID translated to the VID and count adjusted.
 */
TEST_F(NotificationProcessorBfdTest, ValidSessionsAreForwardedAfterStaleOnesAreDropped)
{
    const sai_object_id_t staleRid = 0x30000000000002;
    const sai_object_id_t validRid = 0x30000000000003;
    const sai_object_id_t validVid = 0x10000000000003;

    m_client->setVidForRid(validRid, validVid);

    sai_bfd_session_state_notification_t data[3];

    memset(data, 0, sizeof(data));

    data[0].bfd_session_id = staleRid;
    data[0].session_state = SAI_BFD_SESSION_STATE_DOWN;
    data[1].bfd_session_id = validRid;
    data[1].session_state = SAI_BFD_SESSION_STATE_UP;
    data[2].bfd_session_id = staleRid;
    data[2].session_state = SAI_BFD_SESSION_STATE_UP;

    processBfdNotification(3, data);

    ASSERT_EQ(static_cast<size_t>(1), m_producer->ops.size());
    EXPECT_EQ(std::string(SAI_SWITCH_NOTIFICATION_NAME_BFD_SESSION_STATE_CHANGE),
            m_producer->ops.at(0));

    uint32_t count = 0;
    sai_bfd_session_state_notification_t *ntf = nullptr;

    sai_deserialize_bfd_session_state_ntf(m_producer->datas.at(0), count, &ntf);

    EXPECT_EQ(static_cast<uint32_t>(1), count);
    ASSERT_NE(nullptr, ntf);
    EXPECT_EQ(validVid, ntf[0].bfd_session_id);
    EXPECT_EQ(SAI_BFD_SESSION_STATE_UP, ntf[0].session_state);

    sai_deserialize_free_bfd_session_state_ntf(count, ntf);
}

/*
 * A notification with a single valid session is forwarded unchanged in
 * content (count of one, RID translated to VID).
 */
TEST_F(NotificationProcessorBfdTest, SingleValidSessionIsForwarded)
{
    const sai_object_id_t validRid = 0x30000000000004;
    const sai_object_id_t validVid = 0x10000000000004;

    m_client->setVidForRid(validRid, validVid);

    sai_bfd_session_state_notification_t data[1];

    memset(data, 0, sizeof(data));

    data[0].bfd_session_id = validRid;
    data[0].session_state = SAI_BFD_SESSION_STATE_UP;

    processBfdNotification(1, data);

    ASSERT_EQ(static_cast<size_t>(1), m_producer->ops.size());

    uint32_t count = 0;
    sai_bfd_session_state_notification_t *ntf = nullptr;

    sai_deserialize_bfd_session_state_ntf(m_producer->datas.at(0), count, &ntf);

    EXPECT_EQ(static_cast<uint32_t>(1), count);
    ASSERT_NE(nullptr, ntf);
    EXPECT_EQ(validVid, ntf[0].bfd_session_id);

    sai_deserialize_free_bfd_session_state_ntf(count, ntf);
}
