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
 * Standalone host fixture modeling BCM2712 IOMMU units, iommuc, Device Tree
 * boundaries, and kernel memory/mutex/timer hooks.
 */

#include "model.h"
#include <component/timer.h>
#include <debug.h>
#include <dma/iommu/boot-units.h>
#include <machine.h>
#include <memoryspace.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

BCM2712Model_t g_bcm2712Model;
char           g_lastError[512];
char           g_firstError[512];
char           g_lastWarning[512];
size_t         g_warningCount;
bool           g_interruptsDisabled;
int            g_failHeapAfter;
bool           g_noHeap;
bool           g_failMap;
bool           g_failMapUnit;
bool           g_failMapCache;
bool           g_failUnmap;
bool           g_failRelease;
size_t         g_heapCount;
size_t         g_unmaps;
size_t         g_releases;

static SystemMachine_t        g_machine;
static void*                  g_stack;
static void*                  g_mapping;
static paddr_t                g_mappingPhysical;
static size_t                 g_mappingLength;
static Mutex_t*               g_unitMutex;
static Mutex_t*               g_lockedMutex;
static Spinlock_t*            g_lockedSpin;
static unsigned int           g_mutexCount;

static const DeviceTree_t*    g_activeTree;
static DMAIOMMUUnit_t*        g_bootBackends[DMA_IOMMU_MAX_UNITS];
static void*                  g_bootUnits[DMA_IOMMU_MAX_UNITS];
static uint32_t               g_bootUnitCount;
static bool                   g_bootUnitsReady;
static oserr_t                g_bootAddStatus = OS_EOK;
static BCM2712IommuCache_t    g_modelCache0;
static bool                   g_modelCache0Ready;

SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_machine.SystemSpace; }
size_t GetMemorySpacePageSize(void) { return 4096; }

void* kmalloc(size_t length)
{
    void* data;

    assert(!g_noHeap);
    if (g_failHeapAfter == 0) {
        return NULL;
    }
    if (g_failHeapAfter > 0) {
        g_failHeapAfter--;
    }
    data = malloc(length);
    assert(data != NULL);
    g_heapCount++;
    return data;
}

void kfree(void* data)
{
    if (data == NULL) {
        return;
    }
    assert(g_heapCount != 0);
    g_heapCount--;
    free(data);
}

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;
    int     length;

    if (level == OSSYSLOGLEVEL_ERROR) {
        va_start(arguments, format);
        length = vsnprintf(g_lastError, sizeof(g_lastError), format, arguments);
        va_end(arguments);
        assert(length >= 0 && (size_t)length < sizeof(g_lastError));
        if (g_firstError[0] == '\0') {
            memcpy(g_firstError, g_lastError, sizeof(g_firstError));
        }
    } else if (level == OSSYSLOGLEVEL_WARNING) {
        g_warningCount++;
        va_start(arguments, format);
        length = vsnprintf(g_lastWarning, sizeof(g_lastWarning), format, arguments);
        va_end(arguments);
        assert(length >= 0 && (size_t)length < sizeof(g_lastWarning));
    }
}

