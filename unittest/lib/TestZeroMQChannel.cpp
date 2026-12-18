#include "ZeroMQChannel.h"
#include "sairediscommon.h"
#include "swss/logger.h"

#include <gtest/gtest.h>
#include <zmq.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <memory>

using namespace sairedis;

TEST(ZeroMQChannel, ctr)
{
    EXPECT_THROW(std::make_shared<ZeroMQChannel>("/invalid_ep", "/invalid_ntf_ep", nullptr), std::runtime_error);

    EXPECT_THROW(std::make_shared<ZeroMQChannel>("ipc:///tmp/valid", "/invalid_ntf_ep", nullptr), std::runtime_error);
}

TEST(ZeroMQChannel, flush)
{
    auto c = std::make_shared<ZeroMQChannel>("ipc:///tmp/valid_ep", "ipc:///tmp/valid_ntf_ep", nullptr);

    c->flush();
}

TEST(ZeroMQChannel, wait)
{
    auto c = std::make_shared<ZeroMQChannel>("ipc:///tmp/valid_ep", "ipc:///tmp/valid_ntf_ep", nullptr);

    c->setResponseTimeout(60);

    swss::KeyOpFieldsValuesTuple kco;

    EXPECT_NE(c->wait("foo", kco), SAI_STATUS_SUCCESS);
}

namespace
{
    constexpr int PEER_TIMEOUT_MS = 5000;
    constexpr long RESPONSE_BUFFER_SIZE = 1024;
    constexpr uint32_t BULK_OBJECT_COUNT = 3;

    using BulkStatuses = std::array<sai_status_t, BULK_OBJECT_COUNT>;

    const BulkStatuses pendingStatuses = {
        SAI_STATUS_NOT_EXECUTED, SAI_STATUS_NOT_EXECUTED, SAI_STATUS_NOT_EXECUTED
    };

    const BulkStatuses successfulStatuses = {
        SAI_STATUS_SUCCESS, SAI_STATUS_SUCCESS, SAI_STATUS_SUCCESS
    };

    const char allSuccessReply[] = R"(["SAI_STATUS_SUCCESS","getresponse",)"
                                   R"("SAI_STATUS_SUCCESS","","SAI_STATUS_SUCCESS","","SAI_STATUS_SUCCESS",""])";

    class ZeroMQChannelWithPeer : public ::testing::Test
    {
        protected:
            void SetUp() override
            {
                char directory[] = "/tmp/sairedis-zmq-test.XXXXXX";
                ASSERT_NE(mkdtemp(directory), nullptr);
                m_directory = directory;

                const auto endpoint = "ipc://" + m_directory + "/request";
                const auto notificationEndpoint = "ipc://" + m_directory + "/notification";

                m_context.reset(zmq_ctx_new());
                ASSERT_NE(m_context, nullptr);

                m_peer.reset(zmq_socket(m_context.get(), ZMQ_REP));
                ASSERT_NE(m_peer, nullptr);

                const int linger = 0;
                ASSERT_EQ(zmq_setsockopt(m_peer.get(), ZMQ_LINGER, &linger, sizeof(linger)), 0);
                ASSERT_EQ(zmq_setsockopt(m_peer.get(), ZMQ_RCVTIMEO, &PEER_TIMEOUT_MS, sizeof(PEER_TIMEOUT_MS)), 0);
                ASSERT_EQ(zmq_setsockopt(m_peer.get(), ZMQ_SNDTIMEO, &PEER_TIMEOUT_MS, sizeof(PEER_TIMEOUT_MS)), 0);
                ASSERT_EQ(zmq_bind(m_peer.get(), endpoint.c_str()), 0) << zmq_strerror(zmq_errno());

                m_channel = std::make_unique<ZeroMQChannel>(endpoint, notificationEndpoint, nullptr, RESPONSE_BUFFER_SIZE);
                m_channel->setResponseTimeout(PEER_TIMEOUT_MS);
            }

            void TearDown() override
            {
                m_channel.reset();
                m_peer.reset();
                m_context.reset();

                if (!m_directory.empty())
                {
                    for (const auto* name : {"/request", "/notification"})
                    {
                        const auto path = m_directory + name;
                        if (unlink(path.c_str()) != 0)
                        {
                            EXPECT_EQ(errno, ENOENT) << path;
                        }
                    }
                    EXPECT_EQ(rmdir(m_directory.c_str()), 0);
                }
            }

            void expectRequest(const std::string& expected)
            {
                SWSS_LOG_ENTER();

                std::array<char, 1024> buffer;
                const int received = zmq_recv(m_peer.get(), buffer.data(), buffer.size(), 0);
                ASSERT_GT(received, 0) << zmq_strerror(zmq_errno());
                const auto size = static_cast<size_t>(received);
                ASSERT_LE(size, buffer.size());
                EXPECT_EQ(std::string(buffer.data(), size), expected);
            }

