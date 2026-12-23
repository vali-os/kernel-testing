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
 * Device tree setup of the Raspberry Pi board (boards/rpi/board.c) with one
 * core and stand-ins for what it calls. It checks that the report of the
 * device pool size runs once, and only after the serial console is set up.
 * A tree the platform cannot use ends the boot before both.
 */

#include <arch/utils.h>
#include <arm64/devicetree.h>
#include <arm64/platform.h>
#include <assert.h>
#include <component/cpu.h>
#include <component/ic.h>
#include <machine.h>
#include <stdio.h>
#include <string.h>
#include "device-pool.h"
#include "early-serial.h"
#include "power.h"

struct Arm64Platform          g_arm64Platform;
static SystemMachine_t        g_machine;
static PlatformCpuCoreBlock_t g_bootBlock;
static oserr_t                g_platformStatus;
static unsigned int           g_consoles;
static unsigned int           g_reports;
static unsigned int           g_controllers;

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

void
SetMachineUmaMode(void)
{
}

PlatformCpuCoreBlock_t*
CpuCorePlatformBlock(
    SystemCpuCore_t* core)
{
    (void)core;
    return &g_bootBlock;
}

void
CpuCoreRegister(
    SystemCpu_t*       cpu,
    uuid_t             coreId,
    SystemCpuState_t   initialState,
    int                external)
{
    (void)cpu;
    (void)coreId;
    (void)initialState;
    (void)external;
    assert(!"a board with one core registers no other core");
}

SystemCpuCore_t*
GetProcessorCore(
    uuid_t coreId)
{
    (void)coreId;
    assert(!"a board with one core looks up no other core");
    return NULL;
}

oserr_t
Arm64DeviceTreeReadPlatform(
    const DeviceTree_t*                        tree,
    uint64_t                                   bootAffinity,
    struct Arm64DeviceTreePlatformDescription* descriptionOut)
{
    (void)tree;
    (void)bootAffinity;
    descriptionOut->Count = 1;
    return g_platformStatus;
}

void
RpiInitializeConsole(
    const struct Arm64Platform* platform)
{
    assert(platform != NULL);
    g_consoles++;
}

void
RpiDevicePoolReport(void)
{
    assert(g_consoles == 1);
    g_reports++;
}

oserr_t
RpiPowerInitialize(
    const DeviceTree_t* tree)
{
    (void)tree;
    return OS_EOK;
}

oserr_t
CreateInterruptController(
    uuid_t       id,
    int          interruptBase,
    int          interruptCount,
    uintptr_t    registers)
{
    (void)id;
    (void)interruptBase;
    (void)interruptCount;
    (void)registers;
    g_controllers++;
    return OS_EOK;
}

int
main(void)
{
    static DeviceTree_t tree;

    g_platformStatus = OS_EINVALPARAMS;
    assert(ArchDeviceTreeInitialize(&tree) == OS_EINVALPARAMS);
    assert(g_consoles == 0 && g_reports == 0 && g_controllers == 0);

    g_platformStatus = OS_EOK;
    assert(ArchDeviceTreeInitialize(&tree) == OS_EOK);
    assert(g_consoles == 1 && g_controllers == 1);
    assert(g_reports == 1);
    puts("Raspberry Pi board: one report of the device pool size, after the console");
    return 0;
}
