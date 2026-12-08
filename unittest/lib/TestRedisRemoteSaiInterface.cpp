#include "RedisRemoteSaiInterface.h"
#include "ContextConfigContainer.h"
#include "ContextConfig.h"
#include "RedisChannel.h"
#include "ZeroMQChannel.h"
#include "sairediscommon.h"
#include "meta/sai_serialize.h"
#include "swss/json.h"

#include <gtest/gtest.h>
#include <unistd.h>
#include <zmq.h>

#include <array>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>

using namespace sairedis;
using namespace std;
using namespace swss;

class TestRedisRemoteSaiInterfaceMockChannel : public RedisChannel
{
public:
  TestRedisRemoteSaiInterfaceMockChannel(_In_ const string &dbAsic,
              _In_ Channel::Callback callback) : RedisChannel(dbAsic, callback) {
      SWSS_LOG_ENTER();
    }

  sai_status_t wait(
      _In_ const string &command,
      _Out_ KeyOpFieldsValuesTuple &kco)
    {
      SWSS_LOG_ENTER();

      if (m_wait_mock)
      {
          return m_wait_mock(command, kco);
      }
      return SAI_STATUS_SUCCESS;
    }

  void set(
      _In_ const string &key,
      _In_ const vector<FieldValueTuple> &values,
      _In_ const string &command) override
    {
      SWSS_LOG_ENTER();

      m_set_key = key;
      m_set_values = values;
      m_set_command = command;
    }

  function<sai_status_t(const string &command, KeyOpFieldsValuesTuple &kco)> m_wait_mock;
  string m_set_key;
  vector<FieldValueTuple> m_set_values;
  string m_set_command;
};

// Helper: build a ContextConfig with a given zmq state and unique IPC
// endpoints, so each test stands up its own ZMQ socket files without
// colliding with siblings under /tmp.
static std::shared_ptr<ContextConfig> makeCtx(
        context_config_zmq_state_t state,
        const std::string& tag)
{
    SWSS_LOG_ENTER();

    auto cc = std::make_shared<ContextConfig>(
            0, "syncd", "ASIC_DB", "COUNTERS_DB", "FLEX_COUNTER_DB", "STATE_DB");
    cc->m_zmqEnable = state;
    cc->m_zmqEndpoint    = "ipc:///tmp/test_rrsi_" + tag + "_ep";
    cc->m_zmqNtfEndpoint = "ipc:///tmp/test_rrsi_" + tag + "_ntf_ep";
    return cc;
}

TEST(RedisRemoteSaiInterface, queryStatsCapabilityNegative)
{
    auto ctx = ContextConfigContainer::loadFromFile("foo");
    auto rec = std::make_shared<Recorder>();

    RedisRemoteSaiInterface sai(ctx->get(0), nullptr, rec);

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER,
              sai.queryStatsCapability(0,
                SAI_OBJECT_TYPE_NULL,
                0));
}

TEST(RedisRemoteSaiInterface, setSecondaryPollFactor)
{
    auto ctx = ContextConfigContainer::loadFromFile("foo");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(ctx->get(0), nullptr, rec);

    auto channel = make_shared<TestRedisRemoteSaiInterfaceMockChannel>(
            sai.m_contextConfig->m_dbAsic,
            std::bind(&RedisRemoteSaiInterface::handleNotification,
                      &sai,
                      placeholders::_1,
                      placeholders::_2,
                      placeholders::_3));
    sai.m_communicationChannel = channel;

    string group = "PORT_STAT_COUNTER";
    string factor = "2";
    sai_redis_flex_counter_group_secondary_poll_factor_parameter_t param{};
    param.counter_group_name.list =
        reinterpret_cast<int8_t *>(const_cast<char *>(group.c_str()));
    param.counter_group_name.count = static_cast<uint32_t>(group.size());
    param.secondary_poll_factor.list =
        reinterpret_cast<int8_t *>(const_cast<char *>(factor.c_str()));
    param.secondary_poll_factor.count = static_cast<uint32_t>(factor.size());

    sai_attribute_t attr{};
    attr.id = SAI_REDIS_SWITCH_ATTR_FLEX_COUNTER_GROUP_SECONDARY_POLL_FACTOR;
    attr.value.ptr = &param;

    EXPECT_EQ(SAI_STATUS_SUCCESS,
              sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));
    EXPECT_EQ(group, channel->m_set_key);
    EXPECT_EQ(REDIS_FLEX_COUNTER_COMMAND_SET_GROUP, channel->m_set_command);
    ASSERT_EQ(1u, channel->m_set_values.size());
    EXPECT_EQ(SECONDARY_POLL_FACTOR_FIELD, fvField(channel->m_set_values[0]));
    EXPECT_EQ(factor, fvValue(channel->m_set_values[0]));
}