            void sendReply(const std::string& response)
            {
                SWSS_LOG_ENTER();

                ASSERT_EQ(zmq_send(m_peer.get(), response.data(), response.size(), 0),
                        static_cast<int>(response.size())) << zmq_strerror(zmq_errno());
            }

            void expectSetRequest(
                    const std::string& key,
                    const std::vector<swss::FieldValueTuple>& values,
                    const std::string& command,
                    const std::string& expected)
            {
                SWSS_LOG_ENTER();

                m_channel->set(key, values, command);
                ASSERT_NO_FATAL_FAILURE(expectRequest(expected));
                ASSERT_NO_FATAL_FAILURE(sendReply(R"(["SAI_STATUS_SUCCESS","getresponse"])"));

                swss::KeyOpFieldsValuesTuple response;
                ASSERT_EQ(m_channel->wait(REDIS_ASIC_STATE_COMMAND_GETRESPONSE, response), SAI_STATUS_SUCCESS);
            }

            void sendBulkRequest()
            {
                SWSS_LOG_ENTER();

                m_channel->set("SAI_OBJECT_TYPE_NEXT_HOP:3",
                        {{"oid:0x101", ""}, {"oid:0x102", ""}, {"oid:0x103", ""}},
                        REDIS_ASIC_STATE_COMMAND_BULK_REMOVE);
                ASSERT_NO_FATAL_FAILURE(expectRequest(
                        R"(["SAI_OBJECT_TYPE_NEXT_HOP:3","bulkremove","oid:0x101","","oid:0x102","","oid:0x103",""])"));
            }

            void replyToBulkRequest(const std::string& reply)
            {
                SWSS_LOG_ENTER();

                ASSERT_NO_FATAL_FAILURE(sendBulkRequest());
                ASSERT_NO_FATAL_FAILURE(sendReply(reply));
            }

            std::unique_ptr<ZeroMQChannel> m_channel;

        private:
            std::string m_directory;
            std::unique_ptr<void, decltype(&zmq_ctx_term)> m_context{nullptr, zmq_ctx_term};
            std::unique_ptr<void, decltype(&zmq_close)> m_peer{nullptr, zmq_close};
    };
}

TEST_F(ZeroMQChannelWithPeer, setWritesPlainJson)
{
    ASSERT_NO_FATAL_FAILURE(expectSetRequest("SAI_OBJECT_TYPE_SWITCH:oid:0x21000000000000",
            {{"SAI_SWITCH_ATTR_INIT_SWITCH", "true"}, {"SAI_SWITCH_ATTR_SRC_MAC_ADDRESS", "02:00:00:00:00:01"}},
            REDIS_ASIC_STATE_COMMAND_CREATE,
            R"(["SAI_OBJECT_TYPE_SWITCH:oid:0x21000000000000","create","SAI_SWITCH_ATTR_INIT_SWITCH","true",)"
            R"("SAI_SWITCH_ATTR_SRC_MAC_ADDRESS","02:00:00:00:00:01"])"));

    ASSERT_NO_FATAL_FAILURE(expectSetRequest("SAI_OBJECT_TYPE_NEXT_HOP:oid:0x101", {},
            REDIS_ASIC_STATE_COMMAND_REMOVE, R"(["SAI_OBJECT_TYPE_NEXT_HOP:oid:0x101","remove"])"));
}

