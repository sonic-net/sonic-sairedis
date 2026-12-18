#include "SwitchVppTestHarness.h"

#include "meta/sai_serialize.h"

#include <arpa/inet.h>

#include <cstring>
#include <string>
#include <vector>

using namespace saivs;
using namespace saivs_test;

/*
 * BFD sessions orchagent creates on a VPP switch. The switch has one port, the
 * kernel's Ethernet0, and the kernel commands it runs through exec() are
 * answered by vppMock().execHook.
 */
class SwitchVppBfdTest : public SwitchVppTest
{
    protected:

        std::shared_ptr<SwitchVpp> makeSwitch(
                const std::shared_ptr<SwitchConfig>& sc) override
        {
            SWSS_LOG_ENTER();

            return std::make_shared<TestableSwitchVpp>(m_switchId, m_mgr, sc);
        }

        void SetUp() override
        {
            SWSS_LOG_ENTER();

            SwitchVppTest::SetUp();

            if (HasFatalFailure())
            {
                return;
            }

            m_port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);

            ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(PORT_HWIF, "Ethernet0", m_port));

            m_sw->m_ifaceRegistry.m_osIfToHwIf["Ethernet0"] = PORT_HWIF;
            m_sw->m_ifaceRegistry.m_ifMapLoaded = true;
        }

        static sai_ip_address_t ip(
                const char *addr)
        {
            SWSS_LOG_ENTER();

            sai_ip_address_t address;

            memset(&address, 0, sizeof(address));

            if (strchr(addr, ':'))
            {
                address.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
                EXPECT_EQ(1, inet_pton(AF_INET6, addr, address.addr.ip6));
            }
            else
            {
                address.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
                EXPECT_EQ(1, inet_pton(AF_INET, addr, &address.addr.ip4));
            }

            return address;
        }

        // The attributes every session needs: timers and addresses
        static std::vector<sai_attribute_t> sessionAttrs(
                const char *local,
                const char *peer)
        {
            SWSS_LOG_ENTER();

            std::vector<sai_attribute_t> attrs(5);

            attrs[0].id = SAI_BFD_SESSION_ATTR_MIN_TX;
            attrs[0].value.u32 = MIN_TX;
            attrs[1].id = SAI_BFD_SESSION_ATTR_MIN_RX;
            attrs[1].value.u32 = MIN_RX;
            attrs[2].id = SAI_BFD_SESSION_ATTR_MULTIPLIER;
            attrs[2].value.u8 = MULTIPLIER;
            attrs[3].id = SAI_BFD_SESSION_ATTR_SRC_IP_ADDRESS;
            attrs[3].value.ipaddr = ip(local);
            attrs[4].id = SAI_BFD_SESSION_ATTR_DST_IP_ADDRESS;
            attrs[4].value.ipaddr = ip(peer);

            return attrs;
        }

        static void addPort(
                std::vector<sai_attribute_t>& attrs,
                sai_object_id_t port)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_BFD_SESSION_ATTR_PORT;
            attr.value.oid = port;

            attrs.push_back(attr);
        }

        static void addMultihop(
                std::vector<sai_attribute_t>& attrs)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_BFD_SESSION_ATTR_MULTIHOP;
            attr.value.booldata = true;

            attrs.push_back(attr);
        }

        static void addTos(
                std::vector<sai_attribute_t>& attrs,
                uint8_t tos)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_BFD_SESSION_ATTR_TOS;
            attr.value.u8 = tos;

            attrs.push_back(attr);
        }

        sai_object_id_t newSession()
        {
            SWSS_LOG_ENTER();

            return m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BFD_SESSION, m_switchId);
        }

        sai_status_t create(
                sai_object_id_t session,
                const std::vector<sai_attribute_t>& attrs)
        {
            SWSS_LOG_ENTER();

            return m_sw->create(SAI_OBJECT_TYPE_BFD_SESSION, sai_serialize_object_id(session),
                    m_switchId, (uint32_t)attrs.size(), attrs.data());
        }

        sai_status_t remove(
                sai_object_id_t session)
        {
            SWSS_LOG_ENTER();

            return m_sw->remove(SAI_OBJECT_TYPE_BFD_SESSION, sai_serialize_object_id(session));
        }

        // A single-hop session from 10.0.0.1 to 10.0.0.2 on the port, with the given TOS
        sai_object_id_t createWithTos(
                uint8_t tos)
        {
            SWSS_LOG_ENTER();

            auto session = newSession();
            auto attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

            addPort(attrs, m_port);
            addTos(attrs, tos);

            EXPECT_EQ(SAI_STATUS_SUCCESS, create(session, attrs));

            return session;
        }

        bool exists(
                sai_object_id_t session)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_BFD_SESSION_ATTR_SRC_IP_ADDRESS;

            return m_sw->get(SAI_OBJECT_TYPE_BFD_SESSION, sai_serialize_object_id(session), 1, &attr) == SAI_STATUS_SUCCESS;
        }

        // The session VPP state changes between these addresses are reported for
        sai_object_id_t trackedSession(
                const char *local,
                const char *peer,
                bool multihop)
        {
            SWSS_LOG_ENTER();

            SwitchVpp::vpp_bfd_info_t key;

            memset(&key, 0, sizeof(key));

            key.multihop = multihop;
            key.local_addr = ip(local);
            key.peer_addr = ip(peer);

            auto it = m_sw->m_bfd_info_map.find(key);

            return it == m_sw->m_bfd_info_map.end() ? SAI_NULL_OBJECT_ID : it->second;
        }

        // Answers the lookup of the kernel interface owning addr
        static void kernelInterfaceOwning(
                const std::string& addr,
                const std::string& osif)
        {
            SWSS_LOG_ENTER();

            vppMock().execHook = [addr, osif](const std::string& command, std::string& output)
            {
                output = command.find(" to " + addr + " ") != std::string::npos ? osif : "";
                return 0;
            };
        }

        static void expectCall(
                const VppBfdCall& call,
                bool isAdd,
                bool multihop,
                const std::string& hwif,
                const std::string& local,
                const std::string& peer)
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(isAdd, call.is_add);
            EXPECT_EQ(multihop, call.multihop);
            EXPECT_EQ(hwif, call.hwif);
            EXPECT_EQ(local, call.local);
            EXPECT_EQ(peer, call.peer);
        }

        void expectSingleHopOnPort(
                const char *local,
                const char *peer)
        {
            SWSS_LOG_ENTER();

            auto session = newSession();
            auto attrs = sessionAttrs(local, peer);

            addPort(attrs, m_port);

            ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, attrs));

            ASSERT_EQ(1u, vppMock().bfdCalls.size());
            expectCall(vppMock().bfdCalls[0], true, false, PORT_HWIF, local, peer);
            EXPECT_EQ(MULTIPLIER, vppMock().bfdCalls[0].detect_mult);
            EXPECT_EQ(session, trackedSession(local, peer, false));
            EXPECT_TRUE(exists(session));
            EXPECT_TRUE(vppMock().kernelCommands.empty());

            ASSERT_EQ(SAI_STATUS_SUCCESS, remove(session));

            ASSERT_EQ(2u, vppMock().bfdCalls.size());
            expectCall(vppMock().bfdCalls[1], false, false, PORT_HWIF, local, peer);
            EXPECT_EQ(SAI_NULL_OBJECT_ID, trackedSession(local, peer, false));
            EXPECT_FALSE(exists(session));
        }

        void expectMultihop(
                const char *local,
                const char *peer)
        {
            SWSS_LOG_ENTER();

            auto session = newSession();
            auto attrs = sessionAttrs(local, peer);

            addMultihop(attrs);

            ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, attrs));

            ASSERT_EQ(1u, vppMock().bfdCalls.size());
            expectCall(vppMock().bfdCalls[0], true, true, "", local, peer);
            EXPECT_EQ(session, trackedSession(local, peer, true));
            EXPECT_EQ(SAI_NULL_OBJECT_ID, trackedSession(local, peer, false));

            ASSERT_EQ(SAI_STATUS_SUCCESS, remove(session));

            ASSERT_EQ(2u, vppMock().bfdCalls.size());
            expectCall(vppMock().bfdCalls[1], false, true, "", local, peer);
            EXPECT_EQ(SAI_NULL_OBJECT_ID, trackedSession(local, peer, true));
            EXPECT_FALSE(exists(session));

            // a multihop session is not bound to an interface, so none is looked up
            EXPECT_TRUE(vppMock().kernelCommands.empty());
        }

        // Creating a single-hop session with no port fails without a VPP call
        void expectRejectedWithoutPort()
        {
            SWSS_LOG_ENTER();

            auto session = newSession();

            EXPECT_EQ(SAI_STATUS_FAILURE, create(session, sessionAttrs("10.0.0.1", "10.0.0.2")));

            EXPECT_TRUE(vppMock().bfdCalls.empty());
            EXPECT_TRUE(vppMock().bfdTosCalls.empty());
            EXPECT_FALSE(exists(session));
        }

        static constexpr const char *PORT_HWIF = "bobm1";

        static constexpr uint32_t MIN_TX = 300000;

        static constexpr uint32_t MIN_RX = 100000;

        static constexpr uint8_t MULTIPLIER = 3;

        sai_object_id_t m_port = SAI_NULL_OBJECT_ID;
};

