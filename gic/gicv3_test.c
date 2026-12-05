// Compile the production GICv3 backend against the shared register model
// (gicv3_model.inc) and check discovery, reset, Configure and extended SPIs.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <component/cpu.h>
#include <machine.h>
#include <log.h>
#include "../../kernel/components/cpu_private.h"
#include "../../kernel/arch/aarch64/common/private.h"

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
    assert(counts.InterruptCount == 128 && counts.ExtendedCount == 0);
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
    puts("GICv3 discovery, register sequencing, timeout and affinity, extended SPI, GICv4 and extended PPI tests: PASS");
    return 0;
}
