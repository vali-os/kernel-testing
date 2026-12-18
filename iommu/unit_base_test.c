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
 *
 * IOMMU Unit Lifecycle Tests
 * Checks the shared unit lifecycle (unit-base.c) with the real generic DMA
 * unit (dma/unit.c) and the real table memory pool. A test backend supplies
 * the start, poll and teardown steps and a fake register mapping. The mutex
 * mock records whether the unit lock is held, so each step can check that it
 * runs under the lock.
 */

#include <dma/iommu/unit-base.h>
#include <assert.h>
#include <log.h>
#include <machine.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __PAGE  4096U
#define __POOL  (4U * 1024U * 1024U)
#define __ARENA (2U * 1024U * 1024U)

// Register window of the test unit, and the address the fake mapping returns.
#define __REGISTER_BASE    0x9000000ULL
#define __REGISTER_LENGTH  0x20000ULL
#define __MAPPED_REGISTERS ((uintptr_t)0xFFFF800012340000ULL)

struct __Mapping {
    paddr_t Physical;
    void*   Address;
    size_t  Length;
};

// The test backend's unit record. Control stands for the tables and queues a
// real backend carves from the pool when it starts.
typedef struct __TestUnit {
    DMAIOMMUUnitBase_t    Base;
    DMAIOMMUMemoryBlock_t Control;
} __TestUnit_t;

static SystemMachine_t  g_machine;
static struct __Mapping g_mapping;
static void*            g_poolStorage;
static size_t           g_poolPages;
static size_t           g_heapCount;

// Mutex mock. Only one mutex can be held at a time in this test.
static Mutex_t*     g_lockedMutex;
static unsigned int g_mutexCount;

// Fake register mapping.
static unsigned int g_mapCalls;
static uint64_t     g_mapBase;
static uint64_t     g_mapLength;
static uintptr_t    g_mapResult;

// What the backend steps saw and what they return.
static __TestUnit_t g_unit;
static unsigned int g_startCalls;
static unsigned int g_pollCalls;
static unsigned int g_teardownCalls;
static oserr_t      g_startStatus;
static oserr_t      g_pollStatus;
static oserr_t      g_teardownStatus;
static bool         g_startAgain;
static oserr_t      g_nestedStartStatus;

SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_machine.SystemSpace; }
size_t GetMemorySpacePageSize(void) { return __PAGE; }

void SpinlockConstruct(Spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void SpinlockAcquireIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 1) == 0); }
void SpinlockReleaseIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 0) == 1); }

void* kmalloc(size_t size)
{
    void* result = malloc(size);

    assert(result != NULL);
    g_heapCount++;
    return result;
}

void kfree(void* pointer)
{
    if (pointer != NULL) {
        assert(g_heapCount != 0);
        g_heapCount--;
        free(pointer);
    }
}

void* dsalloc(size_t length) { return kmalloc(length); }
void dsfree(void* data) { kfree(data); }

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    (void)level;
    (void)format;
}

void MutexConstruct(Mutex_t* mutex, unsigned int flags)
{
    (void)flags;
    memset(mutex, 0, sizeof(*mutex));
    g_mutexCount++;
}

void MutexDestruct(Mutex_t* mutex)
{
    assert(g_lockedMutex != mutex && g_mutexCount != 0);
    g_mutexCount--;
}

void MutexLock(Mutex_t* mutex)
{
    assert(g_lockedMutex == NULL);
    g_lockedMutex = mutex;
}

void MutexUnlock(Mutex_t* mutex)
{
    assert(g_lockedMutex == mutex);
    g_lockedMutex = NULL;
}

oserr_t
MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* output)
{
    assert(space == &g_machine.SystemSpace && g_mapping.Address == NULL);
    g_mapping.Address = aligned_alloc(__PAGE, options->Length);
    assert(g_mapping.Address != NULL);
    g_mapping.Physical = options->PhysicalStart;
    g_mapping.Length = options->Length;
    memset(g_mapping.Address, 0xa5, options->Length);
    *output = (vaddr_t)g_mapping.Address;
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    assert(space == &g_machine.SystemSpace);
    assert((vaddr_t)g_mapping.Address == address && g_mapping.Length == length);
    free(g_mapping.Address);
    memset(&g_mapping, 0, sizeof(g_mapping));
    return OS_EOK;
}

