// Compile the production GICv3 backend against the shared register model
// (gicv3_model.inc) and check discovery, reset, Configure, extended SPIs and
// the LPI setup.

// The fake device pool of gicv3_model.inc hands out host addresses as
// physical addresses. An identity limit above every user address makes
// Arm64RamKernelAddress return them unchanged.
#define ARM64_BOOT_IDENTITY_LIMIT (1ULL << 47)

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <arch/utils.h>
#include <component/cpu.h>
#include <machine.h>
#include <log.h>
#include "../../kernel/components/cpu_private.h"
#include <arm64/cpu.h>
#include <arm64/gic.h>
#include <arm64/gic-ids.h>
#include <arm64/memory.h>
#include <arm64/platform.h>

#include "gicv3_model.inc"

// Seed firmware state for the first count extended IDs plus one block more,
// so the test can see what the reset changed and what it left alone.
static void
__SeedExtendedState(
    _In_ unsigned int count)
{
    unsigned int i;
    unsigned int seeded = count + 32 <= 1024 ? count + 32 : 1024;

    for (i = 0; i < seeded / 32; i++) {
        __SeedDist32(MODEL_IGROUPR_E + i * 4, i < count / 32 ? 0 : MODEL_PATTERN);
        __SeedDist32(MODEL_ISENABLER_E + i * 4, i < count / 32 ? 0xffffffff : MODEL_PATTERN);
        __SeedDist32(MODEL_ISPENDR_E + i * 4, i < count / 32 ? 0xffffffff : MODEL_PATTERN);
        __SeedDist32(MODEL_ISACTIVER_E + i * 4, i < count / 32 ? 0xffffffff : MODEL_PATTERN);
    }
    for (i = 0; i < seeded / 4; i++) {
        __SeedDist32(MODEL_IPRIORITYR_E + i * 4, MODEL_PATTERN);
    }
    for (i = 0; i < seeded / 16; i++) {
        __SeedDist32(MODEL_ICFGR_E + i * 4, MODEL_PATTERN);
    }
    for (i = 0; i < seeded; i++) {
        __GicWrite64((uintptr_t)g_dist, MODEL_IROUTER_E + i * 8, MODEL_PATTERN);
    }
}

// Every extended ID below count must be reset and routed to the boot CPU
// affinity in router, and the seeded block after them must be untouched.
static void
__CheckExtendedReset(
    _In_ unsigned int count,
    _In_ uint64_t     router)
{
    unsigned int i;

    for (i = 0; i < count / 32; i++) {
        assert(__Dist32(MODEL_IGROUPR_E + i * 4) == 0xffffffff);
        assert(__Dist32(MODEL_ISENABLER_E + i * 4) == 0);
        assert(__Dist32(MODEL_ISPENDR_E + i * 4) == 0);
        assert(__Dist32(MODEL_ISACTIVER_E + i * 4) == 0);
    }
    for (i = 0; i < count / 4; i++) {
        assert(__Dist32(MODEL_IPRIORITYR_E + i * 4) == ARM64_GIC_DEFAULT_PRIORITIES);
    }
    for (i = 0; i < count / 16; i++) {
        assert(__Dist32(MODEL_ICFGR_E + i * 4) == 0);
    }
    for (i = 0; i < count; i++) {
        assert(__GicRead64((uintptr_t)g_dist, MODEL_IROUTER_E + i * 8) == router);
    }
    if (count < 1024) {
        assert(__Dist32(MODEL_IGROUPR_E + count / 8) == MODEL_PATTERN);
        assert(__Dist32(MODEL_ISENABLER_E + count / 8) == MODEL_PATTERN);
        assert(__Dist32(MODEL_ISPENDR_E + count / 8) == MODEL_PATTERN);
        assert(__Dist32(MODEL_ISACTIVER_E + count / 8) == MODEL_PATTERN);
        assert(__Dist32(MODEL_IPRIORITYR_E + count) == MODEL_PATTERN);
        assert(__Dist32(MODEL_ICFGR_E + count / 4) == MODEL_PATTERN);
        assert(__GicRead64((uintptr_t)g_dist, MODEL_IROUTER_E + count * 8) == MODEL_PATTERN);
    }
}

static void
__TestExtendedConfigure(void)
{
    InterruptControllerResource_t irq = {.Line = 4096 + 37};

    // ID 4133 is bit 5 of the second enable word and bits 11:10 of the third
    // ICFGR word. Zero AcpiConform selects edge, TRIGGERMODE selects level.
    assert(g_arm64GicV3.Configure(&irq, 1) == OS_EOK);
    assert(__Dist32(MODEL_ISENABLER_E + 4) == (1U << 5));
    assert(__Dist32(MODEL_ICFGR_E + 8) == (2U << 10));
    irq.AcpiConform = INTERRUPT_ACPICONFORM_TRIGGERMODE;
    assert(g_arm64GicV3.Configure(&irq, 0) == OS_EOK);
    assert(__Dist32(MODEL_ISENABLER_E + 4) == 0);
    assert(__Dist32(MODEL_ICFGR_E + 8) == 0);
    irq.AcpiConform = 0;
    assert(g_arm64GicV3.Configure(&irq, 1) == OS_EOK);

    // The classic registers of ID 37 must not be touched.
    assert(!(__Dist32(0x104) & (1U << 5)) && !(__Dist32(0xc08) & (3U << 10)));

    // IDs outside both reported ranges are refused.
    irq.Line = 4096 + 64;
    assert(g_arm64GicV3.Configure(&irq, 1) == OS_EINVALPARAMS);
    irq.Line = 4095;
    assert(g_arm64GicV3.Configure(&irq, 1) == OS_EINVALPARAMS);
    irq.Line = 128;
    assert(g_arm64GicV3.Configure(&irq, 1) == OS_EINVALPARAMS);
}

