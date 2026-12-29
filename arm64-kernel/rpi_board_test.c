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

#include <arch/types.h>
#include <arch/platform.h>
#include <arch/firmware.h>
#include <arm64/board.h>
#include <arm64/devicetree.h>
#include <arm64/platform.h>
#include <assert.h>
#include <component/cpu.h>
#include <machine.h>
#include <stdio.h>
#include <string.h>
#include "bcm2711-msi.h"
#include "brcm-l2.h"
#include "device-pool.h"
#include "early-serial.h"
#include "mip.h"
#include "power.h"

// What the device tree says about the GIC.
#define TEST_GIC_PHANDLE         77
#define TEST_GIC_DISTRIBUTOR     0xff841000
#define TEST_GIC_INTERRUPT_COUNT 256

struct Arm64Platform          g_arm64Platform;
static SystemMachine_t        g_machine;
static ArchCpuCoreBlock_t g_bootBlock;
static oserr_t                g_platformStatus;
static unsigned int           g_consoles;
static unsigned int           g_reports;
static const DeviceTree_t*    g_activeTree;
static unsigned int           g_mipCalls;
static uint32_t               g_mipGicId;
static uint32_t               g_mipCount;
static oserr_t                g_mipStatus = OS_EOK;
static unsigned int           g_msiCalls;
static uint32_t               g_msiGicId;
static uint32_t               g_msiCount;
static oserr_t                g_msiStatus = OS_EOK;
static unsigned int           g_l2Calls;
static uint32_t               g_l2GicId;
static uint32_t               g_l2Count;

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

void
ArchPlatformSetUmaMode(void)
{
}

ArchCpuCoreBlock_t*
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
    descriptionOut->Platform.Gic.GicId = TEST_GIC_PHANDLE;
    descriptionOut->Platform.Gic.Distributor = TEST_GIC_DISTRIBUTOR;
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

const DeviceTree_t*
DeviceTreeGet(void)
{
    return g_activeTree;
}

oserr_t
Arm64MipInitialize(
    _In_ const DeviceTree_t* tree,
    _In_ uint32_t            gicId,
    _In_ uint32_t            interruptCount)
{
    assert(tree == g_activeTree);
    g_mipCalls++;
    g_mipGicId = gicId;
    g_mipCount = interruptCount;
    return g_mipStatus;
}

oserr_t
Arm64Bcm2711MsiInitialize(
    _In_ const DeviceTree_t* tree,
    _In_ uint32_t            gicId,
    _In_ uint32_t            interruptCount)
{
    assert(tree == g_activeTree);
    g_msiCalls++;
    g_msiGicId = gicId;
    g_msiCount = interruptCount;
    return g_msiStatus;
}

void
Arm64BrcmL2Initialize(
    _In_ const DeviceTree_t* tree,
    _In_ uint32_t            gicId,
    _In_ uint32_t            interruptCount)
{
    assert(tree == g_activeTree);
    g_l2Calls++;
    g_l2GicId = gicId;
    g_l2Count = interruptCount;
}

static void
__ResetBoardInterruptCounts(void)
{
    g_mipCalls = g_msiCalls = g_l2Calls = 0;
    g_mipGicId = g_msiGicId = g_l2GicId = 0;
    g_mipCount = g_msiCount = g_l2Count = 0;
    g_mipStatus = OS_EOK;
    g_msiStatus = OS_EOK;
}

int
main(void)
{
    static DeviceTree_t tree;

    g_platformStatus = OS_EINVALPARAMS;
    assert(ArchDeviceTreeInitialize(&tree) == OS_EINVALPARAMS);
    assert(g_consoles == 0 && g_reports == 0);
    assert(g_arm64Platform.Gic.GicId == 0 && g_arm64Platform.Gic.Distributor == 0);

    g_platformStatus = OS_EOK;
    assert(ArchDeviceTreeInitialize(&tree) == OS_EOK);
    assert(g_consoles == 1 && g_reports == 1);
    assert(g_arm64Platform.Gic.GicId == TEST_GIC_PHANDLE);
    assert(g_arm64Platform.Gic.Distributor == TEST_GIC_DISTRIBUTOR);

    // Missing device tree fails before calling any board interrupt controller.
    g_activeTree = NULL;
    __ResetBoardInterruptCounts();
    assert(Arm64BoardInterruptInitialize(TEST_GIC_PHANDLE, TEST_GIC_INTERRUPT_COUNT) == OS_ENOENT);
    assert(g_mipCalls == 0 && g_msiCalls == 0 && g_l2Calls == 0);

    // GIC ID and interrupt count are forwarded directly to MIP, BCM2711 MSI, and L2.
    g_activeTree = &tree;
    __ResetBoardInterruptCounts();
    assert(Arm64BoardInterruptInitialize(TEST_GIC_PHANDLE, TEST_GIC_INTERRUPT_COUNT) == OS_EOK);
    assert(g_mipCalls == 1 && g_mipGicId == TEST_GIC_PHANDLE && g_mipCount == TEST_GIC_INTERRUPT_COUNT);
    assert(g_msiCalls == 1 && g_msiGicId == TEST_GIC_PHANDLE && g_msiCount == TEST_GIC_INTERRUPT_COUNT);
    assert(g_l2Calls == 1 && g_l2GicId == TEST_GIC_PHANDLE && g_l2Count == TEST_GIC_INTERRUPT_COUNT);

    // MIP initialization error stops board interrupt setup.
    __ResetBoardInterruptCounts();
    g_mipStatus = OS_EOOM;
    assert(Arm64BoardInterruptInitialize(TEST_GIC_PHANDLE, TEST_GIC_INTERRUPT_COUNT) == OS_EOOM);
    assert(g_mipCalls == 1 && g_msiCalls == 0 && g_l2Calls == 0);

    // BCM2711 MSI initialization error stops board interrupt setup.
    __ResetBoardInterruptCounts();
    g_msiStatus = OS_EBUSY;
    assert(Arm64BoardInterruptInitialize(TEST_GIC_PHANDLE, TEST_GIC_INTERRUPT_COUNT) == OS_EBUSY);
    assert(g_mipCalls == 1 && g_msiCalls == 1 && g_l2Calls == 0);

    puts("Raspberry Pi board: pool report after console, GicId published, and forwarded to board controllers");
    return 0;
}