void MutexConstruct(Mutex_t* mutex, unsigned int flags)
{
    assert(flags == MUTEX_FLAG_PLAIN);
    assert(pthread_mutex_init(&mutex->Native, NULL) == 0);
    if (g_mutexCount == 0) {
        g_unitMutex = mutex;
    }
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

void SpinlockConstruct(Spinlock_t* lock)
{
    memset(lock, 0, sizeof(*lock));
}

// The model tracks whether a spinlock holder has turned interrupts off, so a
// test can check that the iommuc flush polls with interrupts on. A lock must be
// released the way it was taken.
void SpinlockAcquire(Spinlock_t* lock)
{
    assert(g_lockedSpin == NULL && atomic_exchange(&lock->Current, 1) == 0);
    g_lockedSpin = lock;
}

void SpinlockRelease(Spinlock_t* lock)
{
    assert(g_lockedSpin == lock && !g_interruptsDisabled && atomic_exchange(&lock->Current, 0) == 1);
    g_lockedSpin = NULL;
}

void SpinlockAcquireIrq(Spinlock_t* lock)
{
    assert(!g_interruptsDisabled);
    SpinlockAcquire(lock);
    g_interruptsDisabled = true;
}

void SpinlockReleaseIrq(Spinlock_t* lock)
{
    assert(g_interruptsDisabled);
    g_interruptsDisabled = false;
    SpinlockRelease(lock);
}

void SystemTimerGetClockFrequency(UInteger64_t* frequency)
{
    frequency->QuadPart = g_bcm2712Model.Clock ? 1000000000ULL : 0;
}

void SystemTimerGetTimestamp(tick_t* tick)
{
    g_bcm2712Model.Now += g_bcm2712Model.TimeStep;
    *tick = (tick_t)g_bcm2712Model.Now;
}

uintptr_t Arm64MapDevice(uint64_t address, uint64_t length)
{
    for (uint32_t i = 0; i < BCM2712_MODEL_MAX_CACHES; i++) {
        BCM2712ModelCache_t* cache = &g_bcm2712Model.Caches[i];
        if (cache->Base != 0 && address == cache->Base && length <= cache->Length) {
            return g_failMapCache ? 0 : (uintptr_t)cache;
        }
    }

    for (uint32_t i = 0; i < BCM2712_MODEL_MAX_UNITS; i++) {
        BCM2712ModelUnit_t* unit = &g_bcm2712Model.Units[i];
        if (unit->Base != 0 && address == unit->Base && length <= unit->Length) {
            return g_failMapUnit ? 0 : (uintptr_t)unit;
        }
    }

    return 0;
}

oserr_t MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* output)
{
    unsigned int expected = MAPPING_COMMIT | MAPPING_PERSISTENT;

    assert(g_lockedMutex != NULL && g_mapping == NULL && space == &g_machine.SystemSpace);
    if (!g_machine.PhysicalMemory.DeviceMemory.Cached) {
        expected |= MAPPING_NOCACHE;
    }
    assert(options->Flags == expected);
    assert(options->PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL));
    if (g_failMap) {
        return OS_EOOM;
    }

    g_bcm2712Model.Now += g_bcm2712Model.AllocationDelayNs;
    g_mapping = aligned_alloc(4096, options->Length);
    assert(g_mapping != NULL);
    memset(g_mapping, 0xA5, options->Length);
    g_mappingPhysical = options->PhysicalStart;
    g_mappingLength = options->Length;
    *output = (vaddr_t)g_mapping;
    return OS_EOK;
}

oserr_t MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    assert(g_lockedMutex != NULL && space == &g_machine.SystemSpace);
    assert(g_mapping != NULL && address == (vaddr_t)g_mapping && length == g_mappingLength);
    g_unmaps++;
    if (g_failUnmap) {
        return OS_ETIMEOUT;
    }
    free(g_mapping);
    g_mapping = NULL;
    return OS_EOK;
}

oserr_t __real_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation);
oserr_t __wrap_SystemMemoryReleaseAllocation(struct SystemMemoryAllocation* allocation)
{
    if (allocation->Owner != NULL) {
        assert(g_mapping == NULL);
        g_releases++;
        if (g_failRelease) {
            return OS_EBUSY;
        }
    }
    return __real_SystemMemoryReleaseAllocation(allocation);
}

void* BCM2712ModelPhysical(uint64_t physicalAddress, size_t length)
{
    assert(g_mapping != NULL && physicalAddress >= g_mappingPhysical);
    assert(physicalAddress - g_mappingPhysical <= g_mappingLength);
    assert(length <= g_mappingLength - (physicalAddress - g_mappingPhysical));
    return (char*)g_mapping + (physicalAddress - g_mappingPhysical);
}

static void __ClearUnitTlb(BCM2712ModelUnit_t* unit)
{
    memset(unit->Tlb, 0, sizeof(unit->Tlb));
}

static void __ShootDownTlb(BCM2712ModelUnit_t* unit, uint32_t alignedPage)
{
    for (uint32_t i = 0; i < BCM2712_MODEL_TLB_SLOTS; i++) {
        if (unit->Tlb[i].Present &&
            (unit->Tlb[i].IovaPage & ~(BCM2712_SHOOT_DOWN_ALIGN - 1U)) == alignedPage) {
            unit->Tlb[i].Present = false;
        }
    }
}

