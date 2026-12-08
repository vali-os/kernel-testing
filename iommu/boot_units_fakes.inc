/**
 * Copyright, Philip Meulengracht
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
 */

// Fakes for what the shared boot unit list (kernel/memory/dma/iommu/
// boot-units.c) calls when it starts units: the shared start state, the
// fault worker start and ThreadCreate. Included by the shared list test and
// by the Arm SMMU units test, before the production sources. The fake thread
// is not run at once. A case calls __RunStartThread when it wants the
// iommu-start thread to run.
//
// The fakes check the order of the start. Begin comes before the thread is
// created. On the thread, Finish comes after every unit record is written,
// and the fault worker is started after Finish and only when a unit started.

#include <assert.h>
#include <stdbool.h>
#include <string.h>

// Keep the threading header out and give the list the three names it uses.
#define __THREADING_H__
typedef void (*ThreadEntry_t)(void*);
#define THREADING_KERNELMODE 0x00000000U
oserr_t ThreadCreate(const char* name, ThreadEntry_t entry, void* arguments, unsigned int flags,
                     uuid_t memorySpaceHandle, size_t kernelMaxStackSize, size_t userMaxStackSize,
                     uuid_t* handle);

#include "../../kernel/memory/dma/iommu-faults.h"
#include "../../kernel/memory/dma/iommu-start.h"
#include "../../kernel/memory/dma/iommu/boot-units.h"

static int           g_beginCalls;
static oserr_t       g_beginResult;
static int           g_finishCalls;
static oserr_t       g_finishResult;
static int           g_workerCalls;
static oserr_t       g_workerResult;
static int           g_threadCalls;
static oserr_t       g_threadResult;
static ThreadEntry_t g_threadEntry;
static bool          g_threadRunning;

// Tells whether a unit in the list is in state. Reads the list through its
// public call, so the check does not depend on how the list keeps its records.
static bool
__FakeAnyUnitIn(
    _In_ enum DMAIOMMUBootUnitState state)
{
    enum DMAIOMMUBootUnitState unitState;

    for (uint32_t i = 0; i < DMA_IOMMU_MAX_UNITS; i++) {
        if (DMAIOMMUBootUnitsGetState(i, &unitState) == OS_EOK && unitState == state) {
            return true;
        }
    }
    return false;
}

oserr_t
DMAIOMMUStartBegin(void)
{
    // Start must begin before the thread that finishes it exists.
    assert(g_threadCalls == 0);
    g_beginCalls++;
    return g_beginResult;
}

oserr_t
DMAIOMMUStartFinish(void)
{
    // On the start thread, Finish comes after every waiting unit was handled.
    if (g_threadRunning) {
        assert(!__FakeAnyUnitIn(DMAIOMMUBootUnitWaiting));
    }
    g_finishCalls++;
    return g_finishResult;
}

oserr_t
DMAIOMMUFaultWorkerStart(void)
{
    assert(g_threadRunning && g_finishCalls == 1);
    assert(__FakeAnyUnitIn(DMAIOMMUBootUnitStarted));
    g_workerCalls++;
    return g_workerResult;
}

oserr_t
ThreadCreate(
    _In_ const char*   name,
    _In_ ThreadEntry_t entry,
    _In_ void*         arguments,
    _In_ unsigned int  flags,
    _In_ uuid_t        memorySpaceHandle,
    _In_ size_t        kernelMaxStackSize,
    _In_ size_t        userMaxStackSize,
    _In_ uuid_t*       handle)
{
    assert(strcmp(name, "iommu-start") == 0);
    assert(entry != NULL && arguments == NULL && handle != NULL);
    assert(flags == THREADING_KERNELMODE && memorySpaceHandle == UUID_INVALID);
    assert(kernelMaxStackSize == 0 && userMaxStackSize == 0);
    assert(g_beginCalls == 1);
    g_threadCalls++;
    if (g_threadResult != OS_EOK) {
        return g_threadResult;
    }
    g_threadEntry = entry;
    *handle = 42;
    return OS_EOK;
}

// Runs the captured iommu-start thread to its end.
static void
__RunStartThread(void)
{
    assert(g_threadEntry != NULL);
    g_threadRunning = true;
    g_threadEntry(NULL);
    g_threadRunning = false;
}

// Puts every fake back to its first state. Each fake call then succeeds.
static void
__ResetStartFakes(void)
{
    g_beginCalls = 0;
    g_beginResult = OS_EOK;
    g_finishCalls = 0;
    g_finishResult = OS_EOK;
    g_workerCalls = 0;
    g_workerResult = OS_EOK;
    g_threadCalls = 0;
    g_threadResult = OS_EOK;
    g_threadEntry = NULL;
    g_threadRunning = false;
}
