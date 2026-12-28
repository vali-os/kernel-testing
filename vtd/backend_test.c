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
 * VT-d backend tests: probe, start, teardown, the stop before a power-off or
 * reset, and the invalidation queue, against the register model. Expected
 * register values are written out as numbers, not taken from the backend's
 * registers.h. The tests of address spaces and mappings are in table_test.c,
 * those of devices in context_test.c, those of fault records in fault_test.c and
 * those of functions that are passed through in pass_through_test.c.
 */

#include "model.h"
#include <stdio.h>
#include <string.h>

// Register offsets and global status bits.
#define __CAP    0x08U
#define __ECAP   0x10U
#define __GCMD   0x18U
#define __GSTS   0x1CU
#define __RTADDR 0x20U
#define __FSTS   0x34U
#define __FECTL  0x38U
#define __PMEN   0x64U
#define __IQA    0x90U
#define __TES    0x80000000U
#define __RTPS   0x40000000U
#define __QIES   0x04000000U
#define __IRES   0x02000000U
#define __CFIS   0x00800000U
#define __EPM    0x80000000U
#define __PRS    0x00000001U

// A time step that uses up the 100 ms budget in ten timer reads.
#define __SLOW_STEP 10000000ULL

static uint32_t __Status(void) { return g_vtdModel.Registers[__GSTS / 4U]; }

static VTDUnit_t*
__Create(void)
{
    VTDDescription_t description = VTDModelDescription();
    VTDUnit_t*       unit = NULL;

    assert(VTDUnitCreate(&description, &unit) == OS_EOK && unit != NULL);
    return unit;
}

static void
__BeginDeadline(DMAIOMMUDeadline_t* deadline)
{
    assert(DMAIOMMUDeadlineBegin(DMA_IOMMU_WAIT_MAX_NS, deadline) == OS_EOK);
}

