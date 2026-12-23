// This file Copyright © Mnemosyne LLC.
// It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
// or any future license endorsed by Mnemosyne LLC.
// License text can be found in the licenses/ folder.

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>

#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>

#define LIBTRANSMISSION_PORT_FORWARDING_MODULE

#include <libtransmission/net.h>
#include <libtransmission/port-forwarding-upnp.h>
#include <libtransmission/types.h>
#include <libtransmission/utils.h>

#include <gtest/gtest.h>

using namespace std::literals;

namespace
{
// A fake router, driven through the miniupnpc functions defined below.
struct FakeRouter
{
    bool discoverable = true;
    bool accepts_mappings = true;
    std::string control_url = "http://192.0.2.1:1111/ctl";

    std::atomic<int> n_discover = 0; // incremented in tr_upnp's worker thread
    int n_add = 0;
    std::string mapped_url;

    [[nodiscard]] bool reachable_at(char const* url) const
    {
        return url != nullptr && control_url == url;
    }
};

FakeRouter* router = nullptr;
} // namespace

// These definitions take precedence over the miniupnpc library's own,
// so the tests never touch the network.
extern "C"
{
#if (MINIUPNPC_API_VERSION >= 14)
    UPNPDev* upnpDiscover(int, char const*, char const*, int, int, unsigned char, int* error)
#else
    UPNPDev* upnpDiscover(int, char const*, char const*, int, int, int* error)
#endif
    {
        if (router != nullptr)
        {
            ++router->n_discover;
        }

        static auto device = UPNPDev{};
        *error = UPNPDISCOVER_SUCCESS;
        return &device;
    }

    void freeUPNPDevlist(UPNPDev* /*devlist*/)
    {
    }

    void FreeUPNPUrls(UPNPUrls* urls)
    {
        std::free(urls->controlURL);
        urls->controlURL = nullptr;
    }

#if (MINIUPNPC_API_VERSION >= 18)
    int UPNP_GetValidIGD(UPNPDev*, UPNPUrls* urls, IGDdatas* data, char* lanaddr, int lanaddrlen, char*, int)
#else
    int UPNP_GetValidIGD(UPNPDev*, UPNPUrls* urls, IGDdatas* data, char* lanaddr, int lanaddrlen)
#endif
    {
        if (router == nullptr || !router->discoverable)
        {
            return 0;
        }

        urls->controlURL = strdup(router->control_url.c_str());
        std::strncpy(data->first.servicetype, "WANIPConnection", sizeof(data->first.servicetype) - 1);
        std::strncpy(lanaddr, "192.0.2.2", lanaddrlen);
        return 1;
    }

    int UPNP_AddPortMapping(
        char const* control_url,
        char const*,
        char const*,
        char const*,
        char const*,
        char const*,
        char const*,
        char const*,
        char const*)
    {
        ++router->n_add;

        if (!router->accepts_mappings || !router->reachable_at(control_url))
        {
            return UPNPCOMMAND_HTTP_ERROR;
        }

        router->mapped_url = control_url;
        return UPNPCOMMAND_SUCCESS;
    }

    int UPNP_DeletePortMapping(char const*, char const*, char const*, char const*, char const*)
    {
        return UPNPCOMMAND_SUCCESS;
    }

    int UPNP_GetSpecificPortMappingEntry(
        char const* control_url,
        char const*,
        char const*,
        char const*,
        char const*,
        char*,
        char*,
        char*,
        char*,
        char*)
    {
        return router->reachable_at(control_url) ? UPNPCOMMAND_SUCCESS : UPNPCOMMAND_HTTP_ERROR;
    }
} // extern "C"

namespace tr::test
{

class UpnpTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        router = &router_;
        tr_timeUpdate(Now);
        upnp_ = tr_upnpInit();
    }

    void TearDown() override
    {
        pulse(false, false); // unmap
        tr_upnpClose(upnp_);
        router = nullptr;
        tr_timeUpdate(std::time(nullptr));
    }

    tr_port_forwarding_state pulse(bool do_port_check = false, bool is_enabled = true)
    {
        return tr_upnpPulse(upnp_, Port, Port, is_enabled, do_port_check, {});
    }

    bool pulseUntilMapped()
    {
        for (int i = 0; i < 200; ++i)
        {
            if (pulse() == TR_PORT_MAPPED)
            {
                return true;
            }

            std::this_thread::sleep_for(10ms);
        }

        return false;
    }

    // Long enough for the worker thread to finish a discovery and for its result to be handled.
    void pulseForAWhile()
    {
        for (int i = 0; i < 30; ++i)
        {
            pulse();
            std::this_thread::sleep_for(10ms);
        }
    }

    static auto constexpr Now = time_t{ 1000000 };
    static auto constexpr Port = tr_port::from_host(51413);

    FakeRouter router_;
    tr_upnp* upnp_ = nullptr;
};

TEST_F(UpnpTest, findsRouterAgainWhenItsUrlChanges)
{
    ASSERT_TRUE(pulseUntilMapped());

    router_.control_url = "http://192.0.2.1:2222/ctl";
    EXPECT_NE(TR_PORT_MAPPED, pulse(true));

    tr_timeUpdate(Now + 60);
    EXPECT_TRUE(pulseUntilMapped());
    EXPECT_EQ(router_.control_url, router_.mapped_url);
}

TEST_F(UpnpTest, waitsAfterMappingFails)
{
    router_.accepts_mappings = false;
    pulseForAWhile();
    EXPECT_EQ(2, router_.n_add); // TCP and UDP
    EXPECT_EQ(1, router_.n_discover);

    tr_timeUpdate(Now + 59);
    pulseForAWhile();
    EXPECT_EQ(2, router_.n_add);
    EXPECT_EQ(1, router_.n_discover);

    tr_timeUpdate(Now + 60);
    pulseForAWhile();
    EXPECT_EQ(4, router_.n_add);
    EXPECT_EQ(2, router_.n_discover);
}

TEST_F(UpnpTest, waitsAfterDiscoveryFails)
{
    router_.discoverable = false;
    pulseForAWhile();
    EXPECT_EQ(1, router_.n_discover);

    router_.discoverable = true;
    tr_timeUpdate(Now + 60);
    EXPECT_TRUE(pulseUntilMapped());
    EXPECT_EQ(2, router_.n_discover);
}

} // namespace tr::test