oserr_t __real_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation);
oserr_t
__wrap_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation)
{
    return __real_SystemMemoryReleaseAllocation(allocation);
}

// The generic unit refuses a backend without all ten callbacks. The lifecycle
// never calls them, so each one only fails the test.
static oserr_t __CreateSpace(void* unit, void** spaceOut) { (void)unit; (void)spaceOut; assert(!"unused"); return OS_EUNKNOWN; }
static void __DestroySpace(void* unit, void* space) { (void)unit; (void)space; assert(!"unused"); }
static oserr_t __PrepareMapping(void* space, const DMAIOMMUMappingConfig_t* config, void** mappingOut)
{
    (void)space; (void)config; (void)mappingOut; assert(!"unused"); return OS_EUNKNOWN;
}
static oserr_t __InstallMapping(void* space, void* mapping, uint64_t timeout) { (void)space; (void)mapping; (void)timeout; assert(!"unused"); return OS_EUNKNOWN; }
static oserr_t __RemoveMapping(void* space, void* mapping, uint64_t timeout) { (void)space; (void)mapping; (void)timeout; assert(!"unused"); return OS_EUNKNOWN; }
static void __DestroyMapping(void* space, void* mapping) { (void)space; (void)mapping; assert(!"unused"); }
static oserr_t __PrepareHardwareIDs(void* space, const uint32_t* ids, uint32_t count, void** connectionOut)
{
    (void)space; (void)ids; (void)count; (void)connectionOut; assert(!"unused"); return OS_EUNKNOWN;
}
static oserr_t __ConnectHardwareIDs(void* space, void* connection, uint64_t timeout) { (void)space; (void)connection; (void)timeout; assert(!"unused"); return OS_EUNKNOWN; }
static oserr_t __DisconnectHardwareIDs(void* space, void* connection, uint64_t timeout) { (void)space; (void)connection; (void)timeout; assert(!"unused"); return OS_EUNKNOWN; }
static void __DestroyHardwareIDs(void* space, void* connection) { (void)space; (void)connection; assert(!"unused"); }

static const DMAIOMMUBackendOps_t g_ops = {
    __CreateSpace, __DestroySpace, __PrepareMapping, __InstallMapping, __RemoveMapping,
    __DestroyMapping, __PrepareHardwareIDs, __ConnectHardwareIDs, __DisconnectHardwareIDs,
    __DestroyHardwareIDs
};

static uintptr_t
__MapRegisters(uint64_t registerBase, uint64_t registerLength)
{
    assert(g_lockedMutex == NULL);
    g_mapCalls++;
    g_mapBase = registerBase;
    g_mapLength = registerLength;
    return g_mapResult;
}

static enum DMAIOMMUUnitBaseState
__State(void)
{
    return atomic_load(&g_unit.Base.State);
}

// Start step. Runs under the unit lock while State is Starting. It takes the
// control memory from the pool, as a real backend does, and can try a second
// start from inside the first one.
static oserr_t
__Start(void* unit)
{
    assert(unit == &g_unit);
    assert(g_lockedMutex != NULL && __State() == DMAIOMMUUnitBaseStarting);
    g_startCalls++;
    if (g_startAgain) {
        g_startAgain = false;
        g_nestedStartStatus = DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit);
    }
    assert(DMAIOMMUMemoryAllocate(&g_unit.Base.Memory, __PAGE, __PAGE, &g_unit.Control) == OS_EOK);
    return g_startStatus;
}

static oserr_t
__Poll(
    _In_  void*            unit,
    _Out_ DMAIOMMUFault_t* faults,
    _In_  uint32_t         capacity,
    _Out_ uint32_t*        countOut)
{
    assert(unit == &g_unit && g_lockedMutex != NULL);
    assert(faults != NULL && capacity > 0 && countOut != NULL);
    g_pollCalls++;
    *countOut = 1;
    faults[0].Kind = DMAIOMMUFaultNoMapping;
    return g_pollStatus;
}

