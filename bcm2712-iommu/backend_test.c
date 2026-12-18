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
 * Unit, page-table, invalidation, fault, and Device Tree tests for the
 * BCM2712 IOMMU backend.
 */

#include "model.h"
#include "dt_fixtures.h"
#include <dma/iommu.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void __RunPinned(void (*fn)(void))
{
    pid_t child = fork();
    int   status;

    if (child == -1) {
        perror("fork");
        exit(EXIT_FAILURE);
    }
    if (child == 0) {
        fn();
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child) {
        perror("waitpid");
        exit(EXIT_FAILURE);
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return;
    }
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT) {
        raise(SIGABRT);
    }
    exit(EXIT_FAILURE);
}

static uint64_t __RootPhysical(const BCM2712Space_t* space)
{
    return space->Table.Root.PhysicalAddress;
}

static uint32_t __ReadLeafPte(const BCM2712Space_t* space, uint64_t iova)
{
    uint32_t* l1 = BCM2712ModelPhysical(__RootPhysical(space), 4096U);
    uint32_t  page = (uint32_t)(iova >> DMA_IOMMU_PAGE_SHIFT);
    uint32_t  l1Entry = l1[(page >> 10) & 0x3FFU];
    uint32_t* l2;

    assert((l1Entry & BCM2712_PTE_VALID) != 0);
    l2 = BCM2712ModelPhysical(((uint64_t)(l1Entry & BCM2712_PTE_PPN_MASK)) << DMA_IOMMU_PAGE_SHIFT, 4096U);
    return l2[page & 0x3FFU];
}

static void __CheckStartRejectedAt(BCM2712IommuDescription_t description, oserr_t expected, int line)
{
    BCM2712IommuUnit_t* unit = NULL;
    oserr_t             status;

    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_EOK);
    assert(g_bcm2712Model.Units[0].Writes == 0 && g_bcm2712Model.Caches[0].Writes == 0);
    status = BCM2712IommuUnitStart(unit);
    if (status != expected) {
        fprintf(stderr, "__CheckStartRejected(line %d): expected %u got %u\n", line, expected, status);
    }
    assert(status == expected);
    assert(g_bcm2712Model.Units[0].Writes == 0 && g_bcm2712Model.Caches[0].Writes == 0);
    assert(BCM2712IommuUnitDestroy(&unit) == OS_EOK && unit == NULL);
}
#define __CheckStartRejected(desc, exp) __CheckStartRejectedAt((desc), (exp), __LINE__)