uint32_t __BCM2712Read32(uintptr_t base, uint32_t offset)
{
    BCM2712ModelUnit_t* unit = (BCM2712ModelUnit_t*)base;

    assert(unit != NULL && (offset & 3U) == 0 && offset < BCM2712_IOMMU_WINDOW_MIN);
    assert(g_lockedMutex != NULL);
    unit->Reads++;

    if (offset == BCM2712_REG_CTRL) {
        uint32_t ctrl = unit->Registers[BCM2712_REG_CTRL / 4U];
        if (unit->DisableOnNextCheck) {
            unit->DisableOnNextCheck = false;
            ctrl &= ~BCM2712_CTRL_ENABLE;
            unit->Registers[BCM2712_REG_CTRL / 4U] = ctrl;
        }
        if (ctrl != UINT32_MAX && (ctrl & BCM2712_CTRL_TLB_CLEARING) != 0 &&
            !unit->HoldTlbClear) {
            if (unit->TlbClearDelayReads != 0) {
                unit->TlbClearDelayReads--;
            } else {
                unit->Registers[BCM2712_REG_CTRL / 4U] &= ~BCM2712_CTRL_TLB_CLEARING;
            }
        }
    } else if (offset == BCM2712_REG_SHOOT_DOWN) {
        if ((unit->Registers[BCM2712_REG_SHOOT_DOWN / 4U] & BCM2712_SHOOT_DOWN_SHOOTING) != 0 &&
            !unit->HoldShootDown) {
            if (unit->ShootDownDelayReads != 0) {
                unit->ShootDownDelayReads--;
            } else {
                unit->Registers[BCM2712_REG_SHOOT_DOWN / 4U] &= ~BCM2712_SHOOT_DOWN_SHOOTING;
            }
        }
    }

    return unit->Registers[offset / 4U];
}

void __BCM2712Write32(uintptr_t base, uint32_t offset, uint32_t value)
{
    BCM2712ModelUnit_t* unit = (BCM2712ModelUnit_t*)base;

    assert(unit != NULL && (offset & 3U) == 0 && offset < BCM2712_IOMMU_WINDOW_MIN);
    assert(g_lockedMutex != NULL);
    unit->Writes++;

    if (offset == BCM2712_REG_CTRL) {
        uint32_t current = unit->Registers[BCM2712_REG_CTRL / 4U];
        uint32_t sticky = current & BCM2712_CTRL_STICKY_FAULTS;

        if ((value & BCM2712_CTRL_ENABLE) == 0) {
            unit->DisableWrites++;
        }

        // Record which table the unit walks from the moment translation turns on.
        if ((value & BCM2712_CTRL_ENABLE) != 0 && (current & BCM2712_CTRL_ENABLE) == 0) {
            unit->EnableWrites++;
            unit->PtBaseAtEnable = unit->Registers[BCM2712_REG_PT_PA_BASE / 4U];
            if (unit->DisableAfterEnable) {
                unit->DisableOnNextCheck = true;
            }
        }

        // Sticky fault flags clear only when written as 1.
        sticky &= ~(value & BCM2712_CTRL_STICKY_FAULTS);
        current = (value & ~BCM2712_CTRL_STICKY_FAULTS & ~BCM2712_CTRL_TLB_CLEARING & ~BCM2712_CTRL_TLB_CLEAR) | sticky;
        if ((value & BCM2712_CTRL_TLB_CLEAR) != 0) {
            unit->TlbClears++;
            __ClearUnitTlb(unit);
            current |= BCM2712_CTRL_TLB_CLEARING;
        }
        unit->Registers[BCM2712_REG_CTRL / 4U] = current;
        return;
    }

    if (offset == BCM2712_REG_SHOOT_DOWN) {
        if ((value & BCM2712_SHOOT_DOWN_SHOOT) != 0) {
            uint32_t page = value & 0xFFFFFU;
            assert((page & (BCM2712_SHOOT_DOWN_ALIGN - 1U)) == 0);
            unit->ShootDowns++;
            unit->LastShootDownPage = page;
            __ShootDownTlb(unit, page);
            unit->Registers[BCM2712_REG_SHOOT_DOWN / 4U] = value | BCM2712_SHOOT_DOWN_SHOOTING;
        } else {
            unit->Registers[BCM2712_REG_SHOOT_DOWN / 4U] = value;
        }
        return;
    }

    unit->Registers[offset / 4U] = value;
}

void __BCM2712Barrier(void)
{
    g_bcm2712Model.TotalBarriers++;
    g_bcm2712Model.Units[0].Barriers++;
}

uint32_t __BCM2712CacheRead32(uintptr_t base, uint32_t offset)
{
    BCM2712ModelCache_t* cache = (BCM2712ModelCache_t*)base;

    assert(cache != NULL && offset == BCM2712_CACHE_REG_CTRL);
    // The flush may poll until its deadline, so interrupts must stay on.
    assert(g_lockedSpin != NULL && !g_interruptsDisabled);
    cache->Reads++;

    if (cache->Ctrl != UINT32_MAX && (cache->Ctrl & BCM2712_CACHE_FLUSHING) != 0 && !cache->HoldFlush) {
        if (cache->FlushDelayReads != 0) {
            cache->FlushDelayReads--;
        } else {
            cache->Ctrl &= ~BCM2712_CACHE_FLUSHING;
        }
    }
    return cache->Ctrl;
}