// Teardown step. Runs under the unit lock once State is Closing. It returns
// the control memory and destroys the pool, as a real backend does.
static oserr_t
__Teardown(void* unit)
{
    assert(unit == &g_unit);
    assert(g_lockedMutex != NULL && __State() == DMAIOMMUUnitBaseClosing);
    g_teardownCalls++;
    if (g_teardownStatus != OS_EOK) {
        return g_teardownStatus;
    }
    if (g_unit.Control.Length != 0) {
        assert(DMAIOMMUMemoryFree(&g_unit.Base.Memory, &g_unit.Control) == OS_EOK);
    }
    assert(DMAIOMMUMemoryDestroy(&g_unit.Base.Memory) == OS_EOK);
    return OS_EOK;
}

// Builds a fresh pool and a probed unit whose registers map at
// __MAPPED_REGISTERS.
static void
__Begin(void)
{
    DMAIOMMUUnitConfig_t config = { .Granularity = __PAGE, .AddressLimit = 0xFFFFFFFFFFFFULL,
        .PhysicalLimit = 0xFFFFFFFFFFFFULL, .CompletionTimeoutNs = 100000000ULL };
    size_t               bytes = MemoryStackCalculateSize(__POOL / __PAGE);

    memset(&g_machine, 0, sizeof(g_machine));
    memset(&g_mapping, 0, sizeof(g_mapping));
    memset(&g_unit, 0, sizeof(g_unit));
    g_heapCount = 0;
    g_mutexCount = 0;
    g_lockedMutex = NULL;
    g_mapCalls = 0;
    g_mapResult = __MAPPED_REGISTERS;
    g_startCalls = 0;
    g_pollCalls = 0;
    g_teardownCalls = 0;
    g_startStatus = OS_EOK;
    g_pollStatus = OS_EOK;
    g_teardownStatus = OS_EOK;
    g_startAgain = false;
    g_nestedStartStatus = OS_EUNKNOWN;

    g_poolPages = __POOL / __PAGE;
    g_poolStorage = malloc(bytes);
    assert(g_poolStorage != NULL);
    SystemMemoryConstruct(&g_machine.PhysicalMemory, 0x40000000ULL, __POOL, __PAGE, 0);
    assert(SystemMemoryInitializeDeviceRegion(&g_machine.PhysicalMemory,
        0x40000000ULL, __POOL, false, g_poolStorage, bytes) == OS_EOK);

    assert(DMAIOMMUUnitBaseInitialize(&g_unit.Base, __REGISTER_BASE, __REGISTER_LENGTH,
        __MapRegisters) == OS_EOK);
    assert(g_mapCalls == 1 && g_mapBase == __REGISTER_BASE && g_mapLength == __REGISTER_LENGTH);
    assert(g_unit.Base.RegisterBase == __REGISTER_BASE && g_unit.Base.RegisterLength == __REGISTER_LENGTH);
    assert(g_unit.Base.Registers == __MAPPED_REGISTERS);
    assert(__State() == DMAIOMMUUnitBaseProbed && !DMAIOMMUUnitBaseIsReady(&g_unit.Base));
    assert(g_unit.Base.Spaces.count == 0 && !DMAIOMMUUnitBaseIsUnreliable(&g_unit.Base));

    assert(DMAIOMMUMemoryInitialize(&g_unit.Base.Memory, __ARENA, 0xFFFFFFFFFFFFULL) == OS_EOK);
    assert(DMAIOMMUUnitCreate(&config, &g_ops, &g_unit, &g_unit.Base.Backend) == OS_EOK);
    assert(g_mutexCount == 1);
}

// The unit was destroyed: the generic unit, its mutex, the pool and every
// heap record are gone, and all pool pages are back.
static void
__EndDestroyed(void)
{
    assert(g_unit.Base.Backend == NULL && g_mutexCount == 0 && g_lockedMutex == NULL);
    assert(g_unit.Base.Memory.State == DMAIOMMUMemoryEmpty && g_mapping.Address == NULL);
    assert(MemoryStackFreeBlockCount(&g_machine.PhysicalMemory.DeviceMemory.Stack) == g_poolPages);
    assert(g_heapCount == 0);
    free(g_poolStorage);
}