TEST(RedisRemoteSaiInterface, setSecondaryPollFactorNullPayload)
{
    auto ctx = ContextConfigContainer::loadFromFile("foo");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(ctx->get(0), nullptr, rec);

    sai_attribute_t attr{};
    attr.id = SAI_REDIS_SWITCH_ATTR_FLEX_COUNTER_GROUP_SECONDARY_POLL_FACTOR;
    attr.value.ptr = nullptr;

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER,
              sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));
}

TEST(RedisRemoteSaiInterface, queryStatsStCapability)
{
    SWSS_LOG_ENTER();

    auto ctx = ContextConfigContainer::loadFromFile("foo");
    auto rec = make_shared<Recorder>();

    RedisRemoteSaiInterface sai(ctx->get(0), nullptr, rec);

    sai.m_communicationChannel = std::make_shared<TestRedisRemoteSaiInterfaceMockChannel>(
        sai.m_contextConfig->m_dbAsic,
        std::bind(&RedisRemoteSaiInterface::handleNotification, &sai, placeholders::_1, placeholders::_2, placeholders::_3));

    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER,
              sai.queryStatsStCapability(0,
                                         SAI_OBJECT_TYPE_NULL,
                                         0));

    dynamic_cast<TestRedisRemoteSaiInterfaceMockChannel& >(*sai.m_communicationChannel).m_wait_mock =
        [](const string &command, KeyOpFieldsValuesTuple &kco) -> sai_status_t
    {
        SWSS_LOG_ENTER();

        kfvFieldsValues(kco).push_back(make_pair("", "0,1"));
        kfvFieldsValues(kco).push_back(make_pair("", "0,1"));
        kfvFieldsValues(kco).push_back(make_pair("", "100,100"));
        kfvFieldsValues(kco).push_back(make_pair("", "2"));

        return SAI_STATUS_SUCCESS;
    };

    vector<sai_stat_st_capability_t> buffer;
    buffer.resize(96);
    sai_stat_st_capability_list_t stats_capability;
    stats_capability.count = static_cast<uint32_t>(buffer.size());
    stats_capability.list = buffer.data();
    EXPECT_EQ(SAI_STATUS_SUCCESS,
              sai.queryStatsStCapability(0,
                                         SAI_OBJECT_TYPE_PORT,
                                         &stats_capability));
}

// -------- Init scenarios: file opinion drives the initial channel choice --------

// File explicitly enables ZMQ: init creates a ZeroMQChannel and the
// resolved communication mode locks to ZMQ_SYNC.
TEST(RedisRemoteSaiInterface, initSetsUpZmqChannelWhenJsonEnablesZmq)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_ENABLED, "init_enabled");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    EXPECT_NE(dynamic_cast<ZeroMQChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);
    EXPECT_TRUE(sai.m_syncMode);
}

// File is silent on zmq_enable (EMPTY): init falls to the default Redis
// channel; the resolved mode stays at the constructor default REDIS_ASYNC.
TEST(RedisRemoteSaiInterface, initSetsUpRedisChannelWhenJsonZmqIsEmpty)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_EMPTY, "init_empty");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC);
}

// File explicitly disables ZMQ: init falls to Redis (file authoritative).
TEST(RedisRemoteSaiInterface, initSetsUpRedisChannelWhenJsonDisablesZmq)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_DISABLED, "init_disabled");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC);
}

// -------- COMM_MODE attr: file ENABLED is authoritative, attr is ignored --------

// File ENABLED + attr requesting ZMQ_SYNC: redundant, the early-return
// guard fires; nothing changes.
TEST(RedisRemoteSaiInterface, commModeIgnoredWhenJsonEnabledAndAttrIsZmqSync)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_ENABLED, "ignored_zmq");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    ASSERT_NE(dynamic_cast<ZeroMQChannel*>(sai.m_communicationChannel.get()), nullptr);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<ZeroMQChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);
}