static void
__TestExtendedSpis(void)
{
    struct Arm64GicInterruptCounts counts;
    InterruptControllerResource_t  last = {.Line = 5119};

    // A distributor with 64 extended SPIs. Firmware left them enabled, pending
    // and active, with odd priorities, triggers and routes.
    __Reset();
    __SetExtendedRange(64);
    __SeedExtendedState(64);
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    assert(counts.InterruptCount == 128 && counts.ExtendedCount == 64);
    __CheckExtendedReset(64, 0x100);
    __TestExtendedConfigure();

    // The full extended range, up to ID 5119.
    __Reset();
    __SetExtendedRange(1024);
    __SeedExtendedState(1024);
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    assert(counts.InterruptCount == 128 && counts.ExtendedCount == 1024);
    __CheckExtendedReset(1024, 0x100);
    assert(g_arm64GicV3.Configure(&last, 1) == OS_EOK);
    assert(__Dist32(MODEL_ISENABLER_E + 31 * 4) == (1U << 31));
}

// Sets the PIDR2 architecture revision of the distributor and of the first
// three redistributor slots.
static void
__SetRevisions(
    _In_ uint32_t distributor,
    _In_ uint32_t redistributor)
{
    unsigned int i;

    __GicWrite32((uintptr_t)g_dist, GIC_PIDR2, distributor);
    for (i = 0; i < 3; i++) {
        __GicWrite32((uintptr_t)g_redists[i], GIC_PIDR2, redistributor);
    }
}

// A GICv4 (PIDR2 revision 4) is driven as a GICv3. Its redistributors report
// VLPI frames (GICR_TYPER.VLPIS), which makes each one four frames long.
static void
__TestGicV4(void)
{
    struct Arm64GicInterruptCounts counts;
    struct Arm64GicRegion          region = {0x80a0000, 0xc0000};
    const unsigned int             slots[] = {0, 2, 4};
    uint64_t                       affinities[3];
    uint64_t                       length;
    unsigned int                   i;

    // Per-CPU redistributor bases from GICC entries, with no GICR regions.
    // Only the RD and SGI frames are mapped, so VLPIS must not be refused.
    __Reset();
    g_arm64Platform.Gic.RegionCount = 0;
    __SetRevisions(0x40, 0x40);
    for (i = 0; i < 3; i++) {
        __GicWrite64((uintptr_t)g_redists[i], GICR_TYPER,
            __GicRead64((uintptr_t)g_redists[i], GICR_TYPER) | GICR_VLPIS);
        g_cores[i].PlatformData.Gic.RedistributorPhysical = 0x80a0000 + (2 - i) * 0x20000;
    }
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK && counts.InterruptCount == 128);
    for (i = 0; i < 3; i++) {
        assert(g_cores[i].PlatformData.Gic.Redistributor == (uintptr_t)g_redists[2 - i]);
    }

    // Revisions must be supported and the same in every frame.
    __Reset();
    __SetRevisions(0x40, 0x30);
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);
    __Reset();
    __SetRevisions(0x30, 0x40);
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);
    __Reset();
    __SetRevisions(0x40, 0x50);
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);
    __Reset();
    __SetRevisions(0x10, 0x10);
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);

    // A GICR region walk steps four frames per GICv4 redistributor, and every
    // redistributor must fit inside the region, VLPI frames included.
    for (length = 0xc0000; length >= 0xa0000; length -= 0x20000) {
        __Reset();
        __SetRevisions(0x40, 0x40);
        for (i = 0; i < 3; i++) {
            affinities[i] = g_cores[i].PlatformData.Affinity;
        }
        for (i = 0; i < 3; i++) {
            __GicWrite32((uintptr_t)g_redists[slots[i]], GIC_PIDR2, 0x40);
            __GicWrite64((uintptr_t)g_redists[slots[i]], GICR_TYPER,
                (uint64_t)__AffinityValue(affinities[i]) << 32 | GICR_VLPIS | (i == 2 ? GICR_LAST : 0));
        }
        region.Length = length;
        g_arm64Platform.Gic.Regions = &region;
        if (length == 0xc0000) {
            assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
            for (i = 0; i < 3; i++) {
                assert(g_cores[i].PlatformData.Gic.Redistributor == (uintptr_t)g_redists[slots[i]]);
            }
        } else {
            assert(g_arm64GicV3.Initialize(&counts) == OS_EINVALPARAMS);
        }
    }
}

// Offsets in a redistributor slot: the SGI frame starts 64 KiB in and uses the
// classic array offsets. Extended PPIs continue those arrays, from bit 32 of
// the one-bit arrays and byte 32 of the priority array (Linux arm-gic-v3.h and
// irq-gic-v3.c index them as 32 + ID - 1056 in the same arrays).
#define MODEL_SGI_FRAME    0x10000U
#define MODEL_IGROUPR      0x0080U
#define MODEL_ISENABLER    0x0100U
#define MODEL_ISPENDR      0x0200U
#define MODEL_ISACTIVER    0x0300U
#define MODEL_IPRIORITYR   0x0400U
#define MODEL_PPINUM_SHIFT 27U

static uint32_t
__Sgi32(
    _In_ unsigned int slot,
    _In_ unsigned int offset)
{
    return *(uint32_t*)(g_redists[slot] + MODEL_SGI_FRAME + offset);
}

static void
__SeedSgi32(
    _In_ unsigned int slot,
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    *(uint32_t*)(g_redists[slot] + MODEL_SGI_FRAME + offset) = value;
}