// The unit stays pinned. The test lets go of its memory without returning it,
// which is what a pinned unit means for the kernel.
static void
__EndPinned(void)
{
    assert(g_unit.Base.Backend != NULL && g_lockedMutex == NULL);
    assert(g_unit.Base.Memory.Mapping != 0 && g_mapping.Address != NULL);
    assert(MemoryStackFreeBlockCount(&g_machine.PhysicalMemory.DeviceMemory.Stack) != g_poolPages);
    free(g_mapping.Address);
    free(g_poolStorage);
}

static void
__TestMappingFails(void)
{
    DMAIOMMUUnitBase_t base;

    memset(&base, 0, sizeof(base));
    g_mapCalls = 0;
    g_mapResult = 0;
    assert(DMAIOMMUUnitBaseInitialize(&base, __REGISTER_BASE, __REGISTER_LENGTH, __MapRegisters) == OS_EOOM);
    assert(g_mapCalls == 1 && g_mapBase == __REGISTER_BASE && g_mapLength == __REGISTER_LENGTH);
    assert(base.Registers == 0 && base.RegisterBase == __REGISTER_BASE);
    assert(atomic_load(&base.State) == DMAIOMMUUnitBaseProbed && !DMAIOMMUUnitBaseIsReady(&base));
    puts("IOMMU unit lifecycle: a failed register mapping passed");
}

// One start wins. A start from inside the running start is refused, and a
// start after the unit is ready reports the unit's health without running
// the start step again.
static void
__TestStartSucceeds(void)
{
    __Begin();
    g_startAgain = true;
    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_EOK);
    assert(g_startCalls == 1 && g_nestedStartStatus == OS_EBUSY);
    assert(__State() == DMAIOMMUUnitBaseReady && DMAIOMMUUnitBaseIsReady(&g_unit.Base));
    assert(g_lockedMutex == NULL);

    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_EOK);
    assert(g_startCalls == 1 && __State() == DMAIOMMUUnitBaseReady);

    // A later failure of the generic unit shows in the next start call.
    DMAIOMMUUnitFail(g_unit.Base.Backend, OS_EDEVFAULT);
    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_ECANCELLED);
    assert(g_startCalls == 1 && __State() == DMAIOMMUUnitBaseReady && !DMAIOMMUUnitBaseIsUnreliable(&g_unit.Base));

    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_EOK);
    assert(g_teardownCalls == 1);
    __EndDestroyed();
    puts("IOMMU unit lifecycle: start, a start during the start and a start after it passed");
}

// A failed start leaves the unit in StartFailed for good. No later start
// runs the step again.
static void
__TestStartFails(void)
{
    __Begin();
    g_startStatus = OS_ETIMEOUT;
    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_ETIMEOUT);
    assert(g_startCalls == 1 && __State() == DMAIOMMUUnitBaseStartFailed);
    assert(!DMAIOMMUUnitBaseIsReady(&g_unit.Base) && g_lockedMutex == NULL);

    g_startStatus = OS_EOK;
    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_ECANCELLED);
    assert(g_startCalls == 1 && __State() == DMAIOMMUUnitBaseStartFailed);

    // A failed start can still be destroyed.
    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_EOK);
    assert(g_teardownCalls == 1);
    __EndDestroyed();
    puts("IOMMU unit lifecycle: a failed start passed");
}

static void
__ExpectPoll(enum DMAIOMMUUnitBaseState state, oserr_t pollStatus, oserr_t expected, bool runsPoll)
{
    DMAIOMMUFault_t faults[2];
    uint32_t        count = 99;
    unsigned int    calls = g_pollCalls;

    atomic_store(&g_unit.Base.State, state);
    g_pollStatus = pollStatus;
    assert(DMAIOMMUUnitBasePoll(&g_unit.Base, __Poll, &g_unit, faults, 2, &count) == expected);
    assert(g_pollCalls == calls + (runsPoll ? 1U : 0U));
    assert(count == (runsPoll ? 1U : 0U));
    assert(g_lockedMutex == NULL && __State() == state);
}

