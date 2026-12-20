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
 * Host BCM2712 IOMMU and iommuc register/walker model for backend tests.
 */

#ifndef __BCM2712_IOMMU_TEST_MODEL_H__
#define __BCM2712_IOMMU_TEST_MODEL_H__

#include "../../kernel/arch/aarch64/iommu/bcm2712/private.h"
#include <assert.h>

#define BCM2712_MODEL_POOL_BASE   0x80000000ULL
#define BCM2712_MODEL_POOL_BYTES  ((size_t)BCM2712_IOMMU_POOL_PAGES * DMA_IOMMU_MEMORY_PAGE_SIZE)

#define BCM2712_MODEL_UNIT4_BASE  0x1000510000ULL
#define BCM2712_MODEL_UNIT2_BASE  0x1000520000ULL
#define BCM2712_MODEL_UNIT5_BASE  0x1000528000ULL
#define BCM2712_MODEL_CACHE0_BASE 0x1000508000ULL

#define BCM2712_MODEL_MAX_UNITS   4U
#define BCM2712_MODEL_MAX_CACHES  2U
#define BCM2712_MODEL_TLB_SLOTS   64U

typedef struct BCM2712ModelTlbEntry {
    bool     Present;
    uint32_t IovaPage;
    uint32_t Entry;
} BCM2712ModelTlbEntry_t;

typedef struct BCM2712ModelCache {
    uint64_t Base;
    uint64_t Length;
    uint32_t Ctrl;
    uint32_t FlushDelayReads;
    bool     HoldFlush;
    bool     StaleTable;
    uint32_t Flushes;
    uint32_t Reads;
    uint32_t Writes;
} BCM2712ModelCache_t;

typedef struct BCM2712ModelUnit {
    uint64_t               Base;
    uint64_t               Length;
    uint32_t               Registers[BCM2712_IOMMU_WINDOW_MIN / 4U];
    BCM2712ModelCache_t*   Cache;
    uint32_t               Reads;
    uint32_t               Writes;
    uint32_t               Barriers;
    uint32_t               DisableWrites; // CTRL writes with ENABLE clear.
    uint32_t               EnableWrites;  // CTRL writes that turn ENABLE on.
    uint32_t               PtBaseAtEnable; // PT_PA_BASE at the last of those writes.
    bool                   DisableAfterEnable; // The CTRL read after an enable write reads off.
    uint32_t               TlbClears;
    uint32_t               ShootDowns;
    uint32_t               LastShootDownPage;
    uint32_t               TlbClearDelayReads;
    uint32_t               ShootDownDelayReads;
    bool                   HoldTlbClear;
    bool                   HoldShootDown;
    bool                   DisableOnNextCheck;
    BCM2712ModelTlbEntry_t Tlb[BCM2712_MODEL_TLB_SLOTS];
} BCM2712ModelUnit_t;

typedef struct BCM2712Model {
    BCM2712ModelUnit_t  Units[BCM2712_MODEL_MAX_UNITS];
    BCM2712ModelCache_t Caches[BCM2712_MODEL_MAX_CACHES];
    uint64_t            Now;
    uint64_t            TimeStep;
    uint64_t            AllocationDelayNs;
    bool                Clock;
    uint32_t            TotalBarriers;
} BCM2712Model_t;

extern BCM2712Model_t g_bcm2712Model;
extern char           g_lastError[512];
extern char           g_firstError[512];
extern char           g_lastWarning[512];
extern size_t         g_warningCount;
extern bool           g_interruptsDisabled;
extern int            g_failHeapAfter;
extern bool           g_noHeap;
extern bool           g_failMap;
extern bool           g_failMapUnit;
extern bool           g_failMapCache;
extern bool           g_failUnmap;
extern bool           g_failRelease;
extern size_t         g_heapCount;
extern size_t         g_unmaps;
extern size_t         g_releases;

// Lifecycle of the modeled physical memory pool, locks, and registers.
void BCM2712ModelReset(void);
void BCM2712ModelBegin(bool cached);
void BCM2712ModelEnd(void);

// Sets the active Device Tree queried by ArchIommuDiscover in hooks.c.
void BCM2712ModelSetDeviceTree(const DeviceTree_t* tree);
void BCM2712ModelResetBootUnits(void);
uint32_t            BCM2712ModelBootUnitCount(void);
BCM2712IommuUnit_t* BCM2712ModelBootUnit(uint32_t index);
void BCM2712ModelSetBootUnitsAddStatus(oserr_t status);
void BCM2712ModelSetStartedUnitsReady(bool ready);

// Builds a standard BCM2712 unit description pointing at Unit[0] / Cache[0].
BCM2712IommuDescription_t BCM2712ModelDefaultDescription(BCM2712IommuCache_t* cache);
BCM2712IommuCache_t*      BCM2712ModelInitCache0(void);

// Walks the currently programmed 2-level table using unit TLB + iommuc L2 state.
// On fault returns OS_EPERMISSIONS / OS_ENOENT / OS_EUNKNOWN and latches sticky CTRL bits + VIO_ADDR.
oserr_t BCM2712ModelAccess(
    _In_  uint32_t  unitIndex,
    _In_  uint64_t  deviceAddress,
    _In_  bool      write,
    _Out_ uint64_t* physicalOut);

// Resolves a physical page inside the modeled pool so tests can inspect PTE bits directly.
void* BCM2712ModelPhysical(
    _In_ uint64_t physicalAddress,
    _In_ size_t   length);

void BCM2712UnitTests(void);
void BCM2712TableTests(void);
void BCM2712FaultTests(void);
void BCM2712DeviceTreeTests(void);

#endif //!__BCM2712_IOMMU_TEST_MODEL_H__