TEST_F(ZeroMQChannelWithPeer, setEscapesJsonStrings)
{
    ASSERT_NO_FATAL_FAILURE(expectSetRequest(R"(SAI_OBJECT_TYPE_ROUTE_ENTRY:{"dest":"192.0.2.0/24"})", {},
            REDIS_ASIC_STATE_COMMAND_REMOVE,
            R"(["SAI_OBJECT_TYPE_ROUTE_ENTRY:{\"dest\":\"192.0.2.0/24\"}","remove"])"));

    ASSERT_NO_FATAL_FAILURE(expectSetRequest("key", {}, "test\"command",
            R"(["key","test\"command"])"));

    ASSERT_NO_FATAL_FAILURE(expectSetRequest("key", {{"path\\name", "value"}}, REDIS_ASIC_STATE_COMMAND_SET,
            R"(["key","set","path\\name","value"])"));

    ASSERT_NO_FATAL_FAILURE(expectSetRequest("key", {{"field", std::string("line\n\0", 6)}}, REDIS_ASIC_STATE_COMMAND_SET,
            R"(["key","set","field","line\n\u0000"])"));
}

TEST_F(ZeroMQChannelWithPeer, waitBulkResponseAllSuccess)
{
    ASSERT_NO_FATAL_FAILURE(replyToBulkRequest(allSuccessReply));

    auto statuses = pendingStatuses;
    EXPECT_EQ(m_channel->waitBulkResponse(BULK_OBJECT_COUNT, statuses.data()), SAI_STATUS_SUCCESS);
    EXPECT_EQ(statuses, successfulStatuses);
}

TEST_F(ZeroMQChannelWithPeer, waitBulkResponseParsesAllSuccessWithWhitespace)
{
    ASSERT_NO_FATAL_FAILURE(replyToBulkRequest(R"([ "SAI_STATUS_SUCCESS", "getresponse", )"
            R"("SAI_STATUS_SUCCESS", "", "SAI_STATUS_SUCCESS", "", "SAI_STATUS_SUCCESS", "" ])"));

    auto statuses = pendingStatuses;
    EXPECT_EQ(m_channel->waitBulkResponse(BULK_OBJECT_COUNT, statuses.data()), SAI_STATUS_SUCCESS);
    EXPECT_EQ(statuses, successfulStatuses);
}

TEST_F(ZeroMQChannelWithPeer, waitBulkResponsePreservesMixedStatuses)
{
    ASSERT_NO_FATAL_FAILURE(replyToBulkRequest(R"(["SAI_STATUS_FAILURE","getresponse",)"
            R"("SAI_STATUS_SUCCESS","","SAI_STATUS_INVALID_PARAMETER","","SAI_STATUS_NOT_EXECUTED",""])"));

    const BulkStatuses mixedStatuses = {SAI_STATUS_SUCCESS, SAI_STATUS_INVALID_PARAMETER, SAI_STATUS_NOT_EXECUTED};
    auto statuses = successfulStatuses;
    EXPECT_EQ(m_channel->waitBulkResponse(BULK_OBJECT_COUNT, statuses.data()), SAI_STATUS_FAILURE);
    EXPECT_EQ(statuses, mixedStatuses);
}

TEST_F(ZeroMQChannelWithPeer, waitBulkResponseChecksEachObjectStatus)
{
    // The aggregate status and message length match the all-success fast path.
    ASSERT_NO_FATAL_FAILURE(replyToBulkRequest(R"(["SAI_STATUS_SUCCESS","getresponse",)"
            R"("SAI_STATUS_SUCCESS","","SAI_STATUS_FAILURE","","SAI_STATUS_SUCCESS",""])"));

    const BulkStatuses mixedStatuses = {SAI_STATUS_SUCCESS, SAI_STATUS_FAILURE, SAI_STATUS_SUCCESS};
    auto statuses = pendingStatuses;
    EXPECT_EQ(m_channel->waitBulkResponse(BULK_OBJECT_COUNT, statuses.data()), SAI_STATUS_SUCCESS);
    EXPECT_EQ(statuses, mixedStatuses);
}

TEST_F(ZeroMQChannelWithPeer, waitBulkResponseRejectsUnexpectedCommand)
{
    ASSERT_NO_FATAL_FAILURE(replyToBulkRequest(R"(["SAI_STATUS_SUCCESS","badresponse",)"
            R"("SAI_STATUS_SUCCESS","","SAI_STATUS_SUCCESS","","SAI_STATUS_SUCCESS",""])"));

    auto statuses = pendingStatuses;
    EXPECT_THROW(m_channel->waitBulkResponse(BULK_OBJECT_COUNT, statuses.data()), std::runtime_error);
    EXPECT_EQ(statuses, pendingStatuses);
}

TEST_F(ZeroMQChannelWithPeer, waitBulkResponseRejectsWrongStatusCount)
{
    ASSERT_NO_FATAL_FAILURE(replyToBulkRequest(
            R"(["SAI_STATUS_SUCCESS","getresponse","SAI_STATUS_SUCCESS","","SAI_STATUS_SUCCESS",""])"));

    auto statuses = pendingStatuses;
    EXPECT_THROW(m_channel->waitBulkResponse(BULK_OBJECT_COUNT, statuses.data()), std::runtime_error);
    EXPECT_EQ(statuses, pendingStatuses);
}

TEST_F(ZeroMQChannelWithPeer, waitBulkResponseRejectsReplyWithoutRoomForTerminator)
{
    std::string reply = allSuccessReply;
    reply.resize(RESPONSE_BUFFER_SIZE, ' ');
    ASSERT_NO_FATAL_FAILURE(replyToBulkRequest(reply));

    auto statuses = pendingStatuses;
    EXPECT_THROW(m_channel->waitBulkResponse(BULK_OBJECT_COUNT, statuses.data()), std::runtime_error);
    EXPECT_EQ(statuses, pendingStatuses);
}

TEST_F(ZeroMQChannelWithPeer, waitBulkResponseTimesOut)
{
    ASSERT_NO_FATAL_FAILURE(sendBulkRequest());
    m_channel->setResponseTimeout(10);

    auto statuses = pendingStatuses;
    EXPECT_EQ(m_channel->waitBulkResponse(BULK_OBJECT_COUNT, statuses.data()), SAI_STATUS_FAILURE);
    EXPECT_EQ(statuses, pendingStatuses);
}