void BCM2712UnitTests(void)
{
    BCM2712IommuCache_t*      cache;
    BCM2712IommuDescription_t description;
    BCM2712IommuUnit_t*       unit = NULL;
    BCM2712IommuCache_t       badCache = { 0 };
    DMAIOMMUFault_t           faults[4];
    uint32_t                  count = 99;
    void*                     space = NULL;

    // Refuses cached table memory pools.
    BCM2712ModelBegin(true);
    cache = BCM2712ModelInitCache0();
    description = BCM2712ModelDefaultDescription(cache);
    __CheckStartRejected(description, OS_ENOTSUPPORTED);
    BCM2712ModelEnd();

    // Create argument validation and cache validation.
    BCM2712ModelBegin(false);
    cache = BCM2712ModelInitCache0();
    assert(BCM2712IommuCacheInitialize(&badCache, 0, 0x20U) == OS_ENOTSUPPORTED);
    assert(badCache.State == BCM2712IommuCacheFailed);
    memset(&badCache, 0, sizeof(badCache));
    assert(BCM2712IommuCacheInitialize(&badCache, 0x1000508000ULL, 2U) == OS_ENOTSUPPORTED);

    description = BCM2712ModelDefaultDescription(cache);
    assert(BCM2712IommuUnitCreate(NULL, &unit) == OS_EINVALPARAMS);
    assert(BCM2712IommuUnitCreate(&description, NULL) == OS_EINVALPARAMS);
    description.RegisterLength = BCM2712_IOMMU_WINDOW_MIN - 4U;
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_ENOTSUPPORTED);
    description = BCM2712ModelDefaultDescription(cache);
    description.RegisterBase = 0;
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_ENOTSUPPORTED);
    description = BCM2712ModelDefaultDescription(cache);
    description.SiblingCount = BCM2712_IOMMU_MAX_SIBLINGS + 1U;
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_ENOTSUPPORTED);

    // Rejects unreadable unit, wrong DEBUG_INFO, unreadable iommuc, translating sibling.
    description = BCM2712ModelDefaultDescription(cache);
    g_bcm2712Model.Units[0].Registers[BCM2712_REG_DEBUG_INFO / 4U] = UINT32_MAX;
    __CheckStartRejected(description, OS_ENOTSUPPORTED);

    BCM2712ModelReset();
    g_bcm2712Model.Units[0].Registers[BCM2712_REG_DEBUG_INFO / 4U] = 0x20804773U; // version 3
    __CheckStartRejected(description, OS_ENOTSUPPORTED);

    BCM2712ModelReset();
    g_bcm2712Model.Units[0].Registers[BCM2712_REG_DEBUG_INFO / 4U] &= ~BCM2712_DEBUG_BYPASS;
    __CheckStartRejected(description, OS_ENOTSUPPORTED);

    BCM2712ModelReset();
    g_bcm2712Model.Caches[0].Ctrl = UINT32_MAX;
    __CheckStartRejected(description, OS_ENOTSUPPORTED);

    BCM2712ModelReset();
    g_bcm2712Model.Units[1].Registers[BCM2712_REG_CTRL / 4U] = BCM2712_CTRL_ENABLE;
    __CheckStartRejected(description, OS_ENOTSUPPORTED);

    // Pool mapping failure cleans up without leaking.
    BCM2712ModelReset();
    g_failMap = true;
    __CheckStartRejected(description, OS_EOOM);
    g_failMap = false;

    // Translating target unit itself (when siblings are off) is accepted by Start
    // with zero writes, PA bits capped at DEBUG_INFO width, and no fake CTRL errors.
    BCM2712ModelReset();
    g_bcm2712Model.Units[0].Registers[BCM2712_REG_CTRL / 4U] =
        BCM2712_CTRL_ENABLE | BCM2712_CTRL_PT_INVALID;
    g_bcm2712Model.Units[0].Registers[BCM2712_REG_DEBUG_INFO / 4U] =
        (g_bcm2712Model.Units[0].Registers[BCM2712_REG_DEBUG_INFO / 4U] & ~(0xFU << 8)) | (6U << 8);
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_EOK);
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_EBUSY);
    assert(BCM2712IommuUnitStart(unit) == OS_EOK);
    assert(unit->FoundState == BCM2712IommuFoundTranslating);
    assert(unit->HardwareState == BCM2712IommuUnitRead);
    assert(unit->PhysicalLimit == (1ULL << 36) - 1ULL);
    assert(g_bcm2712Model.Units[0].Writes == 0 && g_bcm2712Model.Caches[0].Writes == 0);

    // Poll while in Read state skips ENABLE assertion and reports 0 faults.
    assert(BCM2712IommuUnitPoll(unit, faults, 4, &count) == OS_EOK && count == 0);

    // Space creation works, and trying to destroy unit while space is live fails OS_EBUSY.
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(BCM2712SpaceCreate(unit, &space) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(BCM2712IommuUnitDestroy(&unit) == OS_EBUSY && unit != NULL);
    DMAIOMMUUnitLock(unit->Base.Backend);
    BCM2712SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);

    assert(BCM2712IommuUnitDestroy(&unit) == OS_EOK && unit == NULL);
    BCM2712ModelEnd();
}