// Probe reads the QEMU defaults and writes nothing.
static void
__ProbeDefaults(void)
{
    const DMAIOMMUReservedRange_t* ranges = NULL;
    VTDUnit_t*                     unit;
    uint64_t                       limit;
    uint32_t                       count = 77;

    VTDModelBegin(false);
    unit = __Create();
    assert(g_vtdModel.Writes == 0 && unit->Version == 0x10U);
    assert(unit->TableLevels == 4 && unit->TableBits == 48);
    assert(unit->AddressLimit == 0xFFFFFFFFFFFFULL && unit->PhysicalLimit == 0xFFFFFFFFFFFFULL);
    assert(unit->DomainCount == 65536 && unit->FaultRecordCount == 1 && unit->FaultRecordOffset == 0x220);
    assert(!unit->CoherentWalks && !unit->CachingMode && unit->DrainReads && unit->DrainWrites);
    assert(DMAIOMMUUnitGetAddressLimit(VTDUnitGetBackend(unit), &limit) == OS_EOK);
    assert(limit == 0xFFFFFFFFFFFFULL);
    assert(VTDUnitGetBackend(NULL) == NULL);

    // The unit keeps one range out of its address spaces: the interrupt
    // address range.
    assert(DMAIOMMUUnitGetReservedRanges(VTDUnitGetBackend(unit), &ranges, &count) == OS_EOK);
    assert(count == 1 && ranges[0].First == 0xFEE00000ULL && ranges[0].Last == 0xFEEFFFFFULL);

    // A unit that never started is freed without the clock and without a write.
    g_vtdModel.Clock = false;
    assert(VTDUnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert(g_vtdModel.Writes == 0);
    VTDModelEnd();
}

// Each refusal of D3, and the two checks of the capability values, gives
// OS_ENOTSUPPORTED with its own error line and no register write.
static void
__ProbeRejections(void)
{
    const struct {
        uint64_t    CapabilityClear;
        uint64_t    CapabilitySet;
        uint64_t    ExtendedClear;
        uint64_t    ExtendedSet;
        bool        NoCacheFlush;
        const char* Reason;
    } cases[] = {
        { 0, 0, 0x2, 0, false, "no invalidation queue" },
        { 0x6ULL << 8, 0, 0, 0, false, "neither 3 nor 4 level" },
        { 0, 0x10, 0, 0, false, "write buffer flushes" },
        { 0, 0x7, 0, 0, false, "domain count field of 7" },
        { 0, 0x3FFULL << 24, 0, 0, false, "outside the register window" },
        { 0, 0xFFULL << 40, 0, 0, false, "outside the register window" },
        { 0, UINT64_MAX, 0, UINT64_MAX, false, "read as all ones" },
        { 0, 0, 0, 0, true, "no clflush and mfence" },
    };
    VTDDescription_t description;
    VTDUnit_t*       unit;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        VTDModelBegin(false);
        VTDModelSet64(__CAP, (VTDModelGet64(__CAP) & ~cases[i].CapabilityClear) | cases[i].CapabilitySet);
        VTDModelSet64(__ECAP, (VTDModelGet64(__ECAP) & ~cases[i].ExtendedClear) | cases[i].ExtendedSet);
        g_noCacheFlush = cases[i].NoCacheFlush;
        description = VTDModelDescription();
        unit = NULL;
        assert(VTDUnitCreate(&description, &unit) == OS_ENOTSUPPORTED);
        assert(unit == NULL && g_vtdModel.Writes == 0 && g_heapCount == 0);
        assert(strstr(g_firstError, cases[i].Reason) != NULL);
        VTDModelEnd();
    }

    // The last fault record may end exactly at the end of the window:
    // offset 0xFF0, one record of 16 bytes.
    VTDModelBegin(false);
    VTDModelSet64(__CAP, (VTDModelGet64(__CAP) & ~(0x3FFULL << 24)) | (0xFFULL << 24));
    unit = __Create();
    assert(unit->FaultRecordOffset == 0xFF0);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();

    // A unit with coherent walks needs no clflush.
    VTDModelBegin(false);
    VTDModelSet64(__ECAP, VTDModelGet64(__ECAP) | 1U);
    g_noCacheFlush = true;
    unit = __Create();
    assert(unit->CoherentWalks);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Table depth, address limits, domain count and the switches of the
// capability registers.
static void
__ProbeChoices(void)
{
    const uint64_t widthMask = (0x6ULL << 8) | (0x3FULL << 16);
    const struct {
        uint64_t Tables;       // SAGAW bits 2 (39-bit) and 4 (48-bit), shifted to bit 8.
        uint32_t WidestBits;   // MGAW + 1.
        uint8_t  HostBits;
        uint32_t Levels;
        uint64_t AddressLimit;
        uint64_t PhysicalLimit;
    } cases[] = {
        { 0x2ULL << 8, 39, 48, 3, 0x7FFFFFFFFFULL, 0xFFFFFFFFFFFFULL },
        { 0x6ULL << 8, 39, 48, 4, 0x7FFFFFFFFFULL, 0xFFFFFFFFFFFFULL },
        { 0x4ULL << 8, 57, 39, 4, 0xFFFFFFFFFFFFULL, 0x7FFFFFFFFFULL },
        { 0x6ULL << 8, 48, 64, 4, 0xFFFFFFFFFFFFULL, UINT64_MAX },
        { 0x2ULL << 8, 48, 12, 3, 0x7FFFFFFFFFULL, 0xFFFULL },
    };
    VTDDescription_t description;
    VTDUnit_t*       unit;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        VTDModelBegin(false);
        VTDModelSet64(__CAP, (VTDModelGet64(__CAP) & ~widthMask) | cases[i].Tables |
                             ((uint64_t)(cases[i].WidestBits - 1U) << 16));
        description = VTDModelDescription();
        description.HostAddressWidth = cases[i].HostBits;
        unit = NULL;
        assert(VTDUnitCreate(&description, &unit) == OS_EOK);
        assert(unit->TableLevels == cases[i].Levels && unit->TableBits == (cases[i].Levels == 4 ? 48U : 39U));
        assert(unit->AddressLimit == cases[i].AddressLimit && unit->PhysicalLimit == cases[i].PhysicalLimit);
        assert(VTDUnitDestroy(&unit) == OS_EOK);
        VTDModelEnd();
    }

    // Caching mode on, no draining, 16 domain IDs, four fault records.
    VTDModelBegin(false);
    VTDModelSet64(__CAP, (VTDModelGet64(__CAP) & ~((3ULL << 54) | 7ULL | (0xFFULL << 40))) |
                         0x80U | (3ULL << 40));
    unit = __Create();
    assert(unit->CachingMode && !unit->DrainReads && !unit->DrainWrites);
    assert(unit->DomainCount == 16 && unit->FaultRecordCount == 4);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Arguments and descriptions that are wrong, and failed allocations.
static void
__CreateFailures(void)
{
    const struct { uint64_t Base; uint64_t Length; uint8_t HostBits; const char* Reason; } windows[] = {
        { 0, 0x1000, 48, "invalid register window" },
        { 0xFED90800ULL, 0x1000, 48, "invalid register window" },
        { 0xFED90000ULL, 0x800, 48, "invalid register window" },
        { 0xFFFFFFFFFFFFF000ULL, 0x2000, 48, "invalid register window" },
        { 0xFED90000ULL, 0x1000, 11, "invalid host address width" },
        { 0xFED90000ULL, 0x1000, 65, "invalid host address width" },
    };
    VTDDescription_t description;
    VTDUnit_t*       unit = NULL;
    VTDUnit_t*       other;

    VTDModelBegin(false);
    description = VTDModelDescription();
    assert(VTDUnitCreate(NULL, &unit) == OS_EINVALPARAMS);
    assert(VTDUnitCreate(&description, NULL) == OS_EINVALPARAMS);
    for (size_t i = 0; i < sizeof(windows) / sizeof(windows[0]); i++) {
        description.RegisterBase = windows[i].Base;
        description.RegisterLength = windows[i].Length;
        description.HostAddressWidth = windows[i].HostBits;
        g_firstError[0] = '\0';
        assert(VTDUnitCreate(&description, &unit) == OS_EINVALPARAMS && unit == NULL);
        assert(strstr(g_firstError, windows[i].Reason) != NULL && g_heapCount == 0);
    }

    description = VTDModelDescription();
    g_failRegisters = true;
    assert(VTDUnitCreate(&description, &unit) == OS_EOOM && unit == NULL);
    g_failRegisters = false;
    for (int i = 0; i < 3; i++) {
        // The allocations are the unit record, the domain ID bitmap and the
        // generic unit, in this order.
        g_failHeapAfter = i;
        assert(VTDUnitCreate(&description, &unit) == OS_EOOM && unit == NULL);
        assert(g_heapCount == 0);
    }
    g_failHeapAfter = -1;
    unit = __Create();
    other = unit;
    assert(VTDUnitCreate(&description, &other) == OS_EBUSY && other == unit);
    assert(g_vtdModel.Writes == 0);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    assert(VTDUnitDestroy(&unit) == OS_EOK && VTDUnitDestroy(NULL) == OS_EOK);
    assert(VTDUnitStart(NULL) == OS_EINVALPARAMS);
    VTDModelEnd();
}

// A full start and teardown. Firmware left a fault record and two fault
// status bits, which the start clears. Global commands take effect two reads
// after they are written.
static void
__StartAndDestroy(bool coherent, bool cached)
{
    VTDUnit_t* unit;
    uint32_t   writes;

    VTDModelBegin(cached);
    if (coherent) {
        VTDModelSet64(__ECAP, VTDModelGet64(__ECAP) | 1U);
    }
    g_vtdModel.StatusDelay = 2;
    g_vtdModel.Registers[(0x220U + 12U) / 4U] = 0x80000000U;
    g_vtdModel.Registers[__FSTS / 4U] = 0x11U;
    unit = VTDModelStart();
    assert(DMAIOMMUUnitBaseIsReady(&unit->Base) && unit->StartProgress == VTDStartupComplete);
    assert(__Status() == (__TES | __RTPS | __QIES));
    assert(g_vtdModel.Registers[__FECTL / 4U] == 0x80000000U);
    assert(g_vtdModel.Registers[(0x220U + 12U) / 4U] == 0 && g_vtdModel.Registers[__FSTS / 4U] == 0);
    assert(VTDModelGet64(__RTADDR) == unit->RootTable.PhysicalAddress);
    assert(VTDModelGet64(__IQA) == unit->Queue.PhysicalAddress);
    assert(g_vtdModel.Caches.ContextGlobal == 1 && g_vtdModel.Caches.IOTLBGlobal == 1);
    assert(g_vtdModel.Caches.LastIOTLB == 0xD2U && g_vtdModel.Queue.Waits == 1);
    assert(g_vtdModel.CommandWrites == 3 && g_cacheFlushes == (coherent ? 0U : 1U));

    // A second start of a healthy unit writes nothing.
    writes = g_vtdModel.Writes;
    assert(VTDUnitStart(unit) == OS_EOK && g_vtdModel.Writes == writes);

    assert(VTDUnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert((__Status() & (__TES | __QIES)) == 0 && g_vtdModel.CommandWrites == 5);
    assert(g_vtdModel.Caches.ContextGlobal == 2 && g_vtdModel.Queue.Waits == 2);
    assert(g_unmaps == 1 && g_releases == 1);
    VTDModelEnd();
}

// A unit that firmware left with translation, interrupt remapping or the
// queue on is refused before the pool is taken, and nothing is written.
static void
__FirmwareLeftOn(void)
{
    const struct { uint32_t Status; const char* Reason; } cases[] = {
        { __TES, "translation on" },
        { __IRES, "interrupt remapping on" },
        { __QIES, "invalidation queue on" },
    };
    VTDUnit_t* unit;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        VTDModelBegin(false);
        g_vtdModel.Registers[__GSTS / 4U] = cases[i].Status;
        unit = __Create();
        assert(VTDUnitStart(unit) == OS_ENOTSUPPORTED);
        assert(strstr(g_firstError, cases[i].Reason) != NULL);
        assert(g_vtdModel.Writes == 0 && unit->Base.Memory.State == DMAIOMMUMemoryEmpty);
        assert(VTDUnitStart(unit) == OS_ECANCELLED);
        g_vtdModel.Clock = false;
        assert(VTDUnitDestroy(&unit) == OS_EOK && unit == NULL);
        assert(g_vtdModel.Writes == 0 && __Status() == cases[i].Status);
        VTDModelEnd();
    }
}

// What VTDReadFirmwareState answers for each thing firmware can leave on. It
// writes nothing, and it works for a unit that VTDUnitCreate refuses.
static void
__FirmwareState(void)
{
    const struct { uint32_t Status; uint32_t Protected; enum VTDFirmwareState State; } cases[] = {
        { 0, 0, VTDFirmwareIdle },
        // The root pointer and other status bits turn nothing on by themselves.
        { __RTPS | 0x01800000U, 0, VTDFirmwareIdle },
        // Reserved bits of the protected memory register do not count.
        { 0, 0x7FFFFFFEU, VTDFirmwareIdle },
        { __QIES, 0, VTDFirmwareInUse },
        { __IRES, 0, VTDFirmwareInUse },
        { 0, __EPM, VTDFirmwareInUse },
        { 0, __PRS, VTDFirmwareInUse },
        { 0, UINT32_MAX, VTDFirmwareInUse },
        { __TES, 0, VTDFirmwareTranslating },
        { __TES | __RTPS | __QIES | __IRES, __EPM | __PRS, VTDFirmwareTranslating },
    };
    VTDDescription_t    description = VTDModelDescription();
    VTDFirmwareReport_t report;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        VTDModelBegin(false);
        VTDModelSet64(__ECAP, 0);
        g_vtdModel.Registers[__GSTS / 4U] = cases[i].Status;
        g_vtdModel.Registers[__PMEN / 4U] = cases[i].Protected;
        memset(&report, 0xA5, sizeof(report));
        assert(VTDReadFirmwareState(&description, &report) == OS_EOK);
        assert(report.State == cases[i].State && report.GlobalStatus == cases[i].Status);
        assert(report.TranslationOn == ((cases[i].Status & __TES) != 0));
        assert(report.QueueOn == ((cases[i].Status & __QIES) != 0));
        assert(report.RemappingOn == ((cases[i].Status & __IRES) != 0));
        assert(report.ProtectedMemoryOn == ((cases[i].Protected & (__EPM | __PRS)) != 0));
        assert(g_vtdModel.Writes == 0 && g_heapCount == 0 && g_firstError[0] == '\0');
        VTDModelEnd();
    }
}