// Seeds firmware state in a redistributor slot: every private and extended
// PPI enabled, pending and active, outside Group 1, with odd priorities. The
// one-bit words up to word 3 and priority words up to word 31 are seeded, so
// words beyond the reported extended PPIs can be checked as untouched.
static void
__SeedPrivateState(
    _In_ unsigned int slot)
{
    unsigned int word;

    for (word = 0; word < 4; word++) {
        __SeedSgi32(slot, MODEL_IGROUPR + word * 4, word ? 0 : MODEL_PATTERN);
        __SeedSgi32(slot, MODEL_ISENABLER + word * 4, 0xffffffff);
        __SeedSgi32(slot, MODEL_ISPENDR + word * 4, 0xffffffff);
        __SeedSgi32(slot, MODEL_ISACTIVER + word * 4, 0xffffffff);
    }
    for (word = 0; word < 32; word++) {
        __SeedSgi32(slot, MODEL_IPRIORITYR + word * 4, MODEL_PATTERN);
    }
}

// Checks a slot after its CPU ran InitializeCore with ppiNumber extended PPI
// blocks: the classic private lines and the reported extended PPIs are reset,
// and the words after them keep their seeded values.
static void
__CheckPrivateReset(
    _In_ unsigned int slot,
    _In_ unsigned int ppiNumber)
{
    unsigned int word;

    assert(__Sgi32(slot, MODEL_ISENABLER) == ARM64_GIC_SGI_MASK);
    for (word = 0; word <= ppiNumber; word++) {
        assert(__Sgi32(slot, MODEL_IGROUPR + word * 4) == 0xffffffff);
        assert(__Sgi32(slot, MODEL_ISPENDR + word * 4) == 0);
        assert(__Sgi32(slot, MODEL_ISACTIVER + word * 4) == 0);
        if (word) {
            assert(__Sgi32(slot, MODEL_ISENABLER + word * 4) == 0);
        }
    }
    for (word = 0; word < 8 + ppiNumber * 8; word++) {
        assert(__Sgi32(slot, MODEL_IPRIORITYR + word * 4) == ARM64_GIC_DEFAULT_PRIORITIES);
    }
    for (word = ppiNumber + 1; word < 4; word++) {
        assert(__Sgi32(slot, MODEL_IGROUPR + word * 4) == 0);
        assert(__Sgi32(slot, MODEL_ISENABLER + word * 4) == 0xffffffff);
        assert(__Sgi32(slot, MODEL_ISPENDR + word * 4) == 0xffffffff);
        assert(__Sgi32(slot, MODEL_ISACTIVER + word * 4) == 0xffffffff);
    }
    for (word = 8 + ppiNumber * 8; word < 32; word++) {
        assert(__Sgi32(slot, MODEL_IPRIORITYR + word * 4) == MODEL_PATTERN);
    }
}

static void
__SetPpiNumber(
    _In_ unsigned int slot,
    _In_ uint64_t     ppiNumber)
{
    __GicWrite64((uintptr_t)g_redists[slot], GICR_TYPER,
        __GicRead64((uintptr_t)g_redists[slot], GICR_TYPER) | (ppiNumber << MODEL_PPINUM_SHIFT));
}

// Redistributors with extended PPIs (PPInum 1 and 2) are accepted. Each CPU
// disables and resets its own extended PPIs in InitializeCore, and nothing
// else, and no driver can configure them.
static void
__TestExtendedPpis(void)
{
    struct Arm64GicInterruptCounts counts;
    InterruptControllerResource_t  irq = {0};
    unsigned int                   ppiNumber;
    unsigned int                   i;

    for (ppiNumber = 1; ppiNumber <= 2; ppiNumber++) {
        __Reset();
        for (i = 0; i < 3; i++) {
            __SetPpiNumber(i, ppiNumber);
            __SeedPrivateState(i);
        }

        // The boot CPU (core 0, slot 2) is reset by Initialize. The other
        // CPUs keep the firmware state until they run InitializeCore.
        assert(g_arm64GicV3.Initialize(&counts) == OS_EOK && counts.InterruptCount == 128);
        __CheckPrivateReset(2, ppiNumber);
        assert(__Sgi32(1, MODEL_ISENABLER + 4) == 0xffffffff);
        assert(__Sgi32(0, MODEL_ISENABLER + 4) == 0xffffffff);
        for (i = 1; i < 3; i++) {
            g_current = i;
            assert(g_arm64GicV3.InitializeCore() == OS_EOK);
            __CheckPrivateReset(2 - i, ppiNumber);
        }

        // Extended PPI IDs have no register set a driver can reach.
        irq.Line = 1056;
        assert(g_arm64GicV3.Configure(&irq, 1) == OS_EINVALPARAMS);
        irq.Line = 1056 + ppiNumber * 32 - 1;
        assert(g_arm64GicV3.Configure(&irq, 1) == OS_EINVALPARAMS);
        assert(__Sgi32(0, MODEL_ISENABLER + 4) == 0);
    }

    // A redistributor without extended PPIs leaves the words after the
    // classic private register alone.
    __Reset();
    __SeedPrivateState(2);
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    __CheckPrivateReset(2, 0);

    // Reserved PPInum values stop initialization.
    for (ppiNumber = 3; ppiNumber <= 31; ppiNumber += 28) {
        __Reset();
        __SetPpiNumber(1, ppiNumber);
        assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);
    }
}