// Poll validates its arguments and stays out while the unit is probed, starting
// or closing. After a failed start it still runs, but a clean result reads as busy.
static void
__TestPoll(void)
{
    DMAIOMMUFault_t faults[2];
    uint32_t        count;

    __Begin();
    count = 7;
    assert(DMAIOMMUUnitBasePoll(NULL, __Poll, &g_unit, faults, 2, &count) == OS_EINVALPARAMS && count == 0);
    count = 7;
    assert(DMAIOMMUUnitBasePoll(&g_unit.Base, NULL, &g_unit, faults, 2, &count) == OS_EINVALPARAMS && count == 0);
    count = 7;
    assert(DMAIOMMUUnitBasePoll(&g_unit.Base, __Poll, &g_unit, NULL, 2, &count) == OS_EINVALPARAMS && count == 0);
    count = 7;
    assert(DMAIOMMUUnitBasePoll(&g_unit.Base, __Poll, &g_unit, faults, 0, &count) == OS_EINVALPARAMS && count == 0);
    assert(DMAIOMMUUnitBasePoll(&g_unit.Base, __Poll, &g_unit, faults, 2, NULL) == OS_EINVALPARAMS);
    assert(g_pollCalls == 0);

    __ExpectPoll(DMAIOMMUUnitBaseProbed, OS_EOK, OS_EBUSY, false);
    __ExpectPoll(DMAIOMMUUnitBaseStarting, OS_EOK, OS_EBUSY, false);
    __ExpectPoll(DMAIOMMUUnitBaseClosing, OS_EOK, OS_EBUSY, false);
    __ExpectPoll(DMAIOMMUUnitBaseReady, OS_EOK, OS_EOK, true);
    __ExpectPoll(DMAIOMMUUnitBaseReady, OS_EDEVFAULT, OS_EDEVFAULT, true);
    __ExpectPoll(DMAIOMMUUnitBaseStartFailed, OS_EOK, OS_EBUSY, true);
    __ExpectPoll(DMAIOMMUUnitBaseStartFailed, OS_EDEVFAULT, OS_EDEVFAULT, true);

    atomic_store(&g_unit.Base.State, DMAIOMMUUnitBaseProbed);
    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_EOK);
    __EndDestroyed();
    puts("IOMMU unit lifecycle: poll in every state passed");
}

// Destroy is refused while a start runs or address spaces are open. A unit
// that was never started is destroyed without a start. A teardown that fails
// leaves the unit closing, so it can be retried and polls stay out.
static void
__TestDestroy(void)
{
    element_t space;

    // Never started.
    __Begin();
    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_EOK);
    assert(g_teardownCalls == 1 && g_startCalls == 0);
    __EndDestroyed();

    // A start is running.
    __Begin();
    atomic_store(&g_unit.Base.State, DMAIOMMUUnitBaseStarting);
    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_EBUSY);
    assert(g_teardownCalls == 0 && __State() == DMAIOMMUUnitBaseStarting && g_lockedMutex == NULL);
    atomic_store(&g_unit.Base.State, DMAIOMMUUnitBaseProbed);

    // Started, with an address space still open.
    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_EOK);
    memset(&space, 0, sizeof(space));
    list_append(&g_unit.Base.Spaces, &space);
    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_EBUSY);
    assert(g_teardownCalls == 0 && __State() == DMAIOMMUUnitBaseReady && g_lockedMutex == NULL);
    assert(g_unit.Base.Backend != NULL);
    list_remove(&g_unit.Base.Spaces, &space);

    // The teardown step fails once. The unit is closing and keeps its generic
    // unit, then the retry succeeds.
    {
        DMAIOMMUFault_t faults[1];
        uint32_t        count = 5;

        g_teardownStatus = OS_ETIMEOUT;
        assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_ETIMEOUT);
        assert(g_teardownCalls == 1 && __State() == DMAIOMMUUnitBaseClosing && g_lockedMutex == NULL);
        assert(g_unit.Base.Backend != NULL && !DMAIOMMUUnitBaseIsReady(&g_unit.Base));
        assert(DMAIOMMUUnitBasePoll(&g_unit.Base, __Poll, &g_unit, faults, 1, &count) == OS_EBUSY &&
               count == 0 && g_pollCalls == 0);
        assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_EBUSY && g_startCalls == 1);
    }
    g_teardownStatus = OS_EOK;
    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_EOK);
    assert(g_teardownCalls == 2);
    __EndDestroyed();
    puts("IOMMU unit lifecycle: destroy in every state and with open spaces passed");
}