// The abilities in the report, for the values of QEMU, for each bit on its own
// and for registers of all ones. The state of the unit does not depend on them,
// and nothing is written or refused.
static void
__FirmwareAbilities(void)
{
    enum { NONE = 0, QUEUE = 1, LEVELS3 = 2, LEVELS4 = 4, FLUSH = 8, PASS = 16, READS = 32, WRITES = 64 };
    const struct { uint64_t Capability; uint64_t Extended; uint32_t Abilities; bool Valid; } cases[] = {
        { VTD_MODEL_CAPABILITY, VTD_MODEL_EXTENDED_CAPABILITY,
          QUEUE | LEVELS3 | LEVELS4 | PASS | READS | WRITES, true },
        { 0,                  0,                NONE,    true },
        { 0,                  0x2ULL,           QUEUE,   true },
        { 0,                  0x40ULL,          PASS,    true },
        { 0,                  ~0x42ULL,         NONE,    true },
        { 0x200ULL,           0,                LEVELS3, true },
        { 0x400ULL,           0,                LEVELS4, true },
        { 0x10ULL,            0,                FLUSH,   true },
        { 0x0080000000000000ULL, 0,             READS,   true },
        { 0x0040000000000000ULL, 0,             WRITES,  true },
        { ~0x00C0000000000610ULL, 0,            NONE,    true },
        // One register of all ones is a value. Two mean that no unit answers.
        { UINT64_MAX,         0,                LEVELS3 | LEVELS4 | FLUSH | READS | WRITES, true },
        { 0,                  UINT64_MAX,       QUEUE | PASS, true },
        { UINT64_MAX,         UINT64_MAX,       NONE,    false },
    };
    VTDDescription_t    description = VTDModelDescription();
    VTDFirmwareReport_t report;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uint32_t abilities;

        VTDModelBegin(false);
        VTDModelSet64(__CAP, cases[i].Capability);
        VTDModelSet64(__ECAP, cases[i].Extended);
        memset(&report, 0xA5, sizeof(report));
        assert(VTDReadFirmwareState(&description, &report) == OS_EOK);
        assert(report.State == VTDFirmwareIdle && report.GlobalStatus == 0);
        assert(report.Capability == cases[i].Capability && report.ExtendedCapability == cases[i].Extended);
        abilities = (report.HasQueue ? QUEUE : 0) | (report.Walks3Levels ? LEVELS3 : 0) |
                    (report.Walks4Levels ? LEVELS4 : 0) | (report.NeedsBufferFlush ? FLUSH : 0) |
                    (report.PassesThrough ? PASS : 0) | (report.DrainsReads ? READS : 0) |
                    (report.DrainsWrites ? WRITES : 0);
        assert(abilities == cases[i].Abilities && report.CapabilitiesValid == cases[i].Valid);
        assert(g_vtdModel.Writes == 0 && g_heapCount == 0 && g_firstError[0] == '\0');
        VTDModelEnd();
    }
}