// The GIC as the Snapdragon X2 Elite laptop reports it: revision 4 in every
// frame, per-CPU redistributors from GICC entries with VLPI frames and
// PPInum 1, GICD_TYPER 0xf87f051e (992 classic IDs, all 1024 extended SPIs,
// no range selector), and the boot CPU at affinity 0.
static void
__TestLaptopShape(void)
{
    struct Arm64GicInterruptCounts counts;
    const uint64_t                 affinities[] = {0x0, 0x100, 0x10000};
    unsigned int                   i;

    __Reset();
    g_arm64Platform.Gic.RegionCount = 0;
    __SetRevisions(0x40, 0x40);
    __GicWrite32((uintptr_t)g_dist, ARM64_GICD_TYPER, 0xf87f051eU);
    __SeedExtendedState(1024);
    for (i = 0; i < 3; i++) {
        g_cores[i].PlatformData.Affinity = affinities[i];
        g_cores[i].PlatformData.Gic.RedistributorPhysical = 0x80a0000 + i * 0x20000;
        __GicWrite64((uintptr_t)g_redists[i], GICR_TYPER,
            (uint64_t)__AffinityValue(affinities[i]) << 32 | GICR_VLPIS | (1ULL << MODEL_PPINUM_SHIFT) | 0xe0);
        __SeedPrivateState(i);
    }
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    assert(counts.InterruptCount == 992 && counts.ExtendedCount == INTERRUPT_EXTENDED_SPI_MAX_COUNT);
    __CheckExtendedReset(1024, 0);
    for (i = 0; i < 3; i++) {
        g_current = i;
        if (i) {
            assert(g_arm64GicV3.InitializeCore() == OS_EOK);
        }
        assert(g_cores[i].PlatformData.Gic.Redistributor == (uintptr_t)g_redists[i]);
        __CheckPrivateReset(i, 1);
    }
}

// LPI base register fields, written out independently of the driver (Linux
// arm-gic-v3.h): the address fields, InnerCache 1 (non-cacheable) and 7
// (write-back), Shareability 1 (inner shareable) and both cache fields.
#define MODEL_PROPBASER_ADDRESS 0x000ffffffffff000ULL
#define MODEL_PENDBASER_ADDRESS 0x000fffffffff0000ULL
#define MODEL_BASE_NON_CACHEABLE (1ULL << 7)
#define MODEL_BASE_WRITE_BACK    (7ULL << 7)
#define MODEL_BASE_INNER_SHARED  (1ULL << 10)
#define MODEL_BASE_SHAREABILITY  (3ULL << 10)
#define MODEL_BASE_INNER_CACHE   (7ULL << 7)
#define MODEL_LPI_ID_BITS_FIELD  13ULL
#define MODEL_BOOT_SLOT          2
#define MODEL_LPI_PROPERTY       0xa2U
#define MODEL_LPI_FIRST          8192U
#define MODEL_LPI_COUNT          2048U

static uint32_t
__RedistributorControl(
    _In_ unsigned int slot)
{
    return *(uint32_t*)g_redists[slot];
}

static uint64_t
__StoredBase(
    _In_ unsigned int slot,
    _In_ unsigned int offset)
{
    return *(uint64_t*)(g_redists[slot] + offset);
}

static uint8_t*
__PropertyTable(void)
{
    return (uint8_t*)(uintptr_t)(g_baseWritten[MODEL_BASE_PROPERTY] & MODEL_PROPBASER_ADDRESS);
}

// Reset the model as a GIC that can use LPIs, and run the backend on it. The
// boot must succeed whatever happens to the LPIs, so the count is returned.
static unsigned int
__BootLpis(
    _In_ void (*prepare)(void))
{
    struct Arm64GicInterruptCounts counts;

    __Reset();
    __SetLpiSupport();
    if (prepare) {
        prepare();
    }
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    assert(counts.InterruptCount == 128 && counts.ExtendedCount == 0);
    assert(g_lockDepth == 0);
    return counts.LpiCount;
}

// LPIs are off: nothing is reported, EnableLPIs is clear in the boot CPU's
// redistributor, no table memory is kept and no LPI can be handed out.
static void
__CheckLpisOff(
    _In_ unsigned int lpiCount)
{
    unsigned int lpi;

    assert(lpiCount == 0);
    assert(!(__RedistributorControl(MODEL_BOOT_SLOT) & MODEL_GICR_ENABLE_LPIS));
    assert(__PoolSlotsTaken() == 0);
    assert(Arm64GicLpiAllocate(&lpi) == OS_ENOTSUPPORTED);
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST) == OS_ENOTSUPPORTED);
    assert(Arm64GicLpiSetEnabled(MODEL_LPI_FIRST, true) == OS_ENOTSUPPORTED);
}

static void
__NoIts(void)
{
    g_arm64Platform.Gic.ItsCount = 0;
}

static void
__NoDistributorLpis(void)
{
    __GicWrite32((uintptr_t)g_dist, ARM64_GICD_TYPER,
        __GicRead32((uintptr_t)g_dist, ARM64_GICD_TYPER) & ~MODEL_GICD_LPIS);
}

static void
__SetIdBits(
    _In_ unsigned int bits)
{
    __GicWrite32((uintptr_t)g_dist, ARM64_GICD_TYPER,
        (__GicRead32((uintptr_t)g_dist, ARM64_GICD_TYPER) & ~MODEL_GICD_IDBITS(32)) | MODEL_GICD_IDBITS(bits));
}

static void
__ThirteenIdBits(void)
{
    __SetIdBits(13);
}

static void
__FourteenIdBits(void)
{
    __SetIdBits(14);
}

static void
__NoBootPlpis(void)
{
    __GicWrite64((uintptr_t)g_redists[MODEL_BOOT_SLOT], GICR_TYPER,
        __GicRead64((uintptr_t)g_redists[MODEL_BOOT_SLOT], GICR_TYPER) & ~MODEL_GICR_PLPIS);
}

// Each missing capability leaves LPIs off before any table is allocated or
// any LPI register is written.
static void
__TestLpiCapabilities(void)
{
    void (*cases[])(void) = { __NoIts, __NoDistributorLpis, __ThirteenIdBits, __NoBootPlpis };
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __CheckLpisOff(__BootLpis(cases[i]));
        assert(g_poolAllocationCount == 0 && g_lpiEventCount == 0);
    }

    // 14 ID bits are enough.
    assert(__BootLpis(__FourteenIdBits) == MODEL_LPI_COUNT);
}

