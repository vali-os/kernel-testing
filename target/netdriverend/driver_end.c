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
 * Network driver end test, the part inside the driver. It is never part of the
 * normal system.
 *
 * testing/net/driver_end_boot.py links this file and interface_query.c with
 * the unchanged object files of a real network driver, for example virtio-net.
 * The linker option -wrap:OnLoad sends the driver's start through __wrap_OnLoad
 * below, which starts one extra job. The rest of the driver is the production
 * code.
 *
 * The job asks netd until the interface of the card has a DHCP lease. Then it
 * ends the process with _Exit, which runs no cleanup. The driver does not close
 * its session with netd and does not stop its card, so the kernel, deviced and
 * netd must clean up, as after a crash.
 *
 * With NETDRIVEREND_KEEP_RUNNING defined the job does not end the process. The
 * runner uses this to show that its checks fail when no driver ends.
 *
 * Result lines, all from the driver process:
 *   netdriverend: interface <id> of device <device> is bound, ending the driver
 *   netdriverend: interface <id> of device <device> is bound, the driver keeps running
 *   netdriverend: FAIL driver <reason>
 */

#include <ddk/utils.h>
#include <os/usched/job.h>
#include <stdlib.h>

#include "interface_query.h"

// How often the job asks netd, and how long it waits for the lease.
#define __POLL_MS         250U
#define __BOUND_LIMIT_MS  240000U

// The time between the lease and the end of the driver. The watcher
// (netdriverend.c) asks netd every 250 ms and must see the lease first.
#define __SETTLE_MS       3000U

// The exit code of the driver. The runner looks for it in deviced's log line.
#define __EXIT_CODE       77

// The OnLoad of the driver. The linker makes this name for -wrap:OnLoad.
extern oserr_t __real_OnLoad(void);

static oserr_t
__WaitUntilBound(
    _Out_ TestInterface_t* interfaceOut)
{
    oserr_t oserr;

    for (unsigned int waited = 0; waited < __BOUND_LIMIT_MS; waited += __POLL_MS) {
        oserr = TestInterfaceQuery(interfaceOut);
        if (oserr == OS_EOK && interfaceOut->State == TEST_INTERFACE_BOUND) {
            return OS_EOK;
        }
        if (oserr != OS_EOK && oserr != OS_ENOENT) {
            return oserr;
        }
        if (usched_job_sleep_us(__POLL_MS * 1000U) != 0) {
            ERROR("netdriverend: the driver job could not sleep");
            return OS_EUNKNOWN;
        }
    }
    return OS_ETIMEOUT;
}

static void
__EndDriverJob(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    TestInterface_t interface;
    oserr_t         oserr;
    _CRT_UNUSED(argument);
    _CRT_UNUSED(cancellationToken);

    oserr = __WaitUntilBound(&interface);
    if (oserr != OS_EOK) {
        ERROR("netdriverend: FAIL driver saw no lease: %u", oserr);
        return;
    }

    if (usched_job_sleep_us(__SETTLE_MS * 1000U) != 0) {
        ERROR("netdriverend: FAIL driver could not sleep");
        return;
    }

#ifdef NETDRIVEREND_KEEP_RUNNING
    NOTICE("netdriverend: interface %u of device %u is bound, the driver keeps running",
           interface.Id, interface.Device);
#else
    NOTICE("netdriverend: interface %u of device %u is bound, ending the driver",
           interface.Id, interface.Device);
    _Exit(__EXIT_CODE);
#endif
}

oserr_t
__wrap_OnLoad(void)
{
    oserr_t oserr;

    oserr = __real_OnLoad();
    if (oserr != OS_EOK) {
        ERROR("netdriverend: FAIL driver did not load: %u", oserr);
        return oserr;
    }

    if (usched_job_queue(__EndDriverJob, NULL) == UUID_INVALID) {
        ERROR("netdriverend: FAIL driver could not queue its job");
    }
    return OS_EOK;
}