// VTDReadFirmwareState refuses missing arguments, a description that is wrong,
// a window that can't be mapped and a status register of all ones. The output
// keeps its value.
static void
__FirmwareStateFailures(void)
{
    VTDDescription_t    description = VTDModelDescription();
    VTDFirmwareReport_t report;
    VTDFirmwareReport_t before;

    memset(&report, 0xA5, sizeof(report));
    memset(&before, 0xA5, sizeof(before));
    VTDModelBegin(false);
    assert(VTDReadFirmwareState(NULL, &report) == OS_EINVALPARAMS);
    assert(VTDReadFirmwareState(&description, NULL) == OS_EINVALPARAMS);
    assert(strstr(g_lastError, "missing description") != NULL);

    description.RegisterLength = 0x800;
    assert(VTDReadFirmwareState(&description, &report) == OS_EINVALPARAMS);
    assert(strstr(g_lastError, "invalid register window") != NULL);

    description = VTDModelDescription();
    g_failRegisters = true;
    assert(VTDReadFirmwareState(&description, &report) == OS_EOOM);
    assert(strstr(g_lastError, "mapping registers") != NULL);
    g_failRegisters = false;

    g_vtdModel.Registers[__GSTS / 4U] = UINT32_MAX;
    assert(VTDReadFirmwareState(&description, &report) == OS_ENOTSUPPORTED);
    assert(strstr(g_lastError, "reads as all ones") != NULL);
    assert(memcmp(&report, &before, sizeof(report)) == 0 && g_vtdModel.Writes == 0);
    VTDModelEnd();
}

// Failures before the first register write: no clock, a failed allocation
// of the pool, a failed mapping of the pool.
static void
__PreWriteFailures(void)
{
    VTDUnit_t* unit;

    for (int i = 0; i < 3; i++) {
        VTDModelBegin(false);
        unit = __Create();
        if (i == 0) g_vtdModel.Clock = false;
        if (i == 1) g_failHeapAfter = 0;
        if (i == 2) g_failMap = true;
        assert(VTDUnitStart(unit) != OS_EOK);
        // The budget begins after the pool is taken. Without a clock it
        // cannot begin, so the pages are allocated and nothing is written.
        if (i == 0) {
            assert(unit->Base.Memory.State == DMAIOMMUMemoryReady);
            assert(unit->RootTable.Length != 0 && unit->Queue.Length != 0 && unit->QueueStatus.Length != 0);
        }
        g_failHeapAfter = -1;
        g_failMap = false;
        assert(VTDUnitStart(unit) == OS_ECANCELLED);
        g_vtdModel.Clock = false;
        assert(VTDUnitDestroy(&unit) == OS_EOK && unit == NULL);
        assert(g_vtdModel.Writes == 0);
        if (i == 0) assert(g_unmaps == 1 && g_releases == 1);
        VTDModelEnd();
    }
}