// The happy path: both base registers, then EnableLPIs, with tables that
// match what was written.
static void
__TestLpiStart(void)
{
    struct Arm64GicLpiTables tables;
    uint64_t                 property;
    uint64_t                 pending;
    uint8_t*                 table;
    unsigned int             lpi;
    unsigned int             i;

    assert(__BootLpis(NULL) == MODEL_LPI_COUNT);
    assert(g_lpiEventCount == 3);
    assert(g_lpiEvents[0] == ModelPropertyBaseWritten);
    assert(g_lpiEvents[1] == ModelPendingBaseWritten);
    assert(g_lpiEvents[2] == ModelLpisEnabled);
    assert(__RedistributorControl(MODEL_BOOT_SLOT) & MODEL_GICR_ENABLE_LPIS);
    assert(__PoolSlotsTaken() == 2);

    // The property table is one byte for each of the 8192 LPIs, 4 KiB
    // aligned. The pending table is one bit for each of the 16384 IDs, 64 KiB
    // aligned.
    assert(g_poolAllocationCount == 2);
    assert(g_poolRequests[0].Length == 8192 && g_poolRequests[0].Alignment == 0x1000);
    assert(g_poolRequests[1].Length == 2048 && g_poolRequests[1].Alignment == 0x10000);

    // The pool is uncached, so both tables are non-cacheable and
    // non-shareable. The property table covers 14 ID bits, and the pending
    // table is given as zeroed.
    property = g_baseWritten[MODEL_BASE_PROPERTY];
    pending = g_baseWritten[MODEL_BASE_PENDING];
    // Bits 15:12 of GICR_PENDBASER are below its address field, so a pending
    // table that is not 64 KiB aligned shows up in them.
    assert(property & MODEL_PROPBASER_ADDRESS);
    assert((pending & MODEL_PENDBASER_ADDRESS) && !(pending & 0xf000));
    assert(property == ((property & MODEL_PROPBASER_ADDRESS) | MODEL_BASE_NON_CACHEABLE | MODEL_LPI_ID_BITS_FIELD));
    assert(pending == ((pending & MODEL_PENDBASER_ADDRESS) | MODEL_BASE_NON_CACHEABLE | MODEL_PENDBASER_PTZ));
    assert(__StoredBase(MODEL_BOOT_SLOT, MODEL_GICR_PROPBASER) == property);
    assert(__StoredBase(MODEL_BOOT_SLOT, MODEL_GICR_PENDBASER) == pending);
    assert(g_cleanCount == 0 && g_cleanInvalidateCount == 0);

    // Every property byte: priority 0xa0, bit 1 set, disabled. The pending
    // table page is zero, also past the 2048 bytes the GIC uses.
    table = __PropertyTable();
    for (i = 0; i < 8192; i++) {
        assert(table[i] == MODEL_LPI_PROPERTY);
    }
    table = (uint8_t*)(uintptr_t)(pending & MODEL_PENDBASER_ADDRESS);
    for (i = 0; i < 4096; i++) {
        assert(table[i] == 0);
    }

    // Secondary CPUs turn off the LPIs firmware left on, and never get any
    // LPI register written.
    for (i = 1; i < 3; i++) {
        *(uint32_t*)g_redists[2 - i] |= MODEL_GICR_ENABLE_LPIS;
        g_current = i;
        assert(g_arm64GicV3.InitializeCore() == OS_EOK);
        assert(!(__RedistributorControl(2 - i) & MODEL_GICR_ENABLE_LPIS));
        assert(__StoredBase(2 - i, MODEL_GICR_PROPBASER) == 0);
        assert(__StoredBase(2 - i, MODEL_GICR_PENDBASER) == 0);
    }
    assert(g_lpiEventCount == 3);
    g_current = 0;

    // The tables are in use, so they cannot be created again, freed or
    // marked in use a second time.
    assert(Arm64GicLpiCreateTables(&tables) == OS_EBUSY);
    assert(Arm64GicLpiDestroyTables() == OS_EBUSY);
    assert(Arm64GicLpiMarkTablesInUse() == OS_EINVALPARAMS);
    assert(__PoolSlotsTaken() == 2);
    assert(Arm64GicLpiAllocate(&lpi) == OS_EOK && lpi == MODEL_LPI_FIRST);
}

// Tables that do not exist cannot be marked in use, and LPIs stay off.
static void
__TestLpiMarkWithoutTables(void)
{
    unsigned int lpi;

    __Reset();
    assert(Arm64GicLpiMarkTablesInUse() == OS_EINVALPARAMS);
    assert(Arm64GicLpiAllocate(&lpi) == OS_ENOTSUPPORTED);
}

static void
__CachedPool(void)
{
    g_poolCached = 1;
}

static void
__CachedPoolUnsharedProperty(void)
{
    g_poolCached = 1;
    g_baseForcedMask[MODEL_BASE_PROPERTY] = MODEL_BASE_SHAREABILITY;
    g_baseForced[MODEL_BASE_PROPERTY] = 0;
}

static void
__CachedPoolUnsharedPending(void)
{
    g_poolCached = 1;
    g_baseForcedMask[MODEL_BASE_PENDING] = MODEL_BASE_SHAREABILITY;
    g_baseForced[MODEL_BASE_PENDING] = 0;
}

static void
__FixedWriteBackCache(void)
{
    g_baseForcedMask[MODEL_BASE_PROPERTY] = MODEL_BASE_INNER_CACHE;
    g_baseForced[MODEL_BASE_PROPERTY] = MODEL_BASE_WRITE_BACK;
}