void __BCM2712CacheWrite32(uintptr_t base, uint32_t offset, uint32_t value)
{
    BCM2712ModelCache_t* cache = (BCM2712ModelCache_t*)base;

    assert(cache != NULL && offset == BCM2712_CACHE_REG_CTRL);
    assert(g_lockedSpin != NULL);
    cache->Writes++;
    cache->Ctrl = (cache->Ctrl & ~(BCM2712_CACHE_ENABLE | BCM2712_CACHE_FLUSH)) |
                  (value & BCM2712_CACHE_ENABLE);
    if ((value & BCM2712_CACHE_FLUSH) != 0) {
        cache->Flushes++;
        cache->StaleTable = false;
        cache->Ctrl |= BCM2712_CACHE_FLUSHING;
    }
}

const DeviceTree_t* DeviceTreeGet(void)
{
    return g_activeTree;
}

oserr_t DMAIOMMUBootUnitsAdd(
    _In_  const DMAIOMMUBootUnitOps_t* ops,
    _In_  void*                        unit,
    _Out_ uint32_t*                    indexOut)
{
    if (g_bootAddStatus != OS_EOK) {
        return g_bootAddStatus;
    }
    assert(ops != NULL && ops->Start != NULL && ops->Poll != NULL && ops->GetBackend != NULL);
    assert(unit != NULL && indexOut != NULL && g_bootUnitCount < DMA_IOMMU_MAX_UNITS);
    g_bootBackends[g_bootUnitCount] = ops->GetBackend(unit);
    g_bootUnits[g_bootUnitCount] = unit;
    *indexOut = g_bootUnitCount++;
    return OS_EOK;
}

oserr_t DMAIOMMUBootUnitsGetStartedUnit(
    _In_  uint32_t         index,
    _Out_ DMAIOMMUUnit_t** unitOut)
{
    assert(unitOut != NULL);
    if (!g_bootUnitsReady || index >= g_bootUnitCount) {
        *unitOut = NULL;
        return OS_ENOENT;
    }
    *unitOut = g_bootBackends[index];
    return OS_EOK;
}

void BCM2712ModelSetDeviceTree(const DeviceTree_t* tree)
{
    g_activeTree = tree;
}

uint32_t BCM2712ModelBootUnitCount(void)
{
    return g_bootUnitCount;
}

BCM2712IommuUnit_t* BCM2712ModelBootUnit(uint32_t index)
{
    assert(index < g_bootUnitCount);
    return g_bootUnits[index];
}

void BCM2712ModelResetBootUnits(void)
{
    memset(g_bootBackends, 0, sizeof(g_bootBackends));
    memset(g_bootUnits, 0, sizeof(g_bootUnits));
    g_bootUnitCount = 0;
    g_bootUnitsReady = false;
    g_bootAddStatus = OS_EOK;
}

void BCM2712ModelSetBootUnitsAddStatus(oserr_t status)
{
    g_bootAddStatus = status;
}

void BCM2712ModelSetStartedUnitsReady(bool ready)
{
    g_bootUnitsReady = ready;
}

static void __InitHardwareDefaults(BCM2712ModelUnit_t* unit, uint64_t base, BCM2712ModelCache_t* cache)
{
    memset(unit, 0, sizeof(*unit));
    unit->Base = base;
    unit->Length = 0x100U;
    unit->Cache = cache;
    // Matches the Compute Module 5 hardware register dump in docs/bcm2712-iommu-design.md.
    unit->Registers[BCM2712_REG_ADDR_CAP / 4U] = 0x00000FFFU;
    unit->Registers[BCM2712_REG_BYPASS_END / 4U] = 0x00000FFFU;
    unit->Registers[BCM2712_REG_MISC / 4U] = 0x80003FFCU;
    unit->Registers[BCM2712_REG_DEBUG_INFO / 4U] = 0x20804774U;
}