// A status bit that never follows its command: the start fails at that
// step with translation off, and teardown cleans up once the bit follows.
static void
__StatusTimeouts(void)
{
    const struct { uint32_t Status; const char* Step; } cases[] = {
        { __QIES, "turning the queue on" },
        { __RTPS, "setting the root table" },
        { __TES, "turning translation on" },
    };
    VTDUnit_t* unit;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        VTDModelBegin(false);
        unit = __Create();
        g_vtdModel.HeldStatus = cases[i].Status;
        g_vtdModel.TimeStep = __SLOW_STEP;
        assert(VTDUnitStart(unit) == OS_ETIMEOUT);
        assert(strstr(g_firstError, cases[i].Step) != NULL);
        assert((__Status() & __TES) == 0 && !DMAIOMMUUnitBaseIsReady(&unit->Base));
        assert(VTDUnitStart(unit) == OS_ECANCELLED);

        // The command is still on its way when teardown begins. Teardown
        // must wait for it before it writes the next one.
        g_vtdModel.HeldStatus = 0;
        g_vtdModel.RemainingReads = 3;
        g_vtdModel.TimeStep = 1000;
        assert(VTDUnitDestroy(&unit) == OS_EOK && unit == NULL);
        assert((__Status() & (__TES | __QIES)) == 0);
        VTDModelEnd();
    }
}

// The unit reads no queue entry: the start fails at the global invalidations
// and translation stays off. Teardown lets the queue finish before it turns
// the queue off, and does not submit the start batch again.
static void
__StartQueueTimeout(void)
{
    VTDUnit_t* unit;
    uint32_t   tailWrites;

    VTDModelBegin(false);
    unit = __Create();
    g_vtdModel.Queue.HoldEntries = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    assert(VTDUnitStart(unit) == OS_ETIMEOUT);
    assert(strstr(g_firstError, "the global invalidations") != NULL);
    assert((__Status() & __TES) == 0 && unit->StartupBatch.State == VTDBatchSubmitted);
    tailWrites = g_vtdModel.TailWrites;
    g_vtdModel.Queue.HoldEntries = false;
    g_vtdModel.TimeStep = 1000;
    assert(VTDUnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert(g_vtdModel.TailWrites == tailWrites + 1U && g_vtdModel.Queue.Waits == 2);
    assert(g_vtdModel.Caches.ContextGlobal == 2 && (__Status() & (__TES | __QIES)) == 0);
    VTDModelEnd();
}

// The unit refuses the first queue entry. The start fails, the unit fails,
// and its memory stays allocated.
static void
__PinnedStartQueueError(void)
{
    VTDUnit_t* unit;

    VTDModelBegin(false);
    unit = __Create();
    g_vtdModel.Queue.RefuseEntry = 1;
    assert(VTDUnitStart(unit) == OS_ECANCELLED);
    assert(strstr(g_firstError, "queue error") != NULL);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && (__Status() & __TES) == 0);
    assert(VTDUnitDestroy(&unit) == OS_ECANCELLED && unit != NULL);
    assert(g_unmaps == 0 && g_releases == 0);
}