// A cached pool: the GIC is asked to read the tables write-back and inner
// shareable, the tables are written back to RAM before LPIs are on, and so
// is every property byte change. A GIC that answers non-shareable gets the
// table as non-cacheable instead.
static void
__TestLpiCachedPool(void)
{
    uint64_t     property;
    uint64_t     pending;
    unsigned int lpi;

    assert(__BootLpis(__CachedPool) == MODEL_LPI_COUNT);
    property = g_baseWritten[MODEL_BASE_PROPERTY];
    pending = g_baseWritten[MODEL_BASE_PENDING];
    assert((property & ~MODEL_PROPBASER_ADDRESS) ==
        (MODEL_BASE_WRITE_BACK | MODEL_BASE_INNER_SHARED | MODEL_LPI_ID_BITS_FIELD));
    assert((pending & ~MODEL_PENDBASER_ADDRESS) ==
        (MODEL_BASE_WRITE_BACK | MODEL_BASE_INNER_SHARED | MODEL_PENDBASER_PTZ));
    assert(g_cleanCount == 1 && g_cleanInvalidateCount == 1);
    assert(g_lastClean == (uintptr_t)(property & MODEL_PROPBASER_ADDRESS) && g_lastCleanLength == 8192);

    assert(Arm64GicLpiAllocate(&lpi) == OS_EOK && lpi == MODEL_LPI_FIRST);
    assert(Arm64GicLpiAllocate(&lpi) == OS_EOK && lpi == MODEL_LPI_FIRST + 1);
    assert(Arm64GicLpiSetEnabled(lpi, true) == OS_EOK);
    assert(g_cleanCount == 2 && g_lastCleanLength == 1);
    assert(g_lastClean == (uintptr_t)(property & MODEL_PROPBASER_ADDRESS) + 1);

    // The GIC does not share the CPU cache for the property table. It is
    // written a second time as non-cacheable, before the pending table.
    assert(__BootLpis(__CachedPoolUnsharedProperty) == MODEL_LPI_COUNT);
    assert(g_lpiEventCount == 4);
    assert(g_lpiEvents[0] == ModelPropertyBaseWritten && g_lpiEvents[1] == ModelPropertyBaseWritten);
    assert(g_lpiEvents[2] == ModelPendingBaseWritten && g_lpiEvents[3] == ModelLpisEnabled);
    assert((g_baseWritten[MODEL_BASE_PROPERTY] & ~MODEL_PROPBASER_ADDRESS) ==
        (MODEL_BASE_NON_CACHEABLE | MODEL_LPI_ID_BITS_FIELD));
    assert((g_baseWritten[MODEL_BASE_PENDING] & ~MODEL_PENDBASER_ADDRESS) ==
        (MODEL_BASE_WRITE_BACK | MODEL_BASE_INNER_SHARED | MODEL_PENDBASER_PTZ));

    // The same for the pending table, which keeps PTZ.
    assert(__BootLpis(__CachedPoolUnsharedPending) == MODEL_LPI_COUNT);
    assert(g_lpiEventCount == 4 && g_lpiEvents[2] == ModelPendingBaseWritten);
    assert((g_baseWritten[MODEL_BASE_PENDING] & ~MODEL_PENDBASER_ADDRESS) ==
        (MODEL_BASE_NON_CACHEABLE | MODEL_PENDBASER_PTZ));

    // Cache fields that the hardware fixes are not a failure.
    assert(__BootLpis(__FixedWriteBackCache) == MODEL_LPI_COUNT);
    assert(g_lpiEventCount == 3);
}

static void
__PropertyAddressChanged(void)
{
    g_baseForcedMask[MODEL_BASE_PROPERTY] = MODEL_PROPBASER_ADDRESS;
}

static void
__PropertyIdBitsChanged(void)
{
    g_baseForcedMask[MODEL_BASE_PROPERTY] = 0x1f;
    g_baseForced[MODEL_BASE_PROPERTY] = 15;
}

static void
__PendingAddressChanged(void)
{
    g_baseForcedMask[MODEL_BASE_PENDING] = MODEL_PENDBASER_ADDRESS;
}

static void
__EnableLpisRefused(void)
{
    g_denyEnableLpis = 1;
}

static void
__PropertyAllocationFails(void)
{
    g_poolFailAt = 1;
}

static void
__PendingAllocationFails(void)
{
    g_poolFailAt = 2;
}

// A failed step leaves LPIs off, frees both tables and lets the boot go on.
// No register is written after the failed one.
static void
__TestLpiFailures(void)
{
    const struct {
        void         (*Prepare)(void);
        unsigned int Events;
    } cases[] = {
        { __PropertyAddressChanged, 1 },
        { __PropertyIdBitsChanged,  1 },
        { __PendingAddressChanged,  2 },
        { __EnableLpisRefused,      2 },
        { __PropertyAllocationFails, 0 },
        { __PendingAllocationFails,  0 }
    };
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __CheckLpisOff(__BootLpis(cases[i].Prepare));
        assert(g_lpiEventCount == cases[i].Events);
    }
    assert(g_poolAllocationCount == 2);
}

