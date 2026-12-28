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
 * Standalone host fixture of the VT-d tests, with the real generic DMA unit,
 * SystemMemory and MemoryStack. It supplies the kernel calls the backend
 * makes (heap, log, mutex, timer, register mapping, cache flush, CPU
 * features, memory mapping), the memory boundaries of model.h and the helpers
 * of the space and device tests. Register behaviour lives in register_model.c.
 *
 * Fixture memory: the pool mapping is the CPU's view. A second buffer of the
 * same size holds the unit's view of table memory for units whose walks are
 * not coherent. It starts with the same filler bytes as the CPU's view and
 * changes only where X86CacheFlushRange copies a range into it.
 */

#include "model.h"
#include <component/timer.h>
#include <debug.h>
#include <machine.h>
#include <memoryspace.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

// The cache line size the fixture's flush works with.
#define __CACHE_LINE 64U

// Filler bytes of freshly mapped memory, so a table the unit reads before it
// was written or flushed is not zero.
#define __FILLER 0xA5

int    g_failHeapAfter;
bool   g_noHeap;
bool   g_failMap;
bool   g_failUnmap;
bool   g_failRelease;
bool   g_failRegisters;
bool   g_noCacheFlush;
size_t g_heapCount;
size_t g_unmaps;
size_t g_releases;
size_t g_cacheFlushes;
char   g_lastError[512];
char   g_firstError[512];
size_t g_debugLines;
char   g_lastDebug[512];
size_t g_warnings;
char   g_lastWarning[512];

static SystemMachine_t g_machine;
static void*           g_stack;
static void*           g_mapping;
static uint8_t*        g_unitView;
static paddr_t         g_mappingPhysical;
static size_t          g_mappingLength;
static Mutex_t*        g_unitMutex;
static Mutex_t*        g_lockedMutex;
static Spinlock_t*     g_lockedSpin;
static unsigned int    g_mutexCount;

SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_machine.SystemSpace; }
size_t GetMemorySpacePageSize(void) { return 4096; }

void* kmalloc(size_t length)
{
    void* data;

    assert(!g_noHeap);
    if (g_failHeapAfter == 0) return NULL;
    if (g_failHeapAfter > 0) g_failHeapAfter--;
    data = malloc(length);
    assert(data != NULL);
    g_heapCount++;
    return data;
}

void kfree(void* data)
{
    if (data == NULL) return;
    assert(g_heapCount != 0);
    g_heapCount--;
    free(data);
}

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;
    int     length;

    if (level == OSSYSLOGLEVEL_DEBUG) {
        va_start(arguments, format);
        length = vsnprintf(g_lastDebug, sizeof(g_lastDebug), format, arguments);
        va_end(arguments);
        assert(length >= 0 && (size_t)length < sizeof(g_lastDebug));
        g_debugLines++;
        return;
    }
    if (level == OSSYSLOGLEVEL_WARNING) {
        va_start(arguments, format);
        length = vsnprintf(g_lastWarning, sizeof(g_lastWarning), format, arguments);
        va_end(arguments);
        assert(length >= 0 && (size_t)length < sizeof(g_lastWarning));
        g_warnings++;
        return;
    }
    if (level != OSSYSLOGLEVEL_ERROR) return;
    va_start(arguments, format);
    length = vsnprintf(g_lastError, sizeof(g_lastError), format, arguments);
    va_end(arguments);
    assert(length >= 0 && (size_t)length < sizeof(g_lastError));
    // Keep the first error too. A failure path logs its cause, and the
    // generic unit may log again after it.
    if (g_firstError[0] == '\0') memcpy(g_firstError, g_lastError, sizeof(g_firstError));
}

void MutexConstruct(Mutex_t* mutex, unsigned int flags)
{
    assert(flags == MUTEX_FLAG_PLAIN);
    assert(pthread_mutex_init(&mutex->Native, NULL) == 0);
    // The first mutex is the unit's. Holding another one never satisfies a
    // register access.
    if (g_mutexCount == 0) g_unitMutex = mutex;
    g_mutexCount++;
}

void MutexDestruct(Mutex_t* mutex)
{
    assert(g_lockedMutex == NULL && g_mutexCount != 0);
    if (mutex == g_unitMutex) {
        assert(g_mutexCount == 1);
        g_unitMutex = NULL;
    }
    assert(pthread_mutex_destroy(&mutex->Native) == 0);
    g_mutexCount--;
}

void MutexLock(Mutex_t* mutex)
{
    assert(g_lockedMutex == NULL && g_lockedSpin == NULL);
    assert(pthread_mutex_lock(&mutex->Native) == 0);
    g_lockedMutex = mutex;
}

