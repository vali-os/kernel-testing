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
 * Network driver end test, the watcher. A test program, never part of the
 * normal system: it is built by testing/net/driver_end_boot.py and only goes
 * into its test images. processd starts it from the initial ramdisk as a
 * service during boot.
 *
 * It asks netd for the interface of the network card and checks what netd says
 * before and after the driver of the card has ended (driver_end.c):
 *
 *   1. The interface has a DHCP lease.
 *   2. The interface is gone.
 *   3. For 15 seconds netd keeps answering and has no interface. netd would try
 *      to attach to a failed adapter again after 1 second.
 *
 * Every step has a time limit. Result lines:
 *   netdriverend: watching, interface <id> of device <device> is bound
 *   netdriverend: interface <id> of device <device> is gone after <ms> ms
 *   netdriverend: interface <id> of device <device> came back after <ms> ms
 *   netdriverend: PASS netd answered <count> queries in <ms> ms and has no interface
 *   netdriverend: FAIL <reason>
 * The last line is always a PASS or a FAIL line.
 */

#include <ddk/service/service.h>
#include <os/syslog.h>
#include <os/time.h>
#include <os/usched/job.h>

#include "interface_query.h"

// How often the watcher asks netd.
#define __POLL_MS         250U

// The time limit of each step. The first one covers the boot and the DHCP
// exchange. The driver ends 3 seconds after its lease.
#define __BOUND_LIMIT_MS  240000U
#define __GONE_LIMIT_MS   60000U

// How long the watcher goes on after the interface is gone.
#define __WATCH_MS        15000U

static void
__Sleep(void)
{
    if (usched_job_sleep_us(__POLL_MS * 1000U) != 0) {
        WARNING("netdriverend: the watcher could not sleep");
    }
}

// Reads the monotonic clock in milliseconds.
static oserr_t
__Now(
    _Out_ uint64_t* millisecondsOut)
{
    OSTimestamp_t time;
    oserr_t       oserr;

    oserr = OSGetTime(OSTimeSource_MONOTONIC, &time);
    if (oserr != OS_EOK) {
        ERROR("netdriverend: reading the clock failed: %u", oserr);
        return oserr;
    }
    *millisecondsOut = ((uint64_t)time.Seconds * 1000U) + ((uint64_t)time.Nanoseconds / 1000000U);
    return OS_EOK;
}

// Asks netd until its first interface is in the wanted state. netd may not be
// started yet, which is OS_ENOENT. The time until netd starts counts towards
// limitMs. waitedOut receives the time it took.
static oserr_t
__WaitForState(
    _In_  enum TestInterfaceState state,
    _In_  uint64_t                limitMs,
    _Out_ TestInterface_t*        interfaceOut,
    _Out_ uint64_t*               waitedOut)
{
    unsigned int queries = 0;
    uint64_t     start;
    uint64_t     now;
    oserr_t      queryStatus;
    oserr_t      oserr;

    oserr = __Now(&start);
    if (oserr != OS_EOK) {
        return oserr;
    }

    for (;;) {
        queryStatus = TestInterfaceQuery(interfaceOut);
        if (queryStatus != OS_EOK && queryStatus != OS_ENOENT) {
            return queryStatus;
        }
        if (queryStatus == OS_EOK && interfaceOut->State == state) {
            break;
        }
        if (queryStatus == OS_ENOENT && queries == 0) {
            DEBUG("netdriverend: netd is not started yet, asking again every %u ms", __POLL_MS);
        }
        queries++;

        oserr = __Now(&now);
        if (oserr != OS_EOK) {
            return oserr;
        }
        if (now - start >= limitMs) {
            // Once netd is found it stays found, so it was never there.
            if (queryStatus == OS_ENOENT) {
                ERROR("netdriverend: netd did not start within %llu ms and never answered",
                      (unsigned long long)limitMs);
            }
            return OS_ETIMEOUT;
        }
        __Sleep();
    }

    oserr = __Now(&now);
    if (oserr != OS_EOK) {
        return oserr;
    }
    *waitedOut = now - start;
    return OS_EOK;
}

// Step 3. Asks netd for __WATCH_MS and logs the result line.
static void
__WatchWithoutInterface(void)
{
    TestInterface_t interface;
    unsigned int    queries = 0;
    uint64_t        start;
    uint64_t        now;
    oserr_t         oserr;

    oserr = __Now(&start);
    if (oserr != OS_EOK) {
        ERROR("netdriverend: FAIL the watch could not start: %u", oserr);
        return;
    }

    do {
        __Sleep();
        oserr = TestInterfaceQuery(&interface);
        if (oserr != OS_EOK) {
            ERROR("netdriverend: FAIL netd stopped answering after %u queries: %u", queries, oserr);
            return;
        }
        queries++;

        oserr = __Now(&now);
        if (oserr != OS_EOK) {
            ERROR("netdriverend: FAIL the watch lost the clock: %u", oserr);
            return;
        }
        if (interface.State != TEST_INTERFACE_NONE) {
            NOTICE("netdriverend: interface %u of device %u came back after %llu ms",
                   interface.Id, interface.Device, (unsigned long long)(now - start));
            ERROR("netdriverend: FAIL netd has an interface again");
            return;
        }
    } while (now - start < __WATCH_MS);

    NOTICE("netdriverend: PASS netd answered %u queries in %llu ms and has no interface",
           queries, (unsigned long long)(now - start));
}

static void
__WatchJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    TestInterface_t bound;
    TestInterface_t interface;
    uint64_t        waited;
    oserr_t         oserr;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    oserr = __WaitForState(TEST_INTERFACE_BOUND, __BOUND_LIMIT_MS, &bound, &waited);
    if (oserr != OS_EOK) {
        ERROR("netdriverend: FAIL the interface got no lease: %u", oserr);
        return;
    }
    NOTICE("netdriverend: watching, interface %u of device %u is bound", bound.Id, bound.Device);

    oserr = __WaitForState(TEST_INTERFACE_NONE, __GONE_LIMIT_MS, &interface, &waited);
    if (oserr != OS_EOK) {
        ERROR("netdriverend: FAIL interface %u of device %u is not gone: %u",
              bound.Id, bound.Device, oserr);
        return;
    }
    NOTICE("netdriverend: interface %u of device %u is gone after %llu ms",
           bound.Id, bound.Device, (unsigned long long)waited);

    __WatchWithoutInterface();
}

void
ServiceInitialize(
    _In_ struct ServiceStartupOptions* startupOptions)
{
    _CRT_UNUSED(startupOptions);

    // ServiceInitialize must return quickly, so the watch runs in its own job.
    if (usched_job_queue(__WatchJob, NULL) == UUID_INVALID) {
        ERROR("netdriverend: FAIL the watcher could not queue its job");
    }
}