void BCM2712ModelReset(void)
{
    memset(&g_bcm2712Model, 0, sizeof(g_bcm2712Model));
    g_bcm2712Model.Clock = true;
    g_bcm2712Model.TimeStep = 1000ULL;

    g_bcm2712Model.Caches[0] = (BCM2712ModelCache_t) {
        .Base = BCM2712_MODEL_CACHE0_BASE,
        .Length = 0x20U,
        .Ctrl = 0x80000000U
    };
    g_bcm2712Model.Caches[1] = (BCM2712ModelCache_t) {
        .Base = 0x1000538000ULL,
        .Length = 0x20U,
        .Ctrl = 0x80000000U
    };

    __InitHardwareDefaults(&g_bcm2712Model.Units[0], BCM2712_MODEL_UNIT4_BASE, &g_bcm2712Model.Caches[0]);
    __InitHardwareDefaults(&g_bcm2712Model.Units[1], BCM2712_MODEL_UNIT2_BASE, &g_bcm2712Model.Caches[0]);
    __InitHardwareDefaults(&g_bcm2712Model.Units[2], BCM2712_MODEL_UNIT5_BASE, &g_bcm2712Model.Caches[0]);
    __InitHardwareDefaults(&g_bcm2712Model.Units[3], 0x1000500000ULL, &g_bcm2712Model.Caches[1]);
}

void BCM2712ModelBegin(bool cached)
{
    size_t bytes = MemoryStackCalculateSize(BCM2712_IOMMU_POOL_PAGES);

    assert(g_heapCount == 0 && g_mutexCount == 0 && g_mapping == NULL);
    memset(&g_machine, 0, sizeof(g_machine));
    memset(&g_modelCache0, 0, sizeof(g_modelCache0));
    g_modelCache0Ready = false;
    BCM2712ModelReset();
    BCM2712ModelResetBootUnits();
    g_activeTree = NULL;
    g_failHeapAfter = -1;
    g_noHeap = g_failMap = g_failMapUnit = g_failMapCache = g_failUnmap = g_failRelease = false;
    g_unmaps = g_releases = 0;
    g_lastError[0] = '\0';
    g_firstError[0] = '\0';
    g_lastWarning[0] = '\0';
    g_warningCount = 0;
    g_interruptsDisabled = false;
    g_stack = malloc(bytes);
    assert(g_stack != NULL);
    SystemMemoryConstruct(&g_machine.PhysicalMemory, BCM2712_MODEL_POOL_BASE, BCM2712_MODEL_POOL_BYTES, 4096, 0);
    assert(SystemMemoryInitializeDeviceRegion(&g_machine.PhysicalMemory,
        BCM2712_MODEL_POOL_BASE, BCM2712_MODEL_POOL_BYTES, cached, g_stack, bytes) == OS_EOK);
}

void BCM2712ModelEnd(void)
{
    assert(g_heapCount == 0 && g_mutexCount == 0 && g_mapping == NULL);
    assert(MemoryStackFreeBlockCount(&g_machine.PhysicalMemory.DeviceMemory.Stack) == BCM2712_IOMMU_POOL_PAGES);
    free(g_stack);
    g_stack = NULL;
}

BCM2712IommuCache_t* BCM2712ModelInitCache0(void)
{
    if (!g_modelCache0Ready) {
        assert(BCM2712IommuCacheInitialize(&g_modelCache0, BCM2712_MODEL_CACHE0_BASE, 0x20U) == OS_EOK);
        g_modelCache0Ready = true;
    }
    return &g_modelCache0;
}

BCM2712IommuDescription_t BCM2712ModelDefaultDescription(BCM2712IommuCache_t* cache)
{
    return (BCM2712IommuDescription_t) {
        .RegisterBase = BCM2712_MODEL_UNIT4_BASE,
        .RegisterLength = 0x100U,
        .Cache = cache,
        .SiblingCount = 2,
        .Siblings = {
            { .RegisterBase = BCM2712_MODEL_UNIT2_BASE, .RegisterLength = 0x100U },
            { .RegisterBase = BCM2712_MODEL_UNIT5_BASE, .RegisterLength = 0x100U }
        }
    };
}