void MutexUnlock(Mutex_t* mutex)
{
    assert(g_lockedMutex == mutex && g_lockedSpin == NULL);
    g_lockedMutex = NULL;
    assert(pthread_mutex_unlock(&mutex->Native) == 0);
}

void
VTDTestAssertUnitLocked(
    _In_ uintptr_t registers)
{
    assert(registers == (uintptr_t)&g_vtdModel);
    assert(g_unitMutex != NULL && g_lockedMutex == g_unitMutex);
}

void SpinlockConstruct(Spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void SpinlockAcquireIrq(Spinlock_t* lock)
{
    assert(g_lockedSpin == NULL && atomic_exchange(&lock->Current, 1) == 0);
    g_lockedSpin = lock;
}
void SpinlockReleaseIrq(Spinlock_t* lock)
{
    assert(g_lockedSpin == lock && atomic_exchange(&lock->Current, 0) == 1);
    g_lockedSpin = NULL;
}

void SystemTimerGetClockFrequency(UInteger64_t* frequency)
{
    frequency->QuadPart = g_vtdModel.Clock ? 1000000000ULL : 0;
}

void SystemTimerGetTimestamp(tick_t* tick)
{
    g_vtdModel.Now += g_vtdModel.TimeStep;
    *tick = (tick_t)g_vtdModel.Now;
}

uintptr_t X86MapDevice(uint64_t physical, uint64_t length)
{
    assert(physical == VTD_MODEL_REGISTER_BASE && length == VTD_MODEL_REGISTER_LENGTH);
    return g_failRegisters ? 0 : (uintptr_t)&g_vtdModel;
}

// Copies the cache lines the range touches into the unit's view, as clflush
// writes them back to memory. Only pool memory is ever flushed.
void X86CacheFlushRange(const void* address, size_t length)
{
    uintptr_t start;
    uintptr_t end;
    size_t    offset;

    assert(g_lockedMutex != NULL && g_mapping != NULL && length != 0);
    start = (uintptr_t)address & ~(uintptr_t)(__CACHE_LINE - 1U);
    end = ((uintptr_t)address + length + __CACHE_LINE - 1U) & ~(uintptr_t)(__CACHE_LINE - 1U);
    assert(start >= (uintptr_t)g_mapping && end <= (uintptr_t)g_mapping + g_mappingLength);
    offset = start - (uintptr_t)g_mapping;
    memcpy(g_unitView + offset, (uint8_t*)g_mapping + offset, end - start);
    g_cacheFlushes++;
    VTDModelWatch();
}

oserr_t CpuHasFeatures(unsigned int ecx, unsigned int edx)
{
    // clflush (EDX bit 19) and SSE2 for mfence (EDX bit 26).
    assert(ecx == 0 && edx == ((1U << 19) | (1U << 26)));
    return g_noCacheFlush ? OS_ENOTSUPPORTED : OS_EOK;
}

oserr_t MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* output)
{
    unsigned int expected = MAPPING_COMMIT | MAPPING_PERSISTENT;

    assert(g_lockedMutex != NULL && g_mapping == NULL && space == &g_machine.SystemSpace);
    if (!g_machine.PhysicalMemory.DeviceMemory.Cached) expected |= MAPPING_NOCACHE;
    assert(options->Flags == expected);
    assert(options->PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL));
    if (g_failMap) return OS_EOOM;
    // The pool is the only memory the model maps. A slow mapping stands for a
    // slow pool allocation.
    g_vtdModel.Now += g_vtdModel.AllocationDelayNs;
    g_mapping = aligned_alloc(4096, options->Length);
    g_unitView = malloc(options->Length);
    assert(g_mapping != NULL && g_unitView != NULL);
    memset(g_mapping, __FILLER, options->Length);
    memset(g_unitView, __FILLER, options->Length);
    g_mappingPhysical = options->PhysicalStart;
    g_mappingLength = options->Length;
    *output = (vaddr_t)g_mapping;
    return OS_EOK;
}

oserr_t MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    assert(g_lockedMutex != NULL && space == &g_machine.SystemSpace);
    assert(g_mapping != NULL && address == (vaddr_t)g_mapping && length == g_mappingLength);
    // The pool may only go away while the unit neither translates nor reads
    // its queue, and no global command is still on its way.
    assert((g_vtdModel.Registers[0x1C / 4] & 0x84000000U) == 0 && !g_vtdModel.CommandPending);
    g_unmaps++;
    if (g_failUnmap) return OS_ETIMEOUT;
    free(g_mapping);
    free(g_unitView);
    g_mapping = NULL;
    g_unitView = NULL;
    return OS_EOK;
}