// File ENABLED + attr requesting REDIS_ASYNC: caller's attempt to downgrade
// the transport is rejected; the file's intent wins.
TEST(RedisRemoteSaiInterface, commModeIgnoredWhenJsonEnabledAndAttrIsRedisAsync)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_ENABLED, "ignored_async");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<ZeroMQChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);
}

// File ENABLED + attr requesting REDIS_SYNC: same. File authoritative.
TEST(RedisRemoteSaiInterface, commModeIgnoredWhenJsonEnabledAndAttrIsRedisSync)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_ENABLED, "ignored_sync");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_REDIS_SYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<ZeroMQChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);
}

// -------- COMM_MODE attr: file EMPTY, caller drives --------

// File EMPTY + attr ZMQ_SYNC: caller promotes the transport to ZMQ.
// m_zmqEnable stays EMPTY: the file did not enable ZMQ, the caller did.
TEST(RedisRemoteSaiInterface, commModePromotesToZmqWhenJsonEmpty)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_EMPTY, "empty_to_zmq");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    ASSERT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<ZeroMQChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);

    // The file's opinion is not mutated by a runtime caller. That
    // invariant is what lets a subsequent attr toggle work; see
    // commModeCanSwitchBackWhenJsonEmpty below.
    EXPECT_EQ(sai.m_contextConfig->m_zmqEnable, CONTEXT_CONFIG_ZMQ_EMPTY);
}

// File EMPTY + attr REDIS_ASYNC: just takes the attr value.
TEST(RedisRemoteSaiInterface, commModeRedisAsyncWhenJsonEmpty)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_EMPTY, "empty_async");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC);
    EXPECT_FALSE(sai.m_syncMode);
}

// File EMPTY + attr REDIS_SYNC: just takes the attr value, sync mode on.
TEST(RedisRemoteSaiInterface, commModeRedisSyncWhenJsonEmpty)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_EMPTY, "empty_sync");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_REDIS_SYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_SYNC);
    EXPECT_TRUE(sai.m_syncMode);
}

// With a file-silent context, the caller can toggle the communication
// mode back and forth via the COMM_MODE attr. The COMM_MODE handler keys
// its file-authoritative early return off m_zmqEnable; as long as that
// field reflects only what the file said (EMPTY here) and is not mutated
// by runtime callers, the early return never fires for a runtime-driven
// transition, and every toggle is honored.
TEST(RedisRemoteSaiInterface, commModeCanSwitchBackWhenJsonEmpty)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_EMPTY, "toggle");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;

    // Step 1: upgrade to ZMQ_SYNC.
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;
    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));
    EXPECT_NE(dynamic_cast<ZeroMQChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);

    // Step 2: downgrade back to REDIS_ASYNC. The COMM_MODE handler must
    // honor this even after a prior runtime promotion to ZMQ on a
    // file-silent context.
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;
    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));
    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC);

    // Step 3: do it again, REDIS_SYNC this time, to make sure m_zmqEnable
    // hasn't been quietly mutated.
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_REDIS_SYNC;
    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));
    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_SYNC);

    // Step 4: back to ZMQ once more, confirming the runtime path is
    // bidirectional through repeated toggles.
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;
    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));
    EXPECT_NE(dynamic_cast<ZeroMQChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);

    // Through every toggle, the file's opinion is preserved.
    EXPECT_EQ(sai.m_contextConfig->m_zmqEnable, CONTEXT_CONFIG_ZMQ_EMPTY);
}

// -------- COMM_MODE attr: file DISABLED, file demotes ZMQ requests --------

// File DISABLED + attr ZMQ_SYNC: demote to REDIS_SYNC. This is the
// pre-existing test, updated to use the new enum.
TEST(RedisRemoteSaiInterface, zmqSyncFallsBackToRedisSyncWhenJsonDisablesZmq)
{
    SWSS_LOG_ENTER();

    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_DISABLED, "disabled_demote");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_TRUE(sai.m_syncMode);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_SYNC);

    // The file's opinion is unchanged.
    EXPECT_EQ(sai.m_contextConfig->m_zmqEnable, CONTEXT_CONFIG_ZMQ_DISABLED);
}