oserr_t BCM2712ModelAccess(
    _In_  uint32_t  unitIndex,
    _In_  uint64_t  deviceAddress,
    _In_  bool      write,
    _Out_ uint64_t* physicalOut)
{
    BCM2712ModelUnit_t* unit;
    uint32_t            ctrl;
    uint32_t            addrCap;
    uint64_t            windowEnd;
    uint32_t            iovaPage;
    uint32_t            entry = 0;
    bool                hit = false;

    assert(unitIndex < BCM2712_MODEL_MAX_UNITS && physicalOut != NULL);
    unit = &g_bcm2712Model.Units[unitIndex];
    ctrl = unit->Registers[BCM2712_REG_CTRL / 4U];
    assert((ctrl & BCM2712_CTRL_ENABLE) != 0);

    // Must not use single-table mode, and ILLEGAL_ADR must be enabled.
    assert((unit->Registers[BCM2712_REG_MISC / 4U] & BCM2712_MISC_SINGLE_TABLE) == 0);
    assert((unit->Registers[BCM2712_REG_ILLEGAL_ADR / 4U] & BCM2712_ILLEGAL_ADR_ENABLE) != 0);

    addrCap = unit->Registers[BCM2712_REG_ADDR_CAP / 4U];
    assert((addrCap & BCM2712_ADDR_CAP_ENABLE) != 0);
    windowEnd = ((uint64_t)(addrCap & 0xFU) + 1ULL) << 28;
    if (deviceAddress >= windowEnd) {
        unit->Registers[BCM2712_REG_CTRL / 4U] |= BCM2712_CTRL_CAP_EXCEEDED;
        unit->Registers[BCM2712_REG_VIO_ADDR / 4U] = (uint32_t)(deviceAddress >> 4);
        unit->Registers[BCM2712_REG_MISS / 4U]++;
        return OS_EUNKNOWN;
    }

    iovaPage = (uint32_t)(deviceAddress >> DMA_IOMMU_PAGE_SHIFT);
    for (uint32_t i = 0; i < BCM2712_MODEL_TLB_SLOTS; i++) {
        if (unit->Tlb[i].Present && unit->Tlb[i].IovaPage == iovaPage) {
            entry = unit->Tlb[i].Entry;
            hit = true;
            unit->Registers[BCM2712_REG_HIT / 4U]++;
            break;
        }
    }

    if (!hit) {
        uint64_t  rootPa = ((uint64_t)unit->Registers[BCM2712_REG_PT_PA_BASE / 4U]) << DMA_IOMMU_PAGE_SHIFT;
        uint32_t* l1;
        uint32_t  l1Index = (iovaPage >> 10) & 0x3FFU;
        uint32_t  l2Index = iovaPage & 0x3FFU;
        uint32_t  l1Entry;
        uint64_t  l2Pa;
        uint32_t* l2;

        // If iommuc hasn't been flushed since RAM writes, hardware would read
        // stale L2 cache lines rather than seeing newly committed tables.
        if (unit->Cache != NULL && unit->Cache->StaleTable) {
            entry = 0;
        } else {
            l1 = BCM2712ModelPhysical(rootPa, 4096U);
            l1Entry = l1[l1Index];
            if ((l1Entry & BCM2712_PTE_VALID) == 0 ||
                (l1Entry & BCM2712_PTE_SIZE_MASK) == BCM2712_PTE_SIZE_HUGE) {
                entry = 0;
            } else {
                l2Pa = ((uint64_t)(l1Entry & BCM2712_PTE_PPN_MASK)) << DMA_IOMMU_PAGE_SHIFT;
                l2 = BCM2712ModelPhysical(l2Pa, 4096U);
                entry = l2[l2Index];
            }
        }
        unit->Registers[BCM2712_REG_MISS / 4U]++;
    }

    if ((entry & BCM2712_PTE_VALID) == 0) {
        unit->Registers[BCM2712_REG_CTRL / 4U] |= BCM2712_CTRL_PT_INVALID;
        unit->Registers[BCM2712_REG_VIO_ADDR / 4U] = (uint32_t)(deviceAddress >> 4);
        return OS_ENOENT;
    }

    if (!hit) {
        for (uint32_t i = 0; i < BCM2712_MODEL_TLB_SLOTS; i++) {
            if (!unit->Tlb[i].Present) {
                unit->Tlb[i].Present = true;
                unit->Tlb[i].IovaPage = iovaPage;
                unit->Tlb[i].Entry = entry;
                break;
            }
        }
    }

    if (write && (entry & BCM2712_PTE_WRITE) == 0) {
        unit->Registers[BCM2712_REG_CTRL / 4U] |= BCM2712_CTRL_WRITE_VIOLATION;
        unit->Registers[BCM2712_REG_VIO_ADDR / 4U] = (uint32_t)(deviceAddress >> 4);
        return OS_EPERMISSIONS;
    }

    *physicalOut = (((uint64_t)(entry & BCM2712_PTE_PPN_MASK)) << DMA_IOMMU_PAGE_SHIFT) |
                   (deviceAddress & (DMA_IOMMU_MEMORY_PAGE_SIZE - 1ULL));
    return OS_EOK;
}