// The free set: lowest ID first, exactly INTERRUPT_LPI_SLOT_COUNT IDs, IDs
// put back are taken again, and IDs that are not taken cannot be freed. The
// enable bit of a taken LPI changes its own property byte only.
static void
__TestLpiAllocator(void)
{
    uint8_t*     table;
    unsigned int lpi;
    unsigned int i;

    assert(__BootLpis(NULL) == MODEL_LPI_COUNT);
    table = __PropertyTable();
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST) == OS_EINVALPARAMS);
    for (i = 0; i < MODEL_LPI_COUNT; i++) {
        assert(Arm64GicLpiAllocate(&lpi) == OS_EOK && lpi == MODEL_LPI_FIRST + i);
    }
    assert(Arm64GicLpiAllocate(&lpi) == OS_EOOM);

    // Freed IDs come back lowest first, also across words of the free set.
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST + 100) == OS_EOK);
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST + 3) == OS_EOK);
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST + MODEL_LPI_COUNT - 1) == OS_EOK);
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST + 3) == OS_EINVALPARAMS);
    assert(Arm64GicLpiAllocate(&lpi) == OS_EOK && lpi == MODEL_LPI_FIRST + 3);
    assert(Arm64GicLpiAllocate(&lpi) == OS_EOK && lpi == MODEL_LPI_FIRST + 100);
    assert(Arm64GicLpiAllocate(&lpi) == OS_EOK && lpi == MODEL_LPI_FIRST + MODEL_LPI_COUNT - 1);
    assert(Arm64GicLpiAllocate(&lpi) == OS_EOOM);

    // IDs outside the block are refused.
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST - 1) == OS_EINVALPARAMS);
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST + MODEL_LPI_COUNT) == OS_EINVALPARAMS);
    assert(Arm64GicLpiSetEnabled(MODEL_LPI_FIRST - 1, true) == OS_EINVALPARAMS);
    assert(Arm64GicLpiSetEnabled(MODEL_LPI_FIRST + MODEL_LPI_COUNT, true) == OS_EINVALPARAMS);

    // Enable sets bit 0 of the LPI's own byte, disable clears it again.
    assert(Arm64GicLpiSetEnabled(MODEL_LPI_FIRST + 3, true) == OS_EOK);
    assert(table[3] == (MODEL_LPI_PROPERTY | 1) && table[2] == MODEL_LPI_PROPERTY && table[4] == MODEL_LPI_PROPERTY);
    assert(Arm64GicLpiSetEnabled(MODEL_LPI_FIRST + MODEL_LPI_COUNT - 1, true) == OS_EOK);
    assert(table[MODEL_LPI_COUNT - 1] == (MODEL_LPI_PROPERTY | 1) && table[MODEL_LPI_COUNT] == MODEL_LPI_PROPERTY);
    assert(Arm64GicLpiSetEnabled(MODEL_LPI_FIRST + 3, false) == OS_EOK);
    assert(table[3] == MODEL_LPI_PROPERTY);
    assert(g_cleanCount == 0);

    // An LPI that is not taken keeps its byte.
    assert(Arm64GicLpiFree(MODEL_LPI_FIRST + 5) == OS_EOK);
    assert(Arm64GicLpiSetEnabled(MODEL_LPI_FIRST + 5, true) == OS_EINVALPARAMS);
    assert(table[5] == MODEL_LPI_PROPERTY);
    assert(g_lockDepth == 0);
}

// The line operations of a one-shot line (docs/interrupt-oneshot-design.md,
// K8). Mask clears only the line's ICENABLER bit and waits for RWP, as
// Linux's gic_mask_irq does. Unmask sets only its ISENABLER bit. Both work
// for classic and extended SPIs and keep the trigger. A private line, or one
// that the GIC does not have, is refused.
static void
__TestLineMask(void)
{
    struct Arm64GicInterruptCounts counts;
    InterruptControllerResource_t  line = {.Line = 45, .AcpiConform = INTERRUPT_ACPICONFORM_TRIGGERMODE};
    InterruptControllerResource_t  neighbour = {.Line = 44};
    InterruptControllerResource_t  extended = {.Line = 4096 + 37, .AcpiConform = INTERRUPT_ACPICONFORM_TRIGGERMODE};
    uint32_t                       configuration;
    uint64_t                       counter;

    __Reset();
    __SetExtendedRange(64);
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    assert(g_arm64GicV3.Configure(&line, 1) == OS_EOK);
    assert(g_arm64GicV3.Configure(&neighbour, 1) == OS_EOK);
    assert(g_arm64GicV3.Configure(&extended, 1) == OS_EOK);
    configuration = __GicRead32((uintptr_t)g_dist, 0xc08);
    assert(__GicRead32((uintptr_t)g_dist, 0x104) == ((1U << 12) | (1U << 13)));

    // ID 45 is bit 13 of the second enable word. The RWP wait reads the CPU
    // counter, so the counter moves.
    counter = g_counter;
    assert(g_arm64GicV3.Mask(45) == OS_EOK);
    assert(g_counter > counter);
    assert(__GicRead32((uintptr_t)g_dist, 0x104) == (1U << 12));
    assert(__GicRead32((uintptr_t)g_dist, 0xc08) == configuration);
    assert(g_arm64GicV3.Unmask(45) == OS_EOK);
    assert(__GicRead32((uintptr_t)g_dist, 0x104) == ((1U << 12) | (1U << 13)));
    assert(__GicRead32((uintptr_t)g_dist, 0xc08) == configuration);

    // ID 4133 is bit 5 of the second extended enable word.
    assert(g_arm64GicV3.Mask(4096 + 37) == OS_EOK);
    assert(__Dist32(MODEL_ISENABLER_E + 4) == 0);
    assert(__GicRead32((uintptr_t)g_dist, 0x104) == ((1U << 12) | (1U << 13)));
    assert(g_arm64GicV3.Unmask(4096 + 37) == OS_EOK);
    assert(__Dist32(MODEL_ISENABLER_E + 4) == (1U << 5));

    // A distributor that never clears RWP makes the mask report the timeout.
    g_stuckRwp = 1;
    assert(g_arm64GicV3.Mask(45) != OS_EOK);
    g_stuckRwp = 0;

    // Private lines and lines the GIC does not have are refused.
    assert(g_arm64GicV3.Mask(30) == OS_EINVALPARAMS);
    assert(g_arm64GicV3.Unmask(30) == OS_EINVALPARAMS);
    assert(g_arm64GicV3.Mask(128) == OS_EINVALPARAMS);
    assert(g_arm64GicV3.Unmask(4096 + 64) == OS_EINVALPARAMS);
}