// File DISABLED + attr REDIS_ASYNC: caller's request matches the file's
// "no ZMQ" intent, so it goes through normally.
TEST(RedisRemoteSaiInterface, commModeRedisAsyncHonoredWhenJsonDisablesZmq)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_DISABLED, "disabled_async");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC);
}

// File DISABLED + attr REDIS_SYNC: similarly honored.
TEST(RedisRemoteSaiInterface, commModeRedisSyncHonoredWhenJsonDisablesZmq)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_DISABLED, "disabled_sync");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    attr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_REDIS_SYNC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_NE(dynamic_cast<RedisChannel*>(sai.m_communicationChannel.get()), nullptr);
    EXPECT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_SYNC);
    EXPECT_TRUE(sai.m_syncMode);
}

// -------- SYNC_MODE attr: forced sync depends on the resolved channel --------

// Channel is ZMQ (file ENABLED, init took the ZMQ path). The deprecated
// SYNC_MODE attr is overridden to force sync regardless of the value the
// caller passes. The guard reads m_redisCommunicationMode, not the file's
// opinion, so this works whether ZMQ came from the file or from a runtime
// attr promotion.
TEST(RedisRemoteSaiInterface, syncModeForcesSyncWhenChannelIsZmq)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_ENABLED, "syncmode_zmq");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    ASSERT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_SYNC_MODE;
    attr.value.booldata = false;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_TRUE(sai.m_syncMode);
}

// Channel is Redis (file EMPTY, init took the Redis path). The deprecated
// SYNC_MODE attr is taken at face value: no override.
TEST(RedisRemoteSaiInterface, syncModeAcceptsValueWhenChannelIsRedis)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_EMPTY, "syncmode_redis");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    ASSERT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_REDIS_ASYNC);

    sai_attribute_t attr;
    attr.id = SAI_REDIS_SWITCH_ATTR_SYNC_MODE;
    attr.value.booldata = false;

    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &attr));

    EXPECT_FALSE(sai.m_syncMode);
}

// A context promoted to ZMQ at runtime via the COMM_MODE attr must still
// have the SYNC_MODE override applied, the same as a context locked to
// ZMQ by the file. The override keys off the resolved channel state
// (m_redisCommunicationMode), not the file's opinion (m_zmqEnable),
// so both promotion paths reach the same SYNC_MODE behavior.
TEST(RedisRemoteSaiInterface, syncModeForcedAfterRuntimePromotionToZmq)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_EMPTY, "syncmode_promoted");
    auto rec = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, rec);

    // Promote to ZMQ via attr.
    sai_attribute_t commAttr;
    commAttr.id = SAI_REDIS_SWITCH_ATTR_REDIS_COMMUNICATION_MODE;
    commAttr.value.s32 = SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC;
    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &commAttr));

    ASSERT_EQ(sai.m_redisCommunicationMode, SAI_REDIS_COMMUNICATION_MODE_ZMQ_SYNC);

    // Try to clear sync mode via the deprecated attr.
    sai_attribute_t syncAttr;
    syncAttr.id = SAI_REDIS_SWITCH_ATTR_SYNC_MODE;
    syncAttr.value.booldata = false;
    EXPECT_EQ(SAI_STATUS_SUCCESS, sai.set(SAI_OBJECT_TYPE_SWITCH, SAI_NULL_OBJECT_ID, &syncAttr));

    // ZMQ implies sync: the override fires because the resolved channel is
    // ZMQ, regardless of how it became ZMQ.
    EXPECT_TRUE(sai.m_syncMode);
}

