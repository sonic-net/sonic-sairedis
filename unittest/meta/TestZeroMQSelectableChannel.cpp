#include "ZeroMQSelectableChannel.h"
#include "ZeroMQChannel.h"

#include "swss/select.h"

#include <cerrno>
#include <chrono>
#include <dlfcn.h>
#include <future>
#include <gtest/gtest.h>
#include <mutex>
#include <poll.h>
#include <unistd.h>
#include <zmq.h>

using namespace sairedis;

namespace
{

struct ScopedPollInterruption;

std::mutex pollInterruptionMutex;
ScopedPollInterruption* activePollInterruption = nullptr;

struct ScopedPollInterruption
{
    explicit ScopedPollInterruption(const std::string& serverEndpoint, int pollError = EINTR)
        : endpoint(serverEndpoint),
          error(pollError)
    {
        SWSS_LOG_ENTER();

        std::lock_guard<std::mutex> lock(pollInterruptionMutex);
        activePollInterruption = this;
    }

    ~ScopedPollInterruption()
    {
        std::lock_guard<std::mutex> lock(pollInterruptionMutex);
        activePollInterruption = nullptr;
    }

    const std::string endpoint;
    const int error;
    std::promise<void> repoll;
    std::promise<void> workerExit;
    int polls = 0;
};

int injectServerPollError(zmq_pollitem_t* items, int count)
{
    // SWSS_LOG_ENTER omitted to keep the poll wrapper free of logging.
    std::lock_guard<std::mutex> lock(pollInterruptionMutex);
    auto* interruption = activePollInterruption;
    if (!interruption || interruption->polls >= 2 ||
            !items || count != 1 || !items[0].socket)
    {
        return 0;
    }

    int socketType = 0;
    size_t socketTypeSize = sizeof(socketType);
    char endpoint[128] = {};
    size_t endpointSize = sizeof(endpoint);
    void* socket = items[0].socket;

    if (zmq_getsockopt(socket, ZMQ_TYPE, &socketType, &socketTypeSize) != 0 ||
            socketType != ZMQ_REP ||
            zmq_getsockopt(socket, ZMQ_LAST_ENDPOINT, endpoint, &endpointSize) != 0 ||
            interruption->endpoint != endpoint)
    {
        return 0;
    }

    if (++interruption->polls == 2)
    {
        interruption->repoll.set_value();
        return 0;
    }

    if (interruption->error == ETERM)
    {
        interruption->workerExit.set_value_at_thread_exit();
    }
    items[0].revents = 0;
    return interruption->error;
}

} // namespace

// Interpose in the test executable so the channel uses its production poll path.
extern "C" int zmq_poll(zmq_pollitem_t* items, int count, long timeout)
{
    // SWSS_LOG_ENTER omitted to keep the poll wrapper free of logging.
    const int savedErrno = errno;
    static const auto realPoll =
            reinterpret_cast<decltype(&zmq_poll)>(dlsym(RTLD_NEXT, "zmq_poll"));
    if (!realPoll)
    {
        errno = ENOSYS;
        return -1;
    }

    const int injectedError = injectServerPollError(items, count);
    if (injectedError != 0)
    {
        errno = injectedError;
        return -1;
    }

    errno = savedErrno;
    return realPoll(items, count, timeout);
}

TEST(ZeroMQSelectableChannel, ctr)
{
    EXPECT_THROW(std::make_shared<ZeroMQSelectableChannel>("/dev_not/foo"), std::runtime_error);
}

TEST(ZeroMQSelectableChannel, empty)
{
    ZeroMQSelectableChannel c("ipc:///tmp/zmq_test");

    EXPECT_EQ(c.empty(), true);
}

TEST(ZeroMQSelectableChannel, pop)
{
    ZeroMQSelectableChannel c("ipc:///tmp/zmq_test");

    swss::KeyOpFieldsValuesTuple kco;

    EXPECT_THROW(c.pop(kco, false), std::runtime_error);
}

TEST(ZeroMQSelectableChannel, hasData)
{
    ZeroMQSelectableChannel c("ipc:///tmp/zmq_test");

    EXPECT_EQ(c.hasData(), false);
}

TEST(ZeroMQSelectableChannel, hasCachedData)
{
    ZeroMQSelectableChannel c("ipc:///tmp/zmq_test");

    EXPECT_EQ(c.hasCachedData(), false);
}

TEST(ZeroMQSelectableChannel, set)
{
    ZeroMQSelectableChannel c("ipc:///tmp/zmq_test");

    std::vector<swss::FieldValueTuple> values;

    // wrong state
    EXPECT_THROW(c.set("key", values, "op"), std::runtime_error);
}

static void cb(
        _In_ const std::string&,
        _In_ const std::string&,
        _In_ const std::vector<swss::FieldValueTuple>&)
{
    SWSS_LOG_ENTER();

    // notification callback
}