void BCM2712TableTests(void)
{
    BCM2712IommuCache_t*       cache;
    BCM2712IommuDescription_t  description;
    BCM2712IommuUnit_t*        unit = NULL;
    void*                      space1 = NULL;
    void*                      space2 = NULL;
    void*                      map1 = NULL;
    void*                      map2 = NULL;
    void*                      conn1 = NULL;
    void*                      conn2 = NULL;
    uint32_t                   hwID = 0;
    uint32_t                   badID = 1;
    uint64_t                   pa = 0;
    DMAIOMMUMappingConfig_t    cfg;
    SHMSG_t                    ext1 = { .Address = 0x90000000ULL, .Length = 0x1000U };
    SHMSG_t                    ext64k[16];
    SHMSG_t                    ext1m;

    BCM2712ModelBegin(false);
    cache = BCM2712ModelInitCache0();
    description = BCM2712ModelDefaultDescription(cache);
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_EOK);
    assert(BCM2712IommuUnitStart(unit) == OS_EOK);

    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(BCM2712SpaceCreate(unit, &space1) == OS_EOK);

    // Direction & page kind refusals.
    cfg = (DMAIOMMUMappingConfig_t) {
        .DeviceAddress = 0x100000ULL,
        .Length = 0x1000U,
        .Direction = DMAFromDevice,
        .Kind = DMAIOMMUPageRam,
        .Extents = &ext1,
        .ExtentCount = 1
    };
    assert(BCM2712MappingPrepare(space1, &cfg, &map1) == OS_ENOTSUPPORTED && map1 == NULL);

    cfg.Direction = DMAToDevice;
    cfg.Kind = DMAIOMMUPageDeviceRegister;
    assert(BCM2712MappingPrepare(space1, &cfg, &map1) == OS_ENOTSUPPORTED && map1 == NULL);

    // Prepare & install a 4 KiB read-only mapping BEFORE connect (skips hardware invalidation).
    cfg.Kind = DMAIOMMUPageRam;
    assert(BCM2712MappingPrepare(space1, &cfg, &map1) == OS_EOK);
    assert(BCM2712MappingInstall(space1, map1, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_bcm2712Model.Units[0].Writes == 0 && g_bcm2712Model.Caches[0].Flushes == 0);
    assert((__ReadLeafPte(space1, 0x100000ULL) & (BCM2712_PTE_VALID | BCM2712_PTE_WRITE | BCM2712_PTE_SIZE_MASK)) ==
           (BCM2712_PTE_VALID | BCM2712_PTE_SIZE_4K));

    // Hardware ID validation.
    assert(BCM2712HardwareIDsPrepare(space1, NULL, 1, &conn1) == OS_EINVALPARAMS);
    assert(BCM2712HardwareIDsPrepare(space1, &hwID, 2, &conn1) == OS_ENOTSUPPORTED);
    assert(BCM2712HardwareIDsPrepare(space1, &badID, 1, &conn1) == OS_ENOTSUPPORTED);
    assert(BCM2712HardwareIDsPrepare(space1, &hwID, 1, &conn1) == OS_EOK);

    // First Connect programs MMMU registers, clears pre-existing sticky flags, flushes iommuc, and sets ENABLE.
    g_bcm2712Model.Caches[0].StaleTable = true;
    assert(BCM2712HardwareIDsConnect(space1, conn1, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(unit->HardwareState == BCM2712IommuUnitTranslating);
    assert((g_bcm2712Model.Units[0].Registers[BCM2712_REG_CTRL / 4U] & ~BCM2712_CTRL_TLB_CLEARING) ==
           BCM2712_CTRL_OPERATING);
    assert((g_bcm2712Model.Units[0].Registers[BCM2712_REG_MISC / 4U] & BCM2712_MISC_SINGLE_TABLE) == 0);
    assert(g_bcm2712Model.Units[0].Registers[BCM2712_REG_ADDR_CAP / 4U] == BCM2712_ADDR_CAP_4G);
    assert(g_bcm2712Model.Units[0].Registers[BCM2712_REG_BYPASS_START / 4U] == 0);
    assert(g_bcm2712Model.Units[0].Registers[BCM2712_REG_BYPASS_END / 4U] == 0);
    assert((g_bcm2712Model.Units[0].Registers[BCM2712_REG_ILLEGAL_ADR / 4U] & BCM2712_ILLEGAL_ADR_ENABLE) != 0);
    assert(g_bcm2712Model.Caches[0].Flushes == 1 && g_bcm2712Model.Units[0].TlbClears == 1);

    // Second connection while connected is refused OS_EBUSY.
    assert(BCM2712SpaceCreate(unit, &space2) == OS_EOK);
    assert(BCM2712HardwareIDsPrepare(space2, &hwID, 1, &conn2) == OS_EBUSY);

    // Walk mapped read-only page: read succeeds, write faults WRITE_VIOLATION.
    assert(BCM2712ModelAccess(0, 0x100024ULL, false, &pa) == OS_EOK && pa == 0x90000024ULL);
    assert(BCM2712ModelAccess(0, 0x100024ULL, true, &pa) == OS_EPERMISSIONS);
    assert((g_bcm2712Model.Units[0].Registers[BCM2712_REG_CTRL / 4U] & BCM2712_CTRL_WRITE_VIOLATION) != 0);
    assert(BCM2712ModelAccess(0, 0x100000000ULL, false, &pa) == OS_EUNKNOWN);
    assert((g_bcm2712Model.Units[0].Registers[BCM2712_REG_CTRL / 4U] & BCM2712_CTRL_CAP_EXCEEDED) != 0);
    DMAIOMMUUnitUnlock(unit->Base.Backend);

    // Clear those test faults via Poll before mapping tests.
    DMAIOMMUFault_t faults[4];
    uint32_t        faultCount = 0;
    assert(BCM2712IommuUnitPoll(unit, faults, 4, &faultCount) == OS_EOK && faultCount == 2);

    // Live 64 KiB (< 1 MiB) contiguous bidirectional mapping: must flush cache + SHOOT_DOWN,
    // not TLB_CLEAR, and set BCM2712_PTE_SIZE_BIG on all 16 contiguous entries.
    ext64k[0] = (SHMSG_t) {
        .Address = 0x90100000ULL,
        .Length = BCM2712_PAGE_SIZE_64K
    };
    cfg = (DMAIOMMUMappingConfig_t) {
        .DeviceAddress = 0x200000ULL,
        .Length = BCM2712_PAGE_SIZE_64K,
        .Direction = DMABidirectional,
        .Kind = DMAIOMMUPageRam,
        .Extents = ext64k,
        .ExtentCount = 1
    };
    g_bcm2712Model.Caches[0].StaleTable = true;
    uint32_t flushesBefore = g_bcm2712Model.Caches[0].Flushes;
    uint32_t clearsBefore = g_bcm2712Model.Units[0].TlbClears;
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(BCM2712MappingPrepare(space1, &cfg, &map2) == OS_EOK);
    assert(BCM2712MappingInstall(space1, map2, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_bcm2712Model.Caches[0].Flushes == flushesBefore + 1);
    assert(g_bcm2712Model.Units[0].TlbClears == clearsBefore);
    assert(g_bcm2712Model.Units[0].ShootDowns == 4); // 16 pages / 4 per shoot-down = 4
    assert((__ReadLeafPte(space1, 0x200000ULL) & (BCM2712_PTE_VALID | BCM2712_PTE_WRITE | BCM2712_PTE_SIZE_MASK)) ==
           (BCM2712_PTE_VALID | BCM2712_PTE_WRITE | BCM2712_PTE_SIZE_BIG));
    assert(BCM2712ModelAccess(0, 0x20F123ULL, true, &pa) == OS_EOK && pa == 0x9010F123ULL);

    // Removing the 64 KiB mapping also clears the unit TLB via SHOOT_DOWN.
    assert(BCM2712MappingRemove(space1, map2, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_bcm2712Model.Units[0].ShootDowns == 8);
    assert(BCM2712ModelAccess(0, 0x20F123ULL, false, &pa) == OS_ENOENT);
    BCM2712MappingDestroy(space1, map2);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(BCM2712IommuUnitPoll(unit, faults, 4, &faultCount) == OS_EOK && faultCount == 1);

    // Live 1 MiB (>= 1 MiB) mapping: uses iommuc flush + full TLB_CLEAR and BCM2712_PTE_SIZE_SUPER.
    ext1m = (SHMSG_t) { .Address = 0x90200000ULL, .Length = BCM2712_PAGE_SIZE_1M };
    cfg = (DMAIOMMUMappingConfig_t) {
        .DeviceAddress = 0x400000ULL,
        .Length = BCM2712_PAGE_SIZE_1M,
        .Direction = DMABidirectional,
        .Kind = DMAIOMMUPageRam,
        .Extents = &ext1m,
        .ExtentCount = 1
    };
    g_bcm2712Model.Caches[0].StaleTable = true;
    clearsBefore = g_bcm2712Model.Units[0].TlbClears;
    uint32_t shootsBefore = g_bcm2712Model.Units[0].ShootDowns;
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(BCM2712MappingPrepare(space1, &cfg, &map2) == OS_EOK);
    assert(BCM2712MappingInstall(space1, map2, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(g_bcm2712Model.Units[0].TlbClears == clearsBefore + 1);
    assert(g_bcm2712Model.Units[0].ShootDowns == shootsBefore);
    assert((__ReadLeafPte(space1, 0x400000ULL) & BCM2712_PTE_SIZE_MASK) == BCM2712_PTE_SIZE_SUPER);
    assert(BCM2712ModelAccess(0, 0x4FF000ULL, true, &pa) == OS_EOK && pa == 0x902FF000ULL);

    // Remove 1 MiB mapping uses TLB_CLEAR too.
    assert(BCM2712MappingRemove(space1, map2, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    BCM2712MappingDestroy(space1, map2);

    // Disconnect switches PT_PA_BASE to BlockingTable without clearing CTRL.ENABLE.
    assert(BCM2712HardwareIDsDisconnect(space1, conn1, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(unit->HardwareState == BCM2712IommuUnitBlocking);
    assert((g_bcm2712Model.Units[0].Registers[BCM2712_REG_CTRL / 4U] & BCM2712_CTRL_ENABLE) != 0);
    assert(g_bcm2712Model.Units[0].Registers[BCM2712_REG_PT_PA_BASE / 4U] ==
           (uint32_t)(unit->BlockingTable.PhysicalAddress >> DMA_IOMMU_PAGE_SHIFT));
    assert(BCM2712ModelAccess(0, 0x100000ULL, false, &pa) == OS_ENOENT);

    BCM2712HardwareIDsDestroy(space1, conn1);
    assert(BCM2712MappingRemove(space1, map1, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    BCM2712MappingDestroy(space1, map1);

    // Reconnect a fresh space after blocking works cleanly.
    assert(BCM2712HardwareIDsPrepare(space2, &hwID, 1, &conn2) == OS_EOK);
    assert(BCM2712HardwareIDsConnect(space2, conn2, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(unit->HardwareState == BCM2712IommuUnitTranslating);
    assert(BCM2712HardwareIDsDisconnect(space2, conn2, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    BCM2712HardwareIDsDestroy(space2, conn2);

    BCM2712SpaceDestroy(unit, space2);
    BCM2712SpaceDestroy(unit, space1);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(BCM2712IommuUnitDestroy(&unit) == OS_EOK);
    BCM2712ModelEnd();
}

void BCM2712FaultTests(void)
{
    BCM2712IommuCache_t*       cache;
    BCM2712IommuDescription_t  description;
    BCM2712IommuUnit_t*        unit = NULL;
    void*                      space = NULL;
    void*                      conn = NULL;
    void*                      map = NULL;
    uint32_t                   hwID = 0;
    DMAIOMMUMappingConfig_t    cfg;
    SHMSG_t                    ext = { .Address = 0x90000000ULL, .Length = 0x1000U };
    SHMSG_t                    extBig = { .Address = 0x90100000ULL, .Length = BCM2712_PAGE_SIZE_1M };
    DMAIOMMUFault_t            faults[4];
    uint32_t                   count = 0;

    BCM2712ModelBegin(false);
    cache = BCM2712ModelInitCache0();
    description = BCM2712ModelDefaultDescription(cache);
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_EOK);
    assert(BCM2712IommuUnitStart(unit) == OS_EOK);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(BCM2712SpaceCreate(unit, &space) == OS_EOK);
    assert(BCM2712HardwareIDsPrepare(space, &hwID, 1, &conn) == OS_EOK);
    assert(BCM2712HardwareIDsConnect(space, conn, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);

    // Sticky fault raised before a full TLB clear must NOT be lost!
    g_bcm2712Model.Units[0].Registers[BCM2712_REG_CTRL / 4U] |= BCM2712_CTRL_PT_INVALID;
    g_bcm2712Model.Units[0].Registers[BCM2712_REG_VIO_ADDR / 4U] = 0x12345U;
    cfg = (DMAIOMMUMappingConfig_t) {
        .DeviceAddress = 0x400000ULL,
        .Length = BCM2712_PAGE_SIZE_1M,
        .Direction = DMABidirectional,
        .Kind = DMAIOMMUPageRam,
        .Extents = &extBig,
        .ExtentCount = 1
    };
    assert(BCM2712MappingPrepare(space, &cfg, &map) == OS_EOK);
    assert(BCM2712MappingInstall(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);

    // Now Poll reports the latched fault with HardwareID = 0 and no address flag.
    assert(BCM2712IommuUnitPoll(unit, faults, 4, &count) == OS_EOK && count == 1);
    assert(faults[0].Kind == DMAIOMMUFaultNoMapping && faults[0].HardwareID == 0 && faults[0].Flags == 0);
    assert((faults[0].Code & BCM2712_CTRL_PT_INVALID) != 0);
    assert(unit->LastVioAddr == 0x12345U);
    assert(BCM2712IommuUnitPoll(unit, faults, 4, &count) == OS_EOK && count == 0);

    // Poll with multiple simultaneous fault flags reports up to capacity and saves remaining bits.
    g_bcm2712Model.Units[0].Registers[BCM2712_REG_CTRL / 4U] |=
        BCM2712_CTRL_WRITE_VIOLATION | BCM2712_CTRL_CAP_EXCEEDED;
    assert(BCM2712IommuUnitPoll(unit, faults, 1, &count) == OS_EOK && count == 1);
    assert(faults[0].Kind == DMAIOMMUFaultPermission);
    assert(BCM2712IommuUnitPoll(unit, faults, 4, &count) == OS_EOK && count == 1);
    assert(faults[0].Kind == DMAIOMMUFaultAddressRange);

    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(BCM2712MappingRemove(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    BCM2712MappingDestroy(space, map);

    // First timeout during install invalidation (iommuc flush) returns OS_ETIMEOUT
    // with progress saved; RemoveMapping finishes the interrupted install flush,
    // clears leaves, and completes its own invalidation.
    cfg = (DMAIOMMUMappingConfig_t) {
        .DeviceAddress = 0x100000ULL,
        .Length = 0x1000U,
        .Direction = DMABidirectional,
        .Kind = DMAIOMMUPageRam,
        .Extents = &ext,
        .ExtentCount = 1
    };
    assert(BCM2712MappingPrepare(space, &cfg, &map) == OS_EOK);
    g_bcm2712Model.Caches[0].HoldFlush = true;
    assert(BCM2712MappingInstall(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(unit->ConsecutiveTimeouts == 1);
    g_bcm2712Model.Caches[0].HoldFlush = false;
    assert(BCM2712MappingRemove(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(unit->ConsecutiveTimeouts == 0);
    BCM2712MappingDestroy(space, map);

    // Resumed RemoveMapping after a single SHOOT_DOWN timeout finishes cleanly.
    assert(BCM2712MappingPrepare(space, &cfg, &map) == OS_EOK);
    assert(BCM2712MappingInstall(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    g_bcm2712Model.Units[0].HoldShootDown = true;
    assert(BCM2712MappingRemove(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(unit->ConsecutiveTimeouts == 1);
    g_bcm2712Model.Units[0].HoldShootDown = false;
    assert(BCM2712MappingRemove(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    assert(unit->ConsecutiveTimeouts == 0);
    BCM2712MappingDestroy(space, map);

    // Disconnect and clean up before running irreversible failure checks in forked children.
    assert(BCM2712HardwareIDsDisconnect(space, conn, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    BCM2712HardwareIDsDestroy(space, conn);
    BCM2712SpaceDestroy(unit, space);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
    assert(BCM2712IommuUnitDestroy(&unit) == OS_EOK);
    BCM2712ModelEnd();
}

static void __FailOnTwoTimeouts(void)
{
    BCM2712IommuCache_t*      cache;
    BCM2712IommuDescription_t description;
    BCM2712IommuUnit_t*       unit = NULL;
    void*                     space = NULL;
    void*                     conn = NULL;
    void*                     map = NULL;
    uint32_t                  hwID = 0;
    DMAIOMMUMappingConfig_t   cfg;
    SHMSG_t                   ext = { .Address = 0x90000000ULL, .Length = 0x1000U };

    BCM2712ModelBegin(false);
    cache = BCM2712ModelInitCache0();
    description = BCM2712ModelDefaultDescription(cache);
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_EOK);
    assert(BCM2712IommuUnitStart(unit) == OS_EOK);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(BCM2712SpaceCreate(unit, &space) == OS_EOK);
    assert(BCM2712HardwareIDsPrepare(space, &hwID, 1, &conn) == OS_EOK);
    assert(BCM2712HardwareIDsConnect(space, conn, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    cfg = (DMAIOMMUMappingConfig_t) {
        .DeviceAddress = 0x100000ULL,
        .Length = 0x1000U,
        .Direction = DMABidirectional,
        .Kind = DMAIOMMUPageRam,
        .Extents = &ext,
        .ExtentCount = 1
    };
    assert(BCM2712MappingPrepare(space, &cfg, &map) == OS_EOK);
    assert(BCM2712MappingInstall(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);

    g_bcm2712Model.Units[0].HoldShootDown = true;
    assert(BCM2712MappingRemove(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_ETIMEOUT);
    assert(BCM2712MappingRemove(space, map, DMA_IOMMU_WAIT_MAX_NS) == OS_ECANCELLED);
    assert(DMAIOMMUUnitCheck(unit->Base.Backend) == OS_ECANCELLED);
    DMAIOMMUUnitUnlock(unit->Base.Backend);
}

static void __FailOnUnexpectedDisable(void)
{
    BCM2712IommuCache_t*      cache;
    BCM2712IommuDescription_t description;
    BCM2712IommuUnit_t*       unit = NULL;
    void*                     space = NULL;
    void*                     conn = NULL;
    uint32_t                  hwID = 0;
    DMAIOMMUFault_t           faults[4];
    uint32_t                  count = 0;

    BCM2712ModelBegin(false);
    cache = BCM2712ModelInitCache0();
    description = BCM2712ModelDefaultDescription(cache);
    assert(BCM2712IommuUnitCreate(&description, &unit) == OS_EOK);
    assert(BCM2712IommuUnitStart(unit) == OS_EOK);
    DMAIOMMUUnitLock(unit->Base.Backend);
    assert(BCM2712SpaceCreate(unit, &space) == OS_EOK);
    assert(BCM2712HardwareIDsPrepare(space, &hwID, 1, &conn) == OS_EOK);
    assert(BCM2712HardwareIDsConnect(space, conn, DMA_IOMMU_WAIT_MAX_NS) == OS_EOK);
    DMAIOMMUUnitUnlock(unit->Base.Backend);

    g_bcm2712Model.Units[0].DisableOnNextCheck = true;
    assert(BCM2712IommuUnitPoll(unit, faults, 4, &count) == OS_ECANCELLED);
}

static void __RunHooksEndToEnd(void)
{
    DeviceTree_t*        tree = NULL;
    DMAIOMMURoute_t      route;
    OSFirmwareDmaRoute_t acpiRoute;

    BCM2712ModelBegin(false);
    assert(ArchIommuResolvePci(0, 0x0100, &route) == OS_ENOTSUPPORTED);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.DEV0", &acpiRoute) == OS_EOK &&
           acpiRoute.Status == OS_ENOTSUPPORTED);
    assert(ArchIommuResolveDeviceTree(0, &route) == OS_EINVALPARAMS);
    assert(ArchIommuResolveDeviceTree(UINT32_MAX, &route) == OS_EINVALPARAMS);
    assert(ArchIommuResolveDeviceTree(100, &route) == OS_ENOENT); // before discover

    assert(DeviceTreeCreate(g_dtMainline, g_dtMainlineLength, &tree) == OS_EOK);
    BCM2712ModelSetDeviceTree(tree);
    ArchIommuDiscover();

    // Before boot start finishes, ArchIommuResolveDeviceTree returns OS_ENOTSUPPORTED.
    BCM2712ModelSetStartedUnitsReady(false);
    assert(ArchIommuResolveDeviceTree(100, &route) == OS_ENOTSUPPORTED);

    // Once boot thread starts the unit, route resolves with HardwareID = 0 and 4 GiB limit.
    BCM2712ModelSetStartedUnitsReady(true);
    assert(ArchIommuResolveDeviceTree(100, &route) == OS_EOK);
    assert(route.Unit != NULL && route.HardwareID == 0);
    assert(route.AddressLimit == BCM2712_IOMMU_ADDRESS_LIMIT);
    assert(route.CachePolicy == SHMDeviceCacheNonCoherent);
    assert(ArchIommuResolveDeviceTree(101, &route) == OS_EOK);
    assert(route.CachePolicy == SHMDeviceCacheCoherent);

    DeviceTreeDestroy(tree);
    BCM2712ModelSetDeviceTree(NULL);
}

void BCM2712DeviceTreeTests(void)
{
    DeviceTree_t*            tree = NULL;
    BCM2712IommuDiscovery_t  discovery;
    uint32_t                 unitIndex = UINT32_MAX;
    enum SHMDeviceCachePolicy policy = SHMDeviceCacheUnknown;

    BCM2712ModelBegin(false);

    // Downstream "cache" property vs mainline "cache-controller" + sibling collection + consumer lookup.
    assert(DeviceTreeCreate(g_dtDownstream, g_dtDownstreamLength, &tree) == OS_EOK);
    assert(BCM2712IommuDiscoverTree(tree, &discovery) == OS_EOK);
    assert(discovery.CacheCount == 1 && discovery.UnitCount == 2);
    assert(discovery.Units[0].Status == BCM2712IommuNodeEligible && discovery.Units[0].SiblingCount == 1);
    assert(discovery.Units[0].Siblings[0].RegisterBase == BCM2712_MODEL_UNIT2_BASE);
    assert(BCM2712IommuLookupDevice(&discovery, 100, &unitIndex, &policy) == OS_EOK);
    assert(unitIndex == 0 && policy == SHMDeviceCacheNonCoherent);
    assert(BCM2712IommuLookupDevice(&discovery, 101, &unitIndex, &policy) == OS_EOK);
    assert(unitIndex == 0 && policy == SHMDeviceCacheCoherent);
    // PCI node is refused OS_ENOTSUPPORTED; unknown phandle is absent.
    assert(BCM2712IommuLookupDevice(&discovery, 102, &unitIndex, &policy) == OS_ENOTSUPPORTED);
    assert(BCM2712IommuLookupDevice(&discovery, 999, &unitIndex, &policy) == OS_ENOENT);
    DeviceTreeDestroy(tree);
    tree = NULL;

    // Conflicting "cache" vs "cache-controller", disabled unit (omitted), and nonzero #iommu-cells.
    assert(DeviceTreeCreate(g_dtBadVariants, g_dtBadVariantsLength, &tree) == OS_EOK);
    assert(BCM2712IommuDiscoverTree(tree, &discovery) == OS_EOK);
    assert(discovery.UnitCount == 2);
    assert(discovery.Units[0].Status == BCM2712IommuNodeUnsupported); // conflicting cache refs
    assert(discovery.Units[1].Status == BCM2712IommuNodeUnsupported); // #iommu-cells != 0
    assert(BCM2712IommuLookupDevice(&discovery, 200, &unitIndex, &policy) == OS_ENOTSUPPORTED);
    DeviceTreeDestroy(tree);
    tree = NULL;

    // Non-identity dma-ranges parent bus marks unit unsupported.
    assert(DeviceTreeCreate(g_dtBadDmaRanges, g_dtBadDmaRangesLength, &tree) == OS_EOK);
    assert(BCM2712IommuDiscoverTree(tree, &discovery) == OS_EOK);
    assert(discovery.UnitCount == 1 && discovery.Units[0].Status == BCM2712IommuNodeUnsupported);
    DeviceTreeDestroy(tree);
    tree = NULL;

    // End-to-end hooks.c checks run in a forked child so static boot unit
    // allocations don't trigger leak assertions in the parent fixture.
    BCM2712ModelEnd();
    __RunPinned(__FailOnTwoTimeouts);
    __RunPinned(__FailOnUnexpectedDisable);
    __RunPinned(__RunHooksEndToEnd);
}

int main(void)
{
    BCM2712UnitTests();
    BCM2712TableTests();
    BCM2712FaultTests();
    BCM2712DeviceTreeTests();
    puts("BCM2712 IOMMU: unit, table, size hints, shoot-down, cache flush, faults and Device Tree tests passed");
    return 0;
}