TEST(RedisRemoteSaiInterface, bulkCreateRoutesOverZmqRecordsRequestAndStatuses)
{
    char path[] = "/tmp/test_rrsi_routes_XXXXXX";
    const auto removeDirectory = [](char* directory)
    {
        const std::string base(directory);
        unlink((base + "/request").c_str());
        unlink((base + "/notification").c_str());
        unlink((base + "/sairedis.rec").c_str());
        rmdir(directory);
    };
    const std::unique_ptr<char, decltype(removeDirectory)> directory(mkdtemp(path), removeDirectory);
    ASSERT_NE(nullptr, directory.get());

    const std::string base(directory.get());
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_ENABLED, "bulk_routes");
    cc->m_zmqEndpoint = "ipc://" + base + "/request";
    cc->m_zmqNtfEndpoint = "ipc://" + base + "/notification";

    const std::unique_ptr<void, decltype(&zmq_ctx_term)> context(zmq_ctx_new(), zmq_ctx_term);
    ASSERT_NE(nullptr, context.get());
    const std::unique_ptr<void, decltype(&zmq_close)> peer(zmq_socket(context.get(), ZMQ_REP), zmq_close);
    ASSERT_NE(nullptr, peer.get());
    const int timeoutMs = 5000;
    const int lingerMs = 0;
    ASSERT_EQ(0, zmq_setsockopt(peer.get(), ZMQ_LINGER, &lingerMs, sizeof(lingerMs)));
    ASSERT_EQ(0, zmq_setsockopt(peer.get(), ZMQ_RCVTIMEO, &timeoutMs, sizeof(timeoutMs)));
    ASSERT_EQ(0, zmq_setsockopt(peer.get(), ZMQ_SNDTIMEO, &timeoutMs, sizeof(timeoutMs)));
    ASSERT_EQ(0, zmq_bind(peer.get(), cc->m_zmqEndpoint.c_str())) << zmq_strerror(zmq_errno());

    constexpr uint32_t routeCount = 5;
    const std::array<const char*, routeCount> prefixes = {{
        "192.0.2.0/24", "2001:db8::/32", "198.51.100.0/24", "203.0.113.0/24", "2001:db8:1::/48",
    }};
    const std::array<const char*, routeCount> expectedAttributes = {{
        "SAI_ROUTE_ENTRY_ATTR_META_DATA=42|SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID=oid:0x3",
        "SAI_ROUTE_ENTRY_ATTR_META_DATA=42|SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID=oid:0x3",
        "SAI_ROUTE_ENTRY_ATTR_META_DATA=42|SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID=oid:0x4",
        "NULL=NULL",
        "NULL=NULL",
    }};
    std::array<sai_route_entry_t, routeCount> routes{};
    std::vector<FieldValueTuple> expectedRequest = {
        {"SAI_OBJECT_TYPE_ROUTE_ENTRY:5", REDIS_ASIC_STATE_COMMAND_BULK_CREATE},
    };
    std::string expectedRecord = "C|SAI_OBJECT_TYPE_ROUTE_ENTRY";
    for (size_t i = 0; i < routes.size(); ++i)
    {
        routes[i].switch_id = 1;
        routes[i].vr_id = 2;
        sai_deserialize_ip_prefix(prefixes[i], routes[i].destination);

        const std::string routeKey = std::string(R"({"dest":")") + prefixes[i] +
                R"(","switch_id":"oid:0x1","vr":"oid:0x2"})";
        expectedRequest.emplace_back(routeKey, expectedAttributes[i]);
        expectedRecord += "||" + routeKey + "|" + expectedAttributes[i];
    }

    std::array<sai_attribute_t, 2> attributes{};
    attributes[0].id = SAI_ROUTE_ENTRY_ATTR_META_DATA;
    attributes[0].value.u32 = 42;
    attributes[1].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    attributes[1].value.oid = 3;
    const auto repeatedAttributes = attributes;
    auto changedAttributes = attributes;
    changedAttributes[1].value.oid = 4;
    const uint32_t attrCounts[routeCount] = {2, 2, 2, 0, 0};
    const sai_attribute_t* attrLists[routeCount] = {
        attributes.data(), repeatedAttributes.data(), changedAttributes.data(), nullptr, nullptr,
    };

    const std::array<sai_status_t, routeCount> expectedStatuses = {{
        SAI_STATUS_SUCCESS, SAI_STATUS_ITEM_ALREADY_EXISTS, SAI_STATUS_SUCCESS,
        SAI_STATUS_TABLE_FULL, SAI_STATUS_SUCCESS,
    }};
    std::array<sai_status_t, routeCount> statuses;
    statuses.fill(SAI_STATUS_NOT_EXECUTED);
    std::vector<FieldValueTuple> response = {
        {"SAI_STATUS_FAILURE", REDIS_ASIC_STATE_COMMAND_GETRESPONSE},
    };
    std::string expectedResponseRecord = "E|SAI_STATUS_FAILURE|";
    for (const auto status : expectedStatuses)
    {
        const auto name = sai_serialize_status(status);
        response.emplace_back(name, "");
        expectedResponseRecord += "|" + name;
    }
    const auto responseJson = swss::JSon::buildJson(response);

    auto recorder = make_shared<Recorder>();
    sai_attribute_t outputDirectory{};
    outputDirectory.value.s8list.count = static_cast<uint32_t>(base.size());
    outputDirectory.value.s8list.list = reinterpret_cast<int8_t*>(directory.get());
    ASSERT_TRUE(recorder->setRecordingOutputDirectory(outputDirectory));
    recorder->enableRecording(true);
    auto result = std::async(std::launch::async, [&] {
        RedisRemoteSaiInterface sai(cc, nullptr, recorder);
        sai.m_communicationChannel->setResponseTimeout(timeoutMs);
        return sai.bulkCreate(routeCount, routes.data(), attrCounts, attrLists,
                SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, statuses.data());
    });

    std::array<char, 4096> request{};
    const int requestSize = zmq_recv(peer.get(), request.data(), request.size(), 0);
    ASSERT_GT(requestSize, 0) << zmq_strerror(zmq_errno());
    ASSERT_EQ(static_cast<int>(responseJson.size()),
            zmq_send(peer.get(), responseJson.data(), responseJson.size(), 0)) << zmq_strerror(zmq_errno());
    ASSERT_LE(static_cast<size_t>(requestSize), request.size());

    EXPECT_EQ(SAI_STATUS_FAILURE, result.get());
    EXPECT_EQ(expectedStatuses, statuses);

    std::vector<FieldValueTuple> decodedRequest;
    swss::JSon::readJson(std::string(request.data(), static_cast<size_t>(requestSize)), decodedRequest);
    EXPECT_EQ(expectedRequest, decodedRequest);

    recorder->enableRecording(false);
    std::ifstream recording(base + "/sairedis.rec");
    ASSERT_TRUE(recording.is_open());
    const std::string contents{std::istreambuf_iterator<char>(recording), std::istreambuf_iterator<char>()};
    EXPECT_NE(std::string::npos, contents.find("|" + expectedRecord + "\n"));
    EXPECT_NE(std::string::npos, contents.find("|" + expectedResponseRecord + "\n"));
}