TEST(ZeroMQSelectableChannel, retriesAfterEintr)
{
    constexpr int timeoutMs = 5000;
    const std::string endpoint =
            "ipc://@sairedis-poll-eintr-" + std::to_string(getpid());

    ScopedPollInterruption interruption(endpoint);
    auto repollObserved = interruption.repoll.get_future();
    ZeroMQSelectableChannel channel(endpoint);

    ASSERT_EQ(repollObserved.wait_for(std::chrono::milliseconds(timeoutMs)),
              std::future_status::ready)
            << "Server did not poll again after EINTR";

    ZeroMQChannel peer(endpoint, endpoint + "-notifications", cb);
    peer.setResponseTimeout(timeoutMs);

    swss::Select select;
    select.addSelectable(&channel);
    peer.set("test-key", {}, "request");

    swss::Selectable* selected = nullptr;
    ASSERT_EQ(select.select(&selected, timeoutMs), swss::Select::OBJECT);
    ASSERT_EQ(selected, &channel);

    swss::KeyOpFieldsValuesTuple message;
    channel.pop(message, false);
    EXPECT_EQ(kfvKey(message), "test-key");

    channel.set("SAI_STATUS_SUCCESS", {}, "reply");
    EXPECT_EQ(peer.wait("reply", message), SAI_STATUS_SUCCESS);
}

TEST(ZeroMQSelectableChannel, stopsAfterEterm)
{
    constexpr int timeoutMs = 5000;
    const std::string endpoint =
            "ipc://@sairedis-poll-eterm-" + std::to_string(getpid());

    ScopedPollInterruption interruption(endpoint, ETERM);
    auto workerExited = interruption.workerExit.get_future();
    ZeroMQSelectableChannel channel(endpoint);

    ASSERT_EQ(workerExited.wait_for(std::chrono::milliseconds(timeoutMs)),
              std::future_status::ready)
            << "Server did not exit after context termination";
    EXPECT_EQ(interruption.polls, 1);
}

TEST(ZeroMQSelectableChannel, readData)
{
    ZeroMQChannel main("ipc:///tmp/zmq_test", "ipc:///tmp/zmq_test_ntf", cb);

    ZeroMQSelectableChannel c("ipc:///tmp/zmq_test");

    swss::Select ss;

    ss.addSelectable(&c);

    swss::Selectable *sel = NULL;

    std::vector<swss::FieldValueTuple> values;

    main.set("key", values, "command");

    int result = ss.select(&sel);

    EXPECT_EQ(result, swss::Select::OBJECT);

    swss::KeyOpFieldsValuesTuple kco;

    c.pop(kco, false);
}

TEST(ZeroMQSelectableChannel, shutdownWithPendingRequest)
{
    // Linux abstract IPC endpoints are private to this test and leave no file.
    const std::string endpoint = "ipc://@sairedis-shutdown-" + std::to_string(getpid());
    const std::string notifications = endpoint + "-notifications";
    {
        ZeroMQChannel peer(endpoint, notifications, cb);
        ZeroMQSelectableChannel channel(endpoint);
        peer.set("first", {}, "request");
        pollfd ready = {channel.getFd(), POLLIN, 0};
        ASSERT_EQ(poll(&ready, 1, 10000), 1);
        ASSERT_TRUE(ready.revents & POLLIN);
        // Leave the request unread while the poll thread waits for the consumer.
    }

    ZeroMQChannel peer(endpoint, notifications, cb);
    peer.setResponseTimeout(10000);
    ZeroMQSelectableChannel channel(endpoint);
    peer.set("second", {}, "request");
    swss::Select select;
    select.addSelectable(&channel);
    swss::Selectable *selected = nullptr;
    ASSERT_EQ(select.select(&selected, 10000), swss::Select::OBJECT);
    ASSERT_EQ(selected, &channel);
    swss::KeyOpFieldsValuesTuple message;
    channel.pop(message, false);
    EXPECT_EQ(kfvKey(message), "second");
    channel.set("SAI_STATUS_SUCCESS", {}, "reply");
    EXPECT_EQ(peer.wait("reply", message), SAI_STATUS_SUCCESS);
}

TEST(ZeroMQSelectableChannel, rejectsOversizedRequest)
{
    const std::string endpoint = "ipc://@sairedis-request-limit-" + std::to_string(getpid());
    ZeroMQSelectableChannel channel(endpoint, 64);
    ZeroMQChannel peer(endpoint, endpoint + "-notifications", cb);
    peer.set(std::string(128, 'x'), {}, "request");

    pollfd ready = {channel.getFd(), POLLIN, 0};
    ASSERT_EQ(poll(&ready, 1, 10000), 1);
    ASSERT_TRUE(ready.revents & POLLIN);
    try
    {
        channel.readData();
        FAIL() << "Expected the receive buffer limit to reject the request";
    }
    catch (const std::runtime_error& e)
    {
        EXPECT_NE(std::string(e.what()).find("over 64 bytes"), std::string::npos);
    }
    EXPECT_TRUE(channel.empty());
}

TEST(ZeroMQSelectableChannel, rejectsOversizedReply)
{
    const std::string endpoint = "ipc://@sairedis-reply-limit-" + std::to_string(getpid());
    ZeroMQSelectableChannel channel(endpoint);
    ZeroMQChannel peer(endpoint, endpoint + "-notifications", cb, 64);
    peer.setResponseTimeout(10000);
    peer.set("key", {}, "request");

    swss::Select select;
    select.addSelectable(&channel);
    swss::Selectable *selected = nullptr;
    ASSERT_EQ(select.select(&selected, 10000), swss::Select::OBJECT);
    swss::KeyOpFieldsValuesTuple message;
    channel.pop(message, false);
    channel.set("SAI_STATUS_SUCCESS", {{"payload", std::string(128, 'x')}}, "reply");

    try
    {
        peer.wait("reply", message);
        FAIL() << "Expected the receive buffer limit to reject the reply";
    }
    catch (const std::runtime_error& e)
    {
        EXPECT_NE(std::string(e.what()).find("over 64 bytes"), std::string::npos);
    }
}

