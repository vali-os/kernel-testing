/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 *
 * The program side of the SMEP self-test. See program-access.h.
 */
#include <ddk/interrupts/interrupt.h>
#include <os/syslog.h>
#include <os/mollenos.h>
#include <threads.h>
#include <time.h>
#include "program-access.h"

// The EDU register that raises the interrupt.
#define __REGISTER_RAISE 0x60

// How long the driver waits for the handler, in seconds. The interrupt comes at once, so the
// limit only ends a run where it got lost.
#define __WAIT_SECONDS 5

// Set by __RunByKernel. This is memory of the driver process.
static volatile unsigned int g_wasRun;

// The kernel calls this with all of its rights, so it does this one thing only. The mark keeps
// the compiler from using registers that the kernel does not save.
DDK_IRQ_HANDLER
static __attribute__((noinline)) void
__RunByKernel(void)
{
    g_wasRun = 1;
}

static oserr_t
__CheckSingleCore(void)
{
    OSSystemCPUInfo_t info;
    size_t            bytesQueried;
    oserr_t           status;

    status = OSSystemQuery(OSSYSTEMQUERY_CPUINFO, &info, sizeof(info), &bytesQueried);
    if (status != OS_EOK) {
        ERROR("EDU program access: FAILED reading the number of cores: %u", status);
        return status;
    }
    if (info.NumberOfActiveCores != 1) {
        ERROR("EDU program access: FAILED the machine has %u cores, the test needs one",
              (unsigned int)info.NumberOfActiveCores);
        return OS_ENOTSUPPORTED;
    }
    return OS_EOK;
}

// Waits without a sleep, so the driver process stays the current one.
static oserr_t
__WaitForHandler(
    _In_ struct ProgramAccess* access)
{
    struct timespec start;
    struct timespec now;

    if (timespec_get(&start, TIME_MONOTONIC) != TIME_MONOTONIC) {
        ERROR("EDU program access: FAILED reading the clock");
        return OS_EUNKNOWN;
    }
    while (atomic_load(&access->Address) != 0) {
        if (timespec_get(&now, TIME_MONOTONIC) != TIME_MONOTONIC) {
            ERROR("EDU program access: FAILED reading the clock");
            return OS_EUNKNOWN;
        }
        if (now.tv_sec - start.tv_sec > __WAIT_SECONDS) {
            ERROR("EDU program access: FAILED the handler did not finish");
            return OS_ETIMEOUT;
        }
    }
    return OS_EOK;
}

oserr_t
ProgramAccessRun(
    _In_ struct ProgramAccess* access,
    _In_ DeviceIo_t*           registers)
{
    uintptr_t address = (uintptr_t)__RunByKernel;
    oserr_t   status;

    status = __CheckSingleCore();
    if (status != OS_EOK) {
        return status;
    }

    // Both pages must be there before the interrupt, as the kernel cannot fill a page in a
    // handler.
    (void)*(volatile const unsigned char*)address;
    g_wasRun = 0;

    // The sleep lets the line reach the serial port. It also gives the driver a new time slice,
    // so that no timer interrupt switches to another process before the handler runs.
    WARNING("EDU program access: the handler calls 0x%llx next", (unsigned long long)address);
    if (thrd_sleep(&(struct timespec) { .tv_nsec = 200000000 }, NULL) != 0) {
        ERROR("EDU program access: FAILED the sleep before the interrupt was cut short");
        return OS_EUNKNOWN;
    }

    atomic_store(&access->Address, address);
    DeviceIoWrite(registers, __REGISTER_RAISE, 1, 4);
    status = __WaitForHandler(access);
    if (status != OS_EOK) {
        return status;
    }
    if (g_wasRun != 1) {
        ERROR("EDU program access: FAILED the handler returned, but 0x%llx did not run in this process",
              (unsigned long long)address);
        return OS_EUNKNOWN;
    }
    WARNING("EDU program access: the kernel ran 0x%llx, and the flag is set", (unsigned long long)address);
    return OS_EOK;
}