constexpr const char *SwitchVppBfdTest::PORT_HWIF;
constexpr uint32_t SwitchVppBfdTest::MIN_TX;
constexpr uint32_t SwitchVppBfdTest::MIN_RX;
constexpr uint8_t SwitchVppBfdTest::MULTIPLIER;

TEST_F(SwitchVppBfdTest, SingleHopIpv4SessionIsProgrammedOnItsPort)
{
    expectSingleHopOnPort("10.0.0.1", "10.0.0.2");
}

TEST_F(SwitchVppBfdTest, SingleHopIpv6SessionIsProgrammedOnItsPort)
{
    expectSingleHopOnPort("fc00::1", "fc00::2");
}

TEST_F(SwitchVppBfdTest, SingleHopIpv4SessionWithoutPortUsesTheInterfaceOwningItsSourceAddress)
{
    kernelInterfaceOwning("10.0.0.1/32", "Ethernet0");

    auto session = newSession();

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, sessionAttrs("10.0.0.1", "10.0.0.2")));

    ASSERT_EQ(1u, vppMock().bfdCalls.size());
    expectCall(vppMock().bfdCalls[0], true, false, PORT_HWIF, "10.0.0.1", "10.0.0.2");
    EXPECT_EQ(session, trackedSession("10.0.0.1", "10.0.0.2", false));

    ASSERT_EQ(1u, vppMock().kernelCommands.size());
    EXPECT_EQ(0u, vppMock().kernelCommands[0].find("/sbin/ip addr show "));

    // removing it looks the interface up again
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(session));

    ASSERT_EQ(2u, vppMock().bfdCalls.size());
    expectCall(vppMock().bfdCalls[1], false, false, PORT_HWIF, "10.0.0.1", "10.0.0.2");
    EXPECT_EQ(2u, vppMock().kernelCommands.size());
    EXPECT_FALSE(exists(session));
}