// After the failure latch the memory stays pinned: destroy never runs the
// teardown step and the control memory stays allocated.
static void
__TestFailureLatchPins(void)
{
    __Begin();
    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_EOK);
    assert(DMAIOMMUUnitBaseFail(&g_unit.Base, OS_EDEVFAULT) == OS_EDEVFAULT);
    assert(DMAIOMMUUnitBaseIsUnreliable(&g_unit.Base));
    assert(DMAIOMMUUnitCheck(g_unit.Base.Backend) == OS_ECANCELLED);

    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_ECANCELLED);
    assert(g_teardownCalls == 0 && __State() == DMAIOMMUUnitBaseClosing && g_lockedMutex == NULL);
    assert(g_unit.Base.Memory.State == DMAIOMMUMemoryReady && g_unit.Base.Memory.BlockCount == 1);
    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_ECANCELLED);
    assert(g_teardownCalls == 0);
    __EndPinned();
    puts("IOMMU unit lifecycle: the failure latch pins the memory passed");
}

// A pool that latched Failed pins the memory too, even when the unit itself
// was never marked unreliable.
static void
__TestFailedPoolPins(void)
{
    DMAIOMMUMemoryBlock_t block;

    __Begin();
    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_EOK);

    // Break the pool's block count, so the next free latches the pool Failed.
    assert(DMAIOMMUMemoryAllocate(&g_unit.Base.Memory, __PAGE, __PAGE, &block) == OS_EOK);
    g_unit.Base.Memory.BlockCount = 0;
    assert(DMAIOMMUMemoryFree(&g_unit.Base.Memory, &block) == OS_EUNKNOWN);
    assert(g_unit.Base.Memory.State == DMAIOMMUMemoryFailed && !DMAIOMMUUnitBaseIsUnreliable(&g_unit.Base));

    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_ECANCELLED);
    assert(g_teardownCalls == 0 && __State() == DMAIOMMUUnitBaseClosing && g_lockedMutex == NULL);
    __EndPinned();
    puts("IOMMU unit lifecycle: a failed pool pins the memory passed");
}

// The page table builder reports a failure through its Fail hook with the
// unit base as context. The adapter must latch the unit like
// DMAIOMMUUnitBaseFail.
static void
__TestPageTableFail(void)
{
    void (*fail)(void*, oserr_t) = DMAIOMMUUnitBasePageTableFail;

    __Begin();
    assert(DMAIOMMUUnitBaseStart(&g_unit.Base, __Start, &g_unit) == OS_EOK);
    fail(&g_unit.Base, OS_EUNKNOWN);
    assert(DMAIOMMUUnitBaseIsUnreliable(&g_unit.Base));
    assert(DMAIOMMUUnitCheck(g_unit.Base.Backend) == OS_ECANCELLED);
    assert(DMAIOMMUUnitBaseDestroy(&g_unit.Base, __Teardown, &g_unit) == OS_ECANCELLED);
    assert(g_teardownCalls == 0);
    __EndPinned();
    puts("IOMMU unit lifecycle: the page table fail hook passed");
}

int main(void)
{
    __TestMappingFails();
    __TestStartSucceeds();
    __TestStartFails();
    __TestPoll();
    __TestDestroy();
    __TestFailureLatchPins();
    __TestFailedPoolPins();
    __TestPageTableFail();
    puts("IOMMU unit lifecycle: all cases passed");
    return 0;
}
