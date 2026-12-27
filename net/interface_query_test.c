/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test of how the watcher of the network driver end test waits for netd
 * (testing/target/netdriverend). The lookup of netd, the client calls, the
 * clock and the sleep are replaced by the functions below. The clock only
 * moves when the watcher sleeps.
 */

#include "net_test.h"
#include <ddk/utils.h>

// The host version of ddk/utils.h has no NOTICE.
#define NOTICE(...) NetTestLog("NOTICE", __VA_ARGS__)

#include "interface_query.c"
#include "netdriverend.c"

#define NETD_HANDLE 116U
#define NEVER       UINT32_MAX

// netd can be found from this lookup on. The first lookup is number 1.
static uint32_t g_foundAtLookup;
static uint32_t g_lookups;

// What a send returns, and how many were made.
static int      g_sendStatus;
static uint32_t g_sends;
static uint64_t g_nowMs;

uuid_t
OSServiceGetNet(void)
{
    g_lookups++;
    return g_lookups >= g_foundAtLookup ? NETD_HANDLE : UUID_INVALID;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

int
sys_netconfig_get_interface(gracht_client_t* client, struct gracht_message_context* context, const uint32_t after)
{
    struct vali_link_message* msg = (struct vali_link_message*)context;

    CHECK(after == 0);
    // A message without the handle of netd can never arrive.
    CHECK(msg->address.Type == IPC_ADDRESS_HANDLE && msg->address.Data.GlobalHandleID == NETD_HANDLE);
    g_sends++;
    if (g_sendStatus != 0) {
        errno = EPIPE;
    }
    return g_sendStatus;
}

int
sys_netconfig_get_interface_result(gracht_client_t* client, struct gracht_message_context* context,
                                   oserr_t* result_out, struct sys_netif_info* info_out)
{
    *result_out = OS_EOK;
    info_out->id = 1;
    info_out->device = 12;
    info_out->adapter = SYS_NETIF_ADAPTER_RUNNING;
    info_out->link = SYS_NETIF_LINK_UP;
    info_out->dhcp = SYS_NETIF_DHCP_BOUND;
    info_out->address.family = SYS_NETIF_FAMILY_IPV4;
    return 0;
}

int
gracht_client_await_timeout(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags,
                            unsigned int timeout_ms)
{
    return 0;
}

int
gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context)
{
    return GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(gracht_client_t* client, struct gracht_message_context* context)
{
    return 0;
}

oserr_t
OSGetTime(enum OSTimeSource source, OSTimestamp_t* time)
{
    CHECK(source == OSTimeSource_MONOTONIC);
    time->Seconds = (int64_t)(g_nowMs / 1000U);
    time->Nanoseconds = (int64_t)(g_nowMs % 1000U) * 1000000;
    return OS_EOK;
}

int
usched_job_sleep_us(uint64_t microseconds)
{
    g_nowMs += microseconds / 1000U;
    return 0;
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    return 1;
}

static oserr_t
WaitForLease(uint32_t foundAtLookup, int sendStatus, uint64_t* waitedOut)
{
    TestInterface_t interface;

    g_foundAtLookup = foundAtLookup;
    g_sendStatus = sendStatus;
    g_lookups = 0;
    g_sends = 0;
    g_nowMs = 5000;
    atomic_store(&NetTestErrorLines, 0);
    return __WaitForState(TEST_INTERFACE_BOUND, __BOUND_LIMIT_MS, &interface, waitedOut);
}

// netd is started late. In one of the runs it registers its path between two
// lookups that follow each other directly. A query that looks up netd twice
// fails there, as its message was made without the handle.
static void
TestNetdStartsLate(void)
{
    uint64_t waited;

    for (uint32_t found = 1; found <= 4; found++) {
        CHECK_OK(WaitForLease(found, 0, &waited));
        CHECK(g_sends == 1 && waited == (uint64_t)(found - 1) * __POLL_MS);
        CHECK(atomic_load(&NetTestErrorLines) == 0);
    }
}

// A send that fails is an error at once, as netd was found.
static void
TestFailedSendIsAnError(void)
{
    uint64_t waited;

    CHECK_STATUS(OS_ECONNABORTED, WaitForLease(1, -1, &waited));
    CHECK(g_sends == 1 && g_nowMs == 5000);
    CHECK(atomic_load(&NetTestErrorLines) == 1);
}

// Without netd the wait ends at its time limit, with one error line.
static void
TestNetdNeverStarts(void)
{
    uint64_t waited;

    CHECK_STATUS(OS_ETIMEOUT, WaitForLease(NEVER, 0, &waited));
    CHECK(g_sends == 0 && g_nowMs == 5000 + __BOUND_LIMIT_MS);
    CHECK(atomic_load(&NetTestErrorLines) == 1);
}

int
main(void)
{
    TestNetdStartsLate();
    TestFailedSendIsAnError();
    TestNetdNeverStarts();
    puts("interface_query_test: ok");
    return 0;
}