// Teardown timeouts at each step, and failures of the pool release, each
// followed by a retry that goes on from where the last call stopped.
static void
__CleanupRetries(void)
{
    VTDUnit_t* unit;
    uint32_t   commands;
    uint32_t   tailWrites;

    VTDModelBegin(false);
    unit = VTDModelStart();
    g_vtdModel.TimeStep = __SLOW_STEP;
    g_vtdModel.HeldStatus = __TES;
    assert(VTDUnitDestroy(&unit) == OS_ETIMEOUT && unit != NULL);
    assert(strstr(g_firstError, "turning translation off") != NULL);
    assert(g_unmaps == 0 && g_releases == 0);

    commands = g_vtdModel.CommandWrites;
    g_vtdModel.HeldStatus = 0;
    g_vtdModel.Queue.HoldWaits = true;
    assert(VTDUnitDestroy(&unit) == OS_ETIMEOUT);
    assert(strstr(g_lastError, "the last queue wait") != NULL);
    assert(g_vtdModel.CommandWrites == commands && (__Status() & __TES) == 0);

    tailWrites = g_vtdModel.TailWrites;
    g_vtdModel.Queue.HoldWaits = false;
    g_vtdModel.HeldStatus = __QIES;
    assert(VTDUnitDestroy(&unit) == OS_ETIMEOUT);
    assert(strstr(g_lastError, "turning the queue off") != NULL);
    assert(g_vtdModel.TailWrites == tailWrites && g_vtdModel.CommandWrites == commands + 1U);

    g_vtdModel.HeldStatus = 0;
    g_failUnmap = true;
    assert(VTDUnitDestroy(&unit) == OS_ETIMEOUT && g_unmaps == 1 && g_releases == 0);
    g_failUnmap = false;
    g_failRelease = true;
    assert(VTDUnitDestroy(&unit) == OS_EBUSY && g_unmaps == 2);
    g_failRelease = false;
    assert(VTDUnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert(g_unmaps == 2 && g_releases == 2 && g_vtdModel.CommandWrites == commands + 1U);
    VTDModelEnd();
}

// The budget begins after the pool is taken. A pool allocation that takes
// twice the whole budget does not fail the start.
static void
__SlowPoolAllocation(void)
{
    VTDUnit_t* unit;

    VTDModelBegin(false);
    unit = __Create();
    g_vtdModel.AllocationDelayNs = 2 * DMA_IOMMU_WAIT_MAX_NS;
    assert(VTDUnitStart(unit) == OS_EOK && __Status() == (__TES | __RTPS | __QIES));
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A failure reported by the generic DMA layer stops later starts, and leaves
// teardown possible, because the queue can still be trusted.
static void
__GenericFailure(void)
{
    VTDUnit_t* unit;

    VTDModelBegin(false);
    unit = VTDModelStart();
    DMAIOMMUUnitFail(VTDUnitGetBackend(unit), OS_EDEVFAULT);
    assert(VTDUnitStart(unit) == OS_ECANCELLED && !DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    assert(VTDUnitDestroy(&unit) == OS_EOK && unit == NULL);
    assert((__Status() & (__TES | __QIES)) == 0);
    VTDModelEnd();
}

// Calls VTDUnitStop as the power system call does: with the unit mutex held by
// a core that never releases it, and with no heap. The fixture stops the test
// at a second lock of the mutex and at an allocation. The unit's record must
// come out unchanged.
static oserr_t
__StopWithMutexHeld(
    _In_ VTDUnit_t* unit)
{
    static VTDUnit_t before;
    oserr_t          status;

    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
    g_noHeap = true;
    memcpy(&before, unit, sizeof(before));
    status = VTDUnitStop(unit);
    assert(memcmp(&before, unit, sizeof(before)) == 0);
    g_noHeap = false;
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
    return status;
}

// Turns translation on again behind the backend's back, so a case can stop
// the unit once more or destroy it. The backend still takes the unit as
// started.
static void
__RestoreTranslation(void)
{
    assert(!g_vtdModel.CommandPending);
    g_vtdModel.Registers[__GSTS / 4U] |= __TES;
}

// The stop writes the command register once. Everything else that is on stays
// on, and the one-shot bits (the status register still shows the root pointer
// bit from the start) are not written back. It waits for the status bit, which
// follows five reads later, and logs one line. A second call finds translation
// off, writes nothing and logs nothing.
static void
__Stop(void)
{
    VTDUnit_t* unit;
    uint32_t   writes;
    uint32_t   commands;

    VTDModelBegin(false);
    unit = VTDModelStart();
    g_vtdModel.Registers[__GSTS / 4U] |= __IRES | __CFIS;
    g_vtdModel.StatusDelay = 5;
    writes = g_vtdModel.Writes;
    commands = g_vtdModel.CommandWrites;
    g_debugLines = 0;
    assert(__StopWithMutexHeld(unit) == OS_EOK);
    assert(g_vtdModel.Writes == writes + 1U && g_vtdModel.CommandWrites == commands + 1U);
    assert(g_vtdModel.Registers[__GCMD / 4U] == (__QIES | __IRES | __CFIS));
    assert(__Status() == (__RTPS | __QIES | __IRES | __CFIS));
    assert(g_debugLines == 1 && g_firstError[0] == '\0');
    assert(strcmp(g_lastDebug, "VTDUnitStop: unit at fed90000 no longer translates") == 0);

    assert(__StopWithMutexHeld(unit) == OS_EOK);
    assert(g_vtdModel.Writes == writes + 1U && g_debugLines == 1);

    g_vtdModel.Registers[__GSTS / 4U] &= ~(__IRES | __CFIS);
    __RestoreTranslation();
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Another core can halt in the middle of any call for the unit. Whatever step
// and pending command its record holds, and with an error in the queue, a unit
// that translates is turned off.
static void
__StopIgnoresRecord(void)
{
    VTDUnit_t*            unit;
    enum VTDStartProgress start;
    uint32_t              commands;

    VTDModelBegin(false);
    unit = VTDModelStart();
    start = unit->StartProgress;
    g_vtdModel.StatusDelay = 3;
    g_vtdModel.Registers[__FSTS / 4U] |= 0x10U;
    for (int progress = VTDNoWrites; progress <= VTDStartupComplete; progress++) {
        for (int close = VTDCloseInitial; close <= VTDCloseHardwareStopped; close++) {
            unit->StartProgress = (enum VTDStartProgress)progress;
            unit->CloseProgress = (enum VTDCloseProgress)close;
            unit->PendingStatusMask = __QIES;
            unit->PendingStatusValue = 0;
            commands = g_vtdModel.CommandWrites;
            assert(__StopWithMutexHeld(unit) == OS_EOK);
            assert(g_vtdModel.CommandWrites == commands + 1U && (__Status() & __TES) == 0);
            __RestoreTranslation();
        }
    }
    assert(g_firstError[0] == '\0' && !DMAIOMMUUnitBaseIsUnreliable(&unit->Base));

    unit->StartProgress = start;
    unit->CloseProgress = VTDCloseInitial;
    unit->PendingStatusMask = 0;
    g_vtdModel.Registers[__FSTS / 4U] = 0;
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Stops that fail, and units that do not translate.
static void
__StopFailures(void)
{
    VTDUnit_t* unit;
    uint64_t   before;
    uint32_t   commands;

    // The status bit never follows: the call gives up after 100 ms. The command
    // was written once, and no line says that translation is off.
    VTDModelBegin(false);
    unit = VTDModelStart();
    g_vtdModel.HeldStatus = __TES;
    g_vtdModel.TimeStep = __SLOW_STEP;
    g_debugLines = 0;
    commands = g_vtdModel.CommandWrites;
    before = g_vtdModel.Now;
    assert(__StopWithMutexHeld(unit) == OS_ETIMEOUT);
    assert(g_vtdModel.CommandWrites == commands + 1U && g_debugLines == 0);
    assert(g_vtdModel.Now - before >= 100000000ULL);
    assert(g_vtdModel.Now - before <= 100000000ULL + 2U * __SLOW_STEP);

    // The command is still on its way. Let it take effect.
    g_vtdModel.HeldStatus = 0;
    g_vtdModel.TimeStep = 1000;
    VTDModelAdvance();
    assert((__Status() & __TES) == 0);
    __RestoreTranslation();

    // Without a clock there is no wait, but the unit still gets the command.
    g_vtdModel.Clock = false;
    commands = g_vtdModel.CommandWrites;
    assert(__StopWithMutexHeld(unit) == OS_ENOTSUPPORTED);
    assert(g_vtdModel.CommandWrites == commands + 1U && g_debugLines == 0);
    g_vtdModel.Clock = true;
    VTDModelAdvance();
    assert((__Status() & __TES) == 0);
    __RestoreTranslation();
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();

    // A unit that was only probed gets no write and no line.
    VTDModelBegin(false);
    unit = __Create();
    g_debugLines = 0;
    assert(__StopWithMutexHeld(unit) == OS_EOK);
    assert(g_vtdModel.Writes == 0 && g_debugLines == 0);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    assert(VTDUnitStop(NULL) == OS_EINVALPARAMS);
    VTDModelEnd();

    // A start that failed before translation went on leaves the queue on. The
    // stop does not touch it.
    VTDModelBegin(false);
    unit = __Create();
    g_vtdModel.HeldStatus = __RTPS;
    g_vtdModel.TimeStep = __SLOW_STEP;
    assert(VTDUnitStart(unit) == OS_ETIMEOUT);
    g_vtdModel.HeldStatus = 0;
    g_vtdModel.TimeStep = 1000;
    commands = g_vtdModel.CommandWrites;
    assert(__StopWithMutexHeld(unit) == OS_EOK);
    assert(g_vtdModel.CommandWrites == commands && (__Status() & __QIES) != 0);
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

void
VTDUnitTests(void)
{
    __ProbeDefaults();
    __ProbeRejections();
    __ProbeChoices();
    __CreateFailures();
    __StartAndDestroy(false, false);
    __StartAndDestroy(true, true);
    __FirmwareLeftOn();
    __FirmwareState();
    __FirmwareAbilities();
    __FirmwareStateFailures();
    __PreWriteFailures();
    __StatusTimeouts();
    __StartQueueTimeout();
    VTDModelPinned(__PinnedStartQueueError);
    __CleanupRetries();
    __SlowPoolAllocation();
    __GenericFailure();
    __Stop();
    __StopIgnoresRecord();
    __StopFailures();
}

// The words of each prepared batch, and the model's view of them.
static void
__BatchEncodings(void)
{
    DMAIOMMUDeadline_t deadline;
    VTDBatch_t         batch;
    VTDUnit_t*         unit;

    VTDModelBegin(false);
    unit = VTDModelStart();
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));

    VTDQueueBatchPrepareGlobal(unit, &batch);
    assert(batch.Count == 2 && batch.State == VTDBatchPrepared);
    assert(batch.Descriptors[0].Words[0] == 0x11U && batch.Descriptors[0].Words[1] == 0);
    assert(batch.Descriptors[1].Words[0] == 0xD2U && batch.Descriptors[1].Words[1] == 0);

    VTDQueueBatchPrepareDomain(unit, &batch, 5);
    assert(batch.Count == 1 && batch.Descriptors[0].Words[0] == 0x500E2ULL);

    VTDQueueBatchPrepareDevice(unit, &batch, 0x0108, 5, 5);
    assert(batch.Count == 2);
    assert(batch.Descriptors[0].Words[0] == 0x0000010800050031ULL && batch.Descriptors[0].Words[1] == 0);
    assert(batch.Descriptors[1].Words[0] == 0x500E2ULL && batch.Descriptors[1].Words[1] == 0);
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batch, &deadline) == OS_EOK && batch.State == VTDBatchComplete);
    assert(g_vtdModel.Caches.ContextDevice == 1 && g_vtdModel.Caches.LastContext == 0x0000010800050031ULL);
    assert(g_vtdModel.Caches.IOTLBDomain == 1 && g_vtdModel.Caches.LastIOTLB == 0x500E2ULL);

    // The domain ID of the context cache entry is its own field: domain 0
    // there, domain 5 in the IOTLB entry.
    VTDQueueBatchPrepareDevice(unit, &batch, 0x0108, 0, 5);
    assert(batch.Descriptors[0].Words[0] == 0x0000010800000031ULL);
    assert(batch.Descriptors[1].Words[0] == 0x500E2ULL);

    // Invalid batches are refused before anything is submitted.
    batch.Count = 0;
    assert(VTDQueueBatchRun(unit, &batch, &deadline) == OS_EINVALPARAMS);
    batch.Count = 3;
    assert(VTDQueueBatchRun(unit, &batch, &deadline) == OS_EINVALPARAMS);

    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();

    // A unit that drains only writes gets bit 6 and never bit 7.
    VTDModelBegin(false);
    VTDModelSet64(__CAP, VTDModelGet64(__CAP) & ~(1ULL << 55));
    unit = VTDModelStart();
    assert(g_vtdModel.Caches.LastIOTLB == 0x52U);
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
    VTDQueueBatchPrepareDomain(unit, &batch, 0xFFFF);
    assert(batch.Descriptors[0].Words[0] == 0xFFFF0062ULL);
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batch, &deadline) == OS_EOK);
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();

    // A unit that never started has no queue.
    VTDModelBegin(false);
    unit = __Create();
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
    VTDQueueBatchPrepareDomain(unit, &batch, 1);
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batch, &deadline) == OS_EINVALPARAMS);
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// A batch that timed out stays submitted, and its retry only waits. Other
// batches can run and wrap the queue in between. After the wrap every status
// word was written once, and a held wait still times out.
static void
__TimeoutAndRetry(void)
{
    DMAIOMMUDeadline_t deadline;
    VTDBatch_t         first;
    VTDBatch_t         other;
    VTDUnit_t*         unit;
    uint64_t           end;
    uint32_t           tailWrites;

    VTDModelBegin(false);
    unit = VTDModelStart();
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
    g_noHeap = true;
    g_vtdModel.Queue.HoldWaits = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    VTDQueueBatchPrepareDomain(unit, &first, 5);
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &first, &deadline) == OS_ETIMEOUT);
    assert(first.State == VTDBatchSubmitted && !DMAIOMMUUnitBaseIsUnreliable(&unit->Base));
    end = first.EndPosition;
    tailWrites = g_vtdModel.TailWrites;
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &first, &deadline) == OS_ETIMEOUT);
    assert(g_vtdModel.TailWrites == tailWrites && first.EndPosition == end);

    g_vtdModel.Queue.HoldWaits = false;
    g_vtdModel.TimeStep = 1000;
    for (int i = 0; i < 600; i++) {
        VTDQueueBatchPrepareDevice(unit, &other, (uint16_t)i, 7, 7);
        __BeginDeadline(&deadline);
        assert(VTDQueueBatchRun(unit, &other, &deadline) == OS_EOK);
    }
    tailWrites = g_vtdModel.TailWrites;
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &first, &deadline) == OS_EOK);
    assert(first.State == VTDBatchComplete && g_vtdModel.TailWrites == tailWrites);

    g_vtdModel.Queue.HoldWaits = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    VTDQueueBatchPrepareDomain(unit, &other, 9);
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &other, &deadline) == OS_ETIMEOUT);
    g_vtdModel.Queue.HoldWaits = false;
    g_vtdModel.TimeStep = 1000;
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &other, &deadline) == OS_EOK);

    g_noHeap = false;
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// The unit reads nothing while batches are submitted. 127 batches of two
// entries fill 254 of the 255 entries the queue may hold, and the next batch
// finds no room and stays prepared, within the budget.
static void
__QueueFull(void)
{
    static VTDBatch_t  batches[VTD_QUEUE_LENGTH / 2U];
    DMAIOMMUDeadline_t deadline;
    VTDUnit_t*         unit;
    uint64_t           before;
    size_t             last = sizeof(batches) / sizeof(batches[0]) - 1U;

    VTDModelBegin(false);
    unit = VTDModelStart();
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
    g_vtdModel.Queue.HoldEntries = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    for (size_t i = 0; i < last; i++) {
        VTDQueueBatchPrepareDomain(unit, &batches[i], 3);
        __BeginDeadline(&deadline);
        assert(VTDQueueBatchRun(unit, &batches[i], &deadline) == OS_ETIMEOUT);
        assert(batches[i].State == VTDBatchSubmitted);
    }
    VTDQueueBatchPrepareDomain(unit, &batches[last], 3);
    before = g_vtdModel.Now;
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batches[last], &deadline) == OS_ETIMEOUT);
    assert(batches[last].State == VTDBatchPrepared);
    assert(g_vtdModel.Now - before <= DMA_IOMMU_WAIT_MAX_NS + 2U * g_vtdModel.TimeStep);

    g_vtdModel.Queue.HoldEntries = false;
    g_vtdModel.TimeStep = 1000;
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batches[last], &deadline) == OS_EOK);
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batches[0], &deadline) == OS_EOK);
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
    assert(VTDUnitDestroy(&unit) == OS_EOK);
    VTDModelEnd();
}

