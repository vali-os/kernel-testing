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

// Every extended ID below count must be reset, and the seeded block after
// them must be untouched.
static void
__CheckExtendedReset(
    _In_ unsigned int count)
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
        assert(__GicRead64((uintptr_t)g_dist, MODEL_IROUTER_E + i * 8) == 0x100);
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
    __CheckExtendedReset(64);
    __TestExtendedConfigure();

    // The full extended range, up to ID 5119.
    __Reset();
    __SetExtendedRange(1024);
    __SeedExtendedState(1024);
    assert(g_arm64GicV3.Initialize(&counts) == OS_EOK);
    assert(counts.InterruptCount == 128 && counts.ExtendedCount == 1024);
    __CheckExtendedReset(1024);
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
    puts("GICv3 discovery, register sequencing, timeout and affinity, extended SPI and GICv4 tests: PASS");
    return 0;
}