int
main(void)
{
    struct Arm64GicInterruptCounts counts;
    unsigned int i;
    uint32_t token;
    InterruptControllerResource_t irq = {.Line = 45};
    struct Arm64GicRegion regions[2] = {
        {0x80a0000, 0x20000},
        {0x80c0000, 0x40000}
    };

    __Reset();
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    assert(counts.InterruptCount == 128 && counts.ExtendedCount == 0 && counts.LpiCount == 0);
    assert(!(g_ctlr & ICC_CTLR_EOIMODE));
    assert(g_sre & 1);
    assert(g_cores[0].PlatformData.Gic.Redistributor == (uintptr_t)g_redists[2]);
    assert(__GicRead64((uintptr_t)g_dist, GICD_IROUTER + 45 * 8) == 0x100);
    assert((__GicRead32((uintptr_t)g_dist, ARM64_GICD_CTLR) & (GICD_DS | GICD_ARE | 3)) == (GICD_DS | GICD_ARE | 2));
    for (i = 0; i < 3; i++) {
        g_current = i;
        assert(g_arm64GicV3.InitializeCore() == OS_EOK);
        g_arm64GicV3.EnablePrivate(30);
        assert(__GicRead32(g_cores[i].PlatformData.Gic.Redistributor + GIC_FRAME_SIZE, 0x100) & (1U << 30));
    }
    assert(g_arm64GicV3.Configure(&irq, 1) == OS_EOK);
    assert(__GicRead32((uintptr_t)g_dist, 0x104) & (1U << 13));
    assert(__GicRead32((uintptr_t)g_dist, 0xc08) & (2U << 26));
    irq.AcpiConform = INTERRUPT_ACPICONFORM_TRIGGERMODE;
    assert(g_arm64GicV3.Configure(&irq, 0) == OS_EOK);
    assert(!(__GicRead32((uintptr_t)g_dist, 0x104) & (1U << 13)));
    assert(!(__GicRead32((uintptr_t)g_dist, 0xc08) & (3U << 26)));
    assert(g_arm64GicV3.Send(&g_cores[2].PlatformData, 7) == OS_EOK);
    assert(g_sgi == ((0x12ULL << 48) | (1ULL << 44) | (0x34ULL << 32) | (7ULL << 24) | (2ULL << 16) | 2));
    g_iar = 8193;
    token = g_arm64GicV3.Acknowledge();
    assert(g_arm64GicV3.Decode(token) == 8193); // Never alias LPI 8193 to scheduler SGI 1.
    g_arm64GicV3.Complete(token);
    assert(g_eoi == 8193);

    __Reset();
    g_stuckWake = 1;
    assert(g_arm64GicV3.Initialize(&counts) != OS_EOK && g_counter >= 100);
    __Reset();
    g_stuckRwp = 1;
    assert(g_arm64GicV3.Initialize(&counts) != OS_EOK && g_counter >= 100);
    __Reset();
    g_denySre = 1;
    assert(g_arm64GicV3.Initialize(&counts) != OS_EOK);
    __Reset();
    g_denyMap = 1;
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOOM);
    __Reset();
    g_features = 0;
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);
    __Reset();
    g_ctlr &= ~ICC_CTLR_RSS;
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);
    __Reset();
    __GicWrite32((uintptr_t)g_dist, 4, 3);
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);
    __Reset();
    __GicWrite32((uintptr_t)g_dist, GIC_PIDR2, 0x50);
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOTSUPPORTED);
    __Reset();
    __GicWrite64((uintptr_t)g_redists[1], GICR_TYPER, __GicRead64((uintptr_t)g_redists[0], GICR_TYPER));
    assert(g_arm64GicV3.Initialize(&counts) == OS_EINVALPARAMS);
    __Reset();
    __GicWrite64((uintptr_t)g_redists[0], GICR_TYPER, GICR_LAST);
    assert(g_arm64GicV3.Initialize(&counts) == OS_ENOENT);

    __Reset();
    g_arm64Platform.Gic.RegionCount = 2;
    g_arm64Platform.Gic.Regions = regions;
    __GicWrite64((uintptr_t)g_redists[0], GICR_TYPER,
        __GicRead64((uintptr_t)g_redists[0], GICR_TYPER) | GICR_LAST);
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);

    __Reset();
    regions[0].Length = 0x10000;
    g_arm64Platform.Gic.RegionCount = 1;
    g_arm64Platform.Gic.Regions = regions;
    assert(g_arm64GicV3.Initialize(&counts) == OS_EINVALPARAMS);

    __Reset();
    g_arm64Platform.Gic.RegionCount = 0;
    for (i = 0; i < 3; i++) {
        g_cores[i].PlatformData.Gic.RedistributorPhysical = 0x80a0000 + (2 - i) * 0x20000;
    }
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    __Reset();
    g_arm64Platform.Gic.RegionCount = 0;
    g_cores[0].PlatformData.Gic.RedistributorPhysical = 0x80a0000;
    assert(g_arm64GicV3.Initialize(&counts) == OS_EINVALPARAMS);
    __TestExtendedSpis();
    __TestGicV4();
    __TestExtendedPpis();
    __TestLaptopShape();
    __TestLpiCapabilities();
    __TestLpiStart();
    __TestLpiMarkWithoutTables();
    __TestLpiCachedPool();
    __TestLpiFailures();
    __TestLpiAllocator();
    __TestLineMask();
    puts("GICv3 discovery, register sequencing, timeout and affinity, extended SPI, GICv4, extended PPI and LPI tests: PASS");
    return 0;
}