// Which queue error __PinnedQueueError raises: 0 refuses the next entry
// (IQE), otherwise the fault status bit to set (ICE or ITE).
static uint32_t g_queueError;

// A queue error fails the unit, and its memory stays allocated.
static void
__PinnedQueueError(void)
{
    DMAIOMMUDeadline_t deadline;
    VTDBatch_t         batch;
    VTDUnit_t*         unit;

    VTDModelBegin(false);
    unit = VTDModelStart();
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
    if (g_queueError == 0) {
        g_vtdModel.Queue.RefuseEntry = g_vtdModel.Queue.Entries + 1U;
    } else {
        g_vtdModel.Registers[__FSTS / 4U] |= g_queueError;
    }
    VTDQueueBatchPrepareDomain(unit, &batch, 3);
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batch, &deadline) == OS_ECANCELLED);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "queue error") != NULL);
    assert(VTDQueueCheck(unit) == OS_ECANCELLED);
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
    assert(VTDUnitDestroy(&unit) == OS_ECANCELLED && g_unmaps == 0);
}

// A status word with a value the backend never asked for fails the unit.
static void
__PinnedBadStatusWord(void)
{
    DMAIOMMUDeadline_t deadline;
    VTDBatch_t         batch;
    VTDUnit_t*         unit;
    uint32_t*          words;

    VTDModelBegin(false);
    unit = VTDModelStart();
    DMAIOMMUUnitLock(VTDUnitGetBackend(unit));
    g_vtdModel.Queue.HoldWaits = true;
    g_vtdModel.TimeStep = __SLOW_STEP;
    VTDQueueBatchPrepareDomain(unit, &batch, 3);
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batch, &deadline) == OS_ETIMEOUT);
    words = unit->QueueStatus.VirtualAddress;
    words[(batch.EndPosition - 1U) % VTD_QUEUE_LENGTH] = 7;
    __BeginDeadline(&deadline);
    assert(VTDQueueBatchRun(unit, &batch, &deadline) == OS_ECANCELLED);
    assert(DMAIOMMUUnitBaseIsUnreliable(&unit->Base) && strstr(g_firstError, "holds 7") != NULL);
    DMAIOMMUUnitUnlock(VTDUnitGetBackend(unit));
    assert(VTDUnitDestroy(&unit) == OS_ECANCELLED);
}

void
VTDQueueTests(void)
{
    const uint32_t errors[] = { 0, 0x20U, 0x40U };

    __BatchEncodings();
    __TimeoutAndRetry();
    __QueueFull();
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        g_queueError = errors[i];
        VTDModelPinned(__PinnedQueueError);
    }
    VTDModelPinned(__PinnedBadStatusWord);
}

int
main(void)
{
    VTDUnitTests();
    VTDQueueTests();
    VTDTableTests();
    VTDContextTests();
    VTDFaultTests();
    VTDPassThroughTests();
    puts("VT-d: unit, queue, table, context, fault and pass through tests passed");
    return 0;
}