oserr_t __real_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation);
oserr_t __wrap_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation)
{
    if (allocation->Owner != NULL) {
        assert(g_mapping == NULL);
        g_releases++;
        if (g_failRelease) return OS_EBUSY;
    }
    return __real_SystemMemoryReleaseAllocation(allocation);
}

void*
VTDTestPhysical(
    _In_ uint64_t physicalAddress,
    _In_ size_t   length)
{
    assert(g_mapping != NULL && physicalAddress >= g_mappingPhysical);
    assert(physicalAddress - g_mappingPhysical <= g_mappingLength);
    assert(length <= g_mappingLength - (physicalAddress - g_mappingPhysical));
    return (uint8_t*)g_mapping + (physicalAddress - g_mappingPhysical);
}

const void*
VTDTestTableView(
    _In_ uint64_t physicalAddress,
    _In_ size_t   length)
{
    uint8_t* cpuView = VTDTestPhysical(physicalAddress, length);

    // Extended capability bit 0: the unit reads tables through the caches.
    if ((VTDModelGet64(0x10) & 1U) != 0) {
        return cpuView;
    }
    return g_unitView + (cpuView - (uint8_t*)g_mapping);
}

void VTDModelBegin(bool cached)
{
    size_t bytes = MemoryStackCalculateSize(VTD_MODEL_POOL_SIZE / 4096);

    assert(g_heapCount == 0 && g_mutexCount == 0 && g_mapping == NULL);
    memset(&g_machine, 0, sizeof(g_machine));
    VTDModelReset();
    g_failHeapAfter = -1;
    g_noHeap = g_failMap = g_failUnmap = g_failRelease = g_failRegisters = g_noCacheFlush = false;
    g_unmaps = g_releases = g_cacheFlushes = 0;
    g_lastError[0] = '\0';
    g_firstError[0] = '\0';
    g_lastWarning[0] = '\0';
    g_warnings = 0;
    g_stack = malloc(bytes);
    assert(g_stack != NULL);
    SystemMemoryConstruct(&g_machine.PhysicalMemory, VTD_MODEL_POOL_BASE, VTD_MODEL_POOL_SIZE, 4096, 0);
    assert(SystemMemoryInitializeDeviceRegion(&g_machine.PhysicalMemory,
        VTD_MODEL_POOL_BASE, VTD_MODEL_POOL_SIZE, cached, g_stack, bytes) == OS_EOK);
}

void VTDModelEnd(void)
{
    assert(g_heapCount == 0 && g_mutexCount == 0 && g_mapping == NULL);
    assert(MemoryStackFreeBlockCount(&g_machine.PhysicalMemory.DeviceMemory.Stack) == VTD_MODEL_POOL_SIZE / 4096);
    free(g_stack);
    g_stack = NULL;
}

VTDDescription_t VTDModelDescription(void)
{
    return (VTDDescription_t) {
        .RegisterBase = VTD_MODEL_REGISTER_BASE,
        .RegisterLength = VTD_MODEL_REGISTER_LENGTH,
        .Segment = 0,
        .HostAddressWidth = 48
    };
}

VTDUnit_t* VTDModelStart(void)
{
    VTDDescription_t description = VTDModelDescription();
    VTDUnit_t*       unit = NULL;

    assert(VTDUnitCreate(&description, &unit) == OS_EOK);
    assert(g_vtdModel.Writes == 0);
    assert(VTDUnitStart(unit) == OS_EOK);
    assert((g_vtdModel.Registers[0x1C / 4] & 0xC4000000U) == 0xC4000000U);
    return unit;
}

void VTDModelBeginWith(unsigned int options)
{
    // SAGAW bits 12:8 and MGAW bits 21:16 of the capability register.
    const uint64_t widths = (0x1FULL << 8) | (0x3FULL << 16);

    VTDModelBegin(false);
    if ((options & VTD_MODEL_COHERENT) != 0) {
        VTDModelSet64(0x10, VTDModelGet64(0x10) | 1U);
    }
    if ((options & VTD_MODEL_CACHING_MODE) != 0) {
        VTDModelSet64(0x08, VTDModelGet64(0x08) | 0x80U);
    }
    if ((options & VTD_MODEL_39BIT) != 0) {
        // QEMU's aw-bits=39: SAGAW 39-bit only, MGAW 38.
        VTDModelSet64(0x08, (VTDModelGet64(0x08) & ~widths) | (0x2ULL << 8) | (38ULL << 16));
    }
    if ((options & VTD_MODEL_57BIT) != 0) {
        VTDModelSet64(0x08, VTDModelGet64(0x08) | (0x8ULL << 8));
    }
    if ((options & VTD_MODEL_NO_PASS) != 0) {
        VTDModelSet64(0x10, VTDModelGet64(0x10) & ~0x40ULL);
    }
}