TEST_F(SwitchVppBfdTest, SingleHopIpv6SessionWithoutPortUsesTheInterfaceOwningItsSourceAddress)
{
    kernelInterfaceOwning("fc00::1/128", "Ethernet0");

    auto session = newSession();

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, sessionAttrs("fc00::1", "fc00::2")));

    ASSERT_EQ(1u, vppMock().bfdCalls.size());
    expectCall(vppMock().bfdCalls[0], true, false, PORT_HWIF, "fc00::1", "fc00::2");

    ASSERT_EQ(1u, vppMock().kernelCommands.size());
    EXPECT_EQ(0u, vppMock().kernelCommands[0].find("/sbin/ip -6 "));

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(session));

    ASSERT_EQ(2u, vppMock().bfdCalls.size());
    expectCall(vppMock().bfdCalls[1], false, false, PORT_HWIF, "fc00::1", "fc00::2");
}

TEST_F(SwitchVppBfdTest, SingleHopSessionOnAPortChannelUsesItsBond)
{
    kernelInterfaceOwning("10.0.0.1/32", "PortChannel102");

    auto session = newSession();

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, sessionAttrs("10.0.0.1", "10.0.0.2")));

    ASSERT_EQ(1u, vppMock().bfdCalls.size());
    EXPECT_EQ("BondEthernet102", vppMock().bfdCalls[0].hwif);
}