TEST(RedisRemoteSaiInterface, bulkCreateRoutesOverRedisUsesLegacyRequest)
{
    auto cc = makeCtx(CONTEXT_CONFIG_ZMQ_DISABLED, "bulk_routes_redis");
    auto recorder = make_shared<Recorder>();
    RedisRemoteSaiInterface sai(cc, nullptr, recorder);
    auto channel = make_shared<TestRedisRemoteSaiInterfaceMockChannel>(
            cc->m_dbAsic,
            std::bind(&RedisRemoteSaiInterface::handleNotification,
                      &sai,
                      placeholders::_1,
                      placeholders::_2,
                      placeholders::_3));
    sai.m_communicationChannel = channel;

    sai_route_entry_t route{};
    route.switch_id = 1;
    route.vr_id = 2;
    sai_deserialize_ip_prefix("192.0.2.0/24", route.destination);
    const uint32_t attrCount = 0;
    const sai_attribute_t* attrList = nullptr;
    sai_status_t status = SAI_STATUS_NOT_EXECUTED;

    EXPECT_EQ(SAI_STATUS_SUCCESS,
            sai.bulkCreate(1, &route, &attrCount, &attrList, SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR, &status));
    EXPECT_EQ(SAI_STATUS_SUCCESS, status);
    EXPECT_EQ("SAI_OBJECT_TYPE_ROUTE_ENTRY:1", channel->m_set_key);
    EXPECT_EQ(REDIS_ASIC_STATE_COMMAND_BULK_CREATE, channel->m_set_command);
    const std::vector<FieldValueTuple> expected = {
        {R"({"dest":"192.0.2.0/24","switch_id":"oid:0x1","vr":"oid:0x2"})", "NULL=NULL"},
    };
    EXPECT_EQ(expected, channel->m_set_values);
}
