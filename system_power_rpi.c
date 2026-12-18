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
 * The Raspberry Pi power hook for system_power_test.c, with doubles of the
 * PSCI call, the device mapping and the register accesses. The device tree is
 * the real kernel code (kernel/devicetree), which the runner links in. Built
 * only for POWER_HOOK_RPI.
 */

#ifndef HOOK_SOURCE
#define HOOK_SOURCE "../kernel/arch/aarch64/boards/rpi/power.c"
#endif

#include HOOK_SOURCE
#include "system_power_test.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

// Large enough for every bundled Raspberry Pi tree.
#define __BLOB_SIZE_MAX 262144

struct Arm64Platform g_arm64Platform;
struct TestPsci      g_testPsci;
struct TestPm        g_testPm;
const uint64_t       g_testPmWaitReads = __PM_RESET_WAIT_READS;

void
TestPsciApply(void)
{
    g_arm64Platform.PsciConduit = g_testPsci.Conduit;
}

int64_t
Arm64PsciCall(
    _In_ uint64_t function,
    _In_ uint64_t argument1,
    _In_ uint64_t argument2,
    _In_ uint64_t argument3)
{
    TestStep(StepPsciCall);
    g_testPsci.Arguments[0] = function;
    g_testPsci.Arguments[1] = argument1;
    g_testPsci.Arguments[2] = argument2;
    g_testPsci.Arguments[3] = argument3;
    return g_testPsci.Result;
}

void*
kmalloc(size_t size)
{
    return malloc(size);
}

void
kfree(void* pointer)
{
    free(pointer);
}

uintptr_t
Arm64MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    g_testPm.MapCount++;
    g_testPm.Mapped = physical;
    g_testPm.MappedLength = length;
    if (g_testPm.FailMap) {
        return 0;
    }
    return (uintptr_t)&g_testPm.Registers[0];
}

// The offset of a register access, checked to lie in the mapped block.
static uint32_t
__Offset(
    _In_ const volatile void* pointer,
    _In_ size_t               length)
{
    uintptr_t address = (uintptr_t)pointer;
    uintptr_t base = (uintptr_t)&g_testPm.Registers[0];

    CHECK(length == sizeof(uint32_t));
    CHECK(address >= base && address + length <= base + sizeof(g_testPm.Registers));
    CHECK(((address - base) & 3) == 0);
    return (uint32_t)(address - base);
}

void
WriteVolatileMemory(
    _In_ volatile void* pointer,
    _In_ void*          data,
    _In_ size_t         length)
{
    uint32_t offset = __Offset(pointer, length);
    uint32_t value = *(uint32_t*)data;

    TestStep(StepPmWrite);
    CHECK(g_testPm.WriteCount < 8);
    g_testPm.Writes[g_testPm.WriteCount][0] = offset;
    g_testPm.Writes[g_testPm.WriteCount][1] = value;
    g_testPm.WriteCount++;
    g_testPm.Registers[offset / 4] = value;
}

void
ReadVolatileMemory(
    _In_ const volatile void* pointer,
    _In_ volatile void*       data,
    _In_ size_t               length)
{
    uint32_t offset = __Offset(pointer, length);

    // Only the first read is a step, so the wait does not fill the list.
    if (g_testPm.Reads == 0) {
        TestStep(StepPmRead);
    }
    g_testPm.Reads++;
    *(volatile uint32_t*)data = g_testPm.Registers[offset / 4];
}

uint32_t
TestRpiInitialize(
    _In_ const char* path)
{
    static uint8_t blob[__BLOB_SIZE_MAX];
    DeviceTree_t*  tree;
    FILE*          file;
    size_t         size;
    oserr_t        oserr;

    file = fopen(path, "rb");
    if (file == NULL) {
        printf("cannot open %s\n", path);
        return OS_EUNKNOWN;
    }
    size = fread(blob, 1, sizeof(blob), file);
    fclose(file);

    oserr = DeviceTreeCreate(blob, (uint32_t)size, &tree);
    if (oserr != OS_EOK) {
        printf("DeviceTreeCreate failed on %s: %u\n", path, (unsigned int)oserr);
        return OS_EUNKNOWN;
    }
    oserr = RpiPowerInitialize(tree);
    DeviceTreeDestroy(tree);
    return oserr;
}

void
TestRpiForget(void)
{
    g_pmRegisters = 0;
    g_pmUse = __PmResetOnly;
}