TEST_F(SwitchVppBfdTest, SingleHopSessionIsRejectedWhenNoInterfaceOwnsItsSourceAddress)
{
    kernelInterfaceOwning("10.9.9.9/32", "Ethernet0");

    expectRejectedWithoutPort();
}

TEST_F(SwitchVppBfdTest, SingleHopSessionIsRejectedWhenTheInterfaceOwningItsSourceAddressIsUnknown)
{
    kernelInterfaceOwning("10.0.0.1/32", "eth5");

    expectRejectedWithoutPort();
}

TEST_F(SwitchVppBfdTest, SingleHopSessionIsRejectedWhenTheInterfaceLookupFails)
{
    vppMock().execHook = [](const std::string&, std::string& output)
    {
        output.clear();
        return 1;
    };

    expectRejectedWithoutPort();
}

TEST_F(SwitchVppBfdTest, SessionIsRejectedWhenItsPortIsNotAPort)
{
    auto session = newSession();
    auto attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

    addPort(attrs, m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId));

    EXPECT_EQ(SAI_STATUS_FAILURE, create(session, attrs));

    EXPECT_TRUE(vppMock().bfdCalls.empty());
    EXPECT_FALSE(exists(session));
}

TEST_F(SwitchVppBfdTest, SessionIsRejectedWhenItsPortHasNoVppInterface)
{
    auto session = newSession();
    auto attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

    addPort(attrs, m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId));

    EXPECT_EQ(SAI_STATUS_FAILURE, create(session, attrs));

    EXPECT_TRUE(vppMock().bfdCalls.empty());
    EXPECT_FALSE(exists(session));
}

TEST_F(SwitchVppBfdTest, SessionIsRejectedWithoutAMandatoryAttribute)
{
    for (size_t missing = 0; missing < 5; missing++)
    {
        auto attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

        SCOPED_TRACE(sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_BFD_SESSION, attrs[missing].id)->attridname);

        attrs.erase(attrs.begin() + static_cast<std::ptrdiff_t>(missing));
        addPort(attrs, m_port);

        auto session = newSession();

        EXPECT_EQ(SAI_STATUS_FAILURE, create(session, attrs));

        EXPECT_TRUE(vppMock().bfdCalls.empty());
        EXPECT_FALSE(exists(session));
    }
}

TEST_F(SwitchVppBfdTest, MultihopIpv4SessionIsProgrammedWithoutAnInterface)
{
    expectMultihop("10.0.0.1", "10.1.0.2");
}

TEST_F(SwitchVppBfdTest, MultihopIpv6SessionIsProgrammedWithoutAnInterface)
{
    expectMultihop("fc00::1", "fc01::2");
}

