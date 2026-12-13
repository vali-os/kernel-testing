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
 * The x86 power hook for system_power_test.c, with doubles of the kernel's
 * S5 values, its sleep and reset register writers (firmware/acpi/sleep.h) and port
 * I/O. Built only for POWER_HOOK_X86.
 */

#ifndef HOOK_SOURCE
#define HOOK_SOURCE "../kernel/arch/x86/components/power.c"
#endif

#include HOOK_SOURCE
#include "system_power_test.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

struct TestX86 g_testX86;
const size_t   g_testX86PortReadsPerWait = __PORT_READS_PER_WAIT;

int AcpiAvailable(void) { return g_testX86.AcpiAvailable; }

oserr_t
AcpiSleepValuesGet(
    uint32_t sleepState,
    uint8_t* sleepTypeAOut,
    uint8_t* sleepTypeBOut)
{
    CHECK(sleepState == ACPI_STATE_S5);
    TestStep(StepSleepValues);
    if (g_testX86.SleepValuesResult == OS_EOK) {
        *sleepTypeAOut = 5;
        *sleepTypeBOut = 5;
    }
    return g_testX86.SleepValuesResult;
}

// The kernel's own S5 register writes.
oserr_t
AcpiSleepStateEnter(
    uint32_t sleepState)
{
    TestStep(StepSleepRegisters);
    g_testX86.SleepState = (uint8_t)sleepState;
    return g_testX86.SleepRegistersResult;
}

// The cache write-back (WBINVD). The hook must not call it on the S5 path,
// so a call is recorded and the test fails on it.
void
__wbinvd(void)
{
    TestStep(StepCacheFlush);
}

oserr_t
AcpiResetRegisterWrite(void)
{
    TestStep(StepAcpiReset);
    return g_testX86.ResetResult;
}

oserr_t
ReadDirectIo(
    _In_  DeviceIoType_t type,
    _In_  uintptr_t      address,
    _In_  size_t         width,
    _Out_ size_t*        value)
{
    CHECK(type == DeviceIoPortBased && address == 0x64 && width == 1);
    *value = g_testX86.BusyReads > 0 ? 0x02 : 0;
    if (g_testX86.BusyReads > 0) {
        g_testX86.BusyReads--;
    }
    return OS_EOK;
}

oserr_t
WriteDirectIo(
    _In_ DeviceIoType_t type,
    _In_ uintptr_t      address,
    _In_ size_t         width,
    _In_ size_t         value)
{
    CHECK(type == DeviceIoPortBased && width == 1);
    CHECK(g_testX86.PortWriteCount < 8);
    TestStep(StepPortWrite);
    // A write to the keyboard controller while it is busy would be lost.
    CHECK(address != 0x64 || g_testX86.BusyReads == 0);
    g_testX86.PortWrites[g_testX86.PortWriteCount][0] = address;
    g_testX86.PortWrites[g_testX86.PortWriteCount][1] = value;
    g_testX86.PortWriteCount++;
    return OS_EOK;
}