VTDUnit_t* VTDModelStartWith(unsigned int options)
{
    VTDModelBeginWith(options);
    return VTDModelStart();
}

void VTDModelExpectPassThrough(const uint16_t* requesterIDs, uint32_t count)
{
    assert(count <= VTD_MAX_PASS_THROUGH);
    memcpy(g_vtdModel.PassThrough.RequesterIDs, requesterIDs, count * sizeof(uint16_t));
    g_vtdModel.PassThrough.Count = count;
}

VTDUnit_t* VTDModelStartPassThrough(unsigned int options, const uint16_t* requesterIDs, uint32_t count)
{
    VTDDescription_t description = VTDModelDescription();
    VTDUnit_t*       unit = NULL;

    VTDModelBeginWith(options);
    VTDModelExpectPassThrough(requesterIDs, count);
    assert(VTDUnitCreate(&description, &unit) == OS_EOK);
    assert(VTDUnitSetPassThrough(unit, requesterIDs, count) == OS_EOK);
    assert(g_vtdModel.Writes == 0 && unit->Base.Memory.State == DMAIOMMUMemoryEmpty);
    assert(VTDUnitStart(unit) == OS_EOK);
    return unit;
}

size_t VTDModelPoolPagesInUse(VTDUnit_t* unit)
{
    size_t pages = 0;

    for (size_t i = 0; i < unit->Base.Memory.PageCount; i++) {
        if (unit->Base.Memory.BlockPages[i] != 0) pages++;
    }
    return pages;
}

VTDSpace_t* VTDModelSpace(VTDUnit_t* unit)
{
    VTDSpace_t* space = NULL;

    assert(VTDSpaceCreate(unit, (void**)&space) == OS_EOK && space != NULL);
    return space;
}

VTDConnection_t* VTDModelConnect(VTDSpace_t* space, const uint32_t* requesterIDs, uint32_t count)
{
    VTDConnection_t* connection = NULL;

    assert(VTDHardwareIDsPrepare(space, requesterIDs, count, (void**)&connection) == OS_EOK);
    assert(VTDHardwareIDsConnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(connection->Phase == VTDConnectionConnected);
    return connection;
}

void VTDModelDisconnect(VTDSpace_t* space, VTDConnection_t* connection)
{
    assert(VTDHardwareIDsDisconnect(space, connection, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(connection->Phase == VTDConnectionDisconnected);
    VTDHardwareIDsDestroy(space, connection);
}

// What VTDModelMap keeps for one mapping: the backend holds a pointer to the
// configuration until the mapping is destroyed.
typedef struct __ModelMapping {
    SHMSG_t                 Extent;
    DMAIOMMUMappingConfig_t Config;
} __ModelMapping_t;

VTDMapping_t* VTDModelMap(VTDSpace_t* space, uint64_t deviceAddress, uint64_t physicalAddress,
                          uint64_t length, enum DMADirection direction)
{
    __ModelMapping_t* record = malloc(sizeof(__ModelMapping_t));
    VTDMapping_t*     mapping = NULL;

    assert(record != NULL);
    record->Extent = (SHMSG_t) { .Address = physicalAddress, .Length = length };
    record->Config = (DMAIOMMUMappingConfig_t) { .DeviceAddress = deviceAddress, .Length = length,
        .Direction = direction, .Kind = DMAIOMMUPageRam, .Extents = &record->Extent, .ExtentCount = 1 };
    assert(VTDMappingPrepare(space, &record->Config, (void**)&mapping) == OS_EOK);
    assert(VTDMappingInstall(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    return mapping;
}

void VTDModelUnmap(VTDSpace_t* space, VTDMapping_t* mapping)
{
    __ModelMapping_t* record = (__ModelMapping_t*)((uint8_t*)mapping->Base.Table.Config -
                                                   offsetof(__ModelMapping_t, Config));

    assert(VTDMappingRemove(space, mapping, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    VTDMappingDestroy(space, mapping);
    free(record);
}

void VTDModelPinned(void (*test)(void))
{
    pid_t child = fork();
    int   status;

    if (child == -1) { perror("fork"); exit(EXIT_FAILURE); }
    if (child == 0) { test(); _exit(0); }
    if (waitpid(child, &status, 0) != child) { perror("waitpid"); exit(EXIT_FAILURE); }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return;
    fprintf(stderr, "pinned scenario child failed: %d\n", status);
    // Keep the assertion classification of the runner. An exit failure or
    // another signal must not turn into an assertion here.
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT) {
        if (raise(SIGABRT) != 0) { perror("raise"); exit(EXIT_FAILURE); }
    }
    exit(EXIT_FAILURE);
}