TEST_F(SwitchVppBfdTest, MultihopSessionIgnoresItsPort)
{
    auto session = newSession();
    auto attrs = sessionAttrs("10.0.0.1", "10.1.0.2");

    addMultihop(attrs);
    addPort(attrs, m_port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, attrs));

    ASSERT_EQ(1u, vppMock().bfdCalls.size());
    expectCall(vppMock().bfdCalls[0], true, true, "", "10.0.0.1", "10.1.0.2");
}

TEST_F(SwitchVppBfdTest, SingleHopAndMultihopSessionsBetweenTheSameAddressesAreTrackedSeparately)
{
    auto singleHop = newSession();
    auto multihop = newSession();

    auto attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

    addPort(attrs, m_port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(singleHop, attrs));

    attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

    addMultihop(attrs);

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(multihop, attrs));

    EXPECT_EQ(singleHop, trackedSession("10.0.0.1", "10.0.0.2", false));
    EXPECT_EQ(multihop, trackedSession("10.0.0.1", "10.0.0.2", true));

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(singleHop));

    EXPECT_EQ(SAI_NULL_OBJECT_ID, trackedSession("10.0.0.1", "10.0.0.2", false));
    EXPECT_EQ(multihop, trackedSession("10.0.0.1", "10.0.0.2", true));
}

TEST_F(SwitchVppBfdTest, TimersArePassedToVppUnchanged)
{
    auto session = newSession();
    auto attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

    attrs[0].value.u32 = 250000;    // MIN_TX
    attrs[1].value.u32 = 150000;    // MIN_RX
    attrs[2].value.u8 = 5;          // MULTIPLIER

    addPort(attrs, m_port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, attrs));

    ASSERT_EQ(1u, vppMock().bfdCalls.size());
    EXPECT_EQ(250000u, vppMock().bfdCalls[0].min_tx);
    EXPECT_EQ(150000u, vppMock().bfdCalls[0].min_rx);
    EXPECT_EQ(5u, vppMock().bfdCalls[0].detect_mult);
}

/*
 * VPP has a single BFD TOS for all sessions, and the switch remembers the last
 * one it set, across switches as well. So each TOS test first creates a
 * session with a TOS of its own, then checks what the next session sets.
 */
TEST_F(SwitchVppBfdTest, SessionWithoutTosGetsTheSonicDefault)
{
    createWithTos(7);

    vppMock().bfdTosCalls.clear();
    vppMock().calls.clear();

    auto session = newSession();
    auto attrs = sessionAttrs("10.0.0.3", "10.0.0.4");

    addPort(attrs, m_port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, attrs));

    EXPECT_EQ(std::vector<uint8_t>{192}, vppMock().bfdTosCalls);
}

TEST_F(SwitchVppBfdTest, ChangedTosIsSetBeforeTheSessionIsAdded)
{
    createWithTos(10);

    vppMock().bfdTosCalls.clear();
    vppMock().calls.clear();

    createWithTos(46);

    EXPECT_EQ(std::vector<uint8_t>{46}, vppMock().bfdTosCalls);

    auto setTos = vppCallIndex("bfd_udp_set_tos", "");
    auto add = vppCallIndex("bfd_udp_add", PORT_HWIF);

    ASSERT_NE(-1, setTos);
    ASSERT_NE(-1, add);
    EXPECT_LT(setTos, add);
}

TEST_F(SwitchVppBfdTest, SameTosIsNotSetAgain)
{
    createWithTos(20);

    vppMock().bfdTosCalls.clear();

    createWithTos(20);

    EXPECT_TRUE(vppMock().bfdTosCalls.empty());
    EXPECT_EQ(2u, vppMock().bfdCalls.size());
}

TEST_F(SwitchVppBfdTest, TosVppRejectsIsSetAgainForTheNextSession)
{
    createWithTos(30);

    vppMock().bfdTosResult = -1;
    vppMock().bfdTosCalls.clear();
    vppMock().bfdCalls.clear();

    // the session is still added, with the TOS VPP already has
    createWithTos(31);

    EXPECT_EQ(std::vector<uint8_t>{31}, vppMock().bfdTosCalls);
    EXPECT_EQ(1u, vppMock().bfdCalls.size());

    vppMock().bfdTosResult = 0;
    vppMock().bfdTosCalls.clear();

    createWithTos(31);

    EXPECT_EQ(std::vector<uint8_t>{31}, vppMock().bfdTosCalls);
}

TEST_F(SwitchVppBfdTest, SessionVppRejectsIsNotCreatedAndCanBeRetried)
{
    auto session = newSession();
    auto attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

    addPort(attrs, m_port);

    vppMock().bfdAddResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, create(session, attrs));

    EXPECT_FALSE(exists(session));
    EXPECT_EQ(SAI_NULL_OBJECT_ID, trackedSession("10.0.0.1", "10.0.0.2", false));
    ASSERT_EQ(1u, vppMock().bfdCalls.size());
    EXPECT_TRUE(vppMock().bfdCalls[0].is_add);

    // orchagent creates it again
    vppMock().bfdAddResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, create(session, attrs));

    EXPECT_TRUE(exists(session));
    EXPECT_EQ(session, trackedSession("10.0.0.1", "10.0.0.2", false));
}

TEST_F(SwitchVppBfdTest, SessionVppRejectsRestoresTheTosOfTheOtherSessions)
{
    createWithTos(7);

    vppMock().bfdTosCalls.clear();
    vppMock().bfdAddResult = -1;

    auto attrs = sessionAttrs("10.0.0.3", "10.0.0.4");

    addPort(attrs, m_port);
    addTos(attrs, 9);

    EXPECT_EQ(SAI_STATUS_FAILURE, create(newSession(), attrs));

    EXPECT_EQ((std::vector<uint8_t>{9, 7}), vppMock().bfdTosCalls);

    // VPP has TOS 7 again, so the next TOS 7 session sets none
    vppMock().bfdAddResult = 0;
    vppMock().bfdTosCalls.clear();

    createWithTos(7);

    EXPECT_TRUE(vppMock().bfdTosCalls.empty());
}

TEST_F(SwitchVppBfdTest, SessionIsRemovedFromVppWhenItsSaiObjectCannotBeCreated)
{
    auto session = newSession();
    auto attrs = sessionAttrs("10.0.0.1", "10.0.0.2");

    addPort(attrs, m_port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(session, attrs));

    // the same object again, for other addresses: VPP adds the session, the
    // SAI object is not created
    attrs = sessionAttrs("10.0.0.3", "10.0.0.4");

    addPort(attrs, m_port);

    EXPECT_NE(SAI_STATUS_SUCCESS, create(session, attrs));

    ASSERT_EQ(3u, vppMock().bfdCalls.size());
    expectCall(vppMock().bfdCalls[1], true, false, PORT_HWIF, "10.0.0.3", "10.0.0.4");
    expectCall(vppMock().bfdCalls[2], false, false, PORT_HWIF, "10.0.0.3", "10.0.0.4");
    EXPECT_EQ(SAI_NULL_OBJECT_ID, trackedSession("10.0.0.3", "10.0.0.4", false));
    EXPECT_EQ(session, trackedSession("10.0.0.1", "10.0.0.2", false));
}

TEST_F(SwitchVppBfdTest, SessionVppFailsToRemoveIsKept)
{
    auto session = createWithTos(192);

    vppMock().bfdDelResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, remove(session));

    EXPECT_TRUE(exists(session));
    EXPECT_EQ(session, trackedSession("10.0.0.1", "10.0.0.2", false));

    // orchagent removes it again
    vppMock().bfdDelResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, remove(session));

    EXPECT_FALSE(exists(session));
    EXPECT_EQ(SAI_NULL_OBJECT_ID, trackedSession("10.0.0.1", "10.0.0.2", false));
}
