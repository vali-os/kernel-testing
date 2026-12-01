// GICv3 register and system-register model shared by the GIC host tests.
// The including file must first include <assert.h>, <stdint.h>, <string.h>,
// <component/cpu.h>, <machine.h>, <log.h>, kernel/components/cpu_private.h
// and kernel/arch/aarch64/common/private.h. Including this file also compiles
// the production GICv3 backend (gicv3.c) against the model.
//
// MMIO commands use set/clear semantics, and counter-driven waits can be forced
// to time out. EOIR writes are counted in g_eoiCount, so a test can check when
// an interrupt was completed.

#define __VALI_ARM64_GICV3_REGISTERS_H__
static uint8_t g_dist[0x10000] __attribute__((aligned(8)));
// Six two-frame redistributor slots. Most tests use the first three. A walk
// over GICv4 redistributors, which are four frames apart, uses slots 0, 2, 4.
static uint8_t g_redists[6][0x20000] __attribute__((aligned(8)));
static SystemMachine_t g_machine;
static SystemCpuCore_t g_cores[3];
static unsigned int g_current;
struct Arm64Platform g_arm64Platform;
static uint64_t g_sre, g_ctlr, g_sgi, g_eoi, g_iar, g_counter, g_features;
static unsigned int g_eoiCount;
static int g_stuckWake, g_stuckRwp, g_denySre, g_denyMap;

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

SystemCpuCore_t*
GetProcessorCore(
    _In_ uuid_t id)
{
    assert(id < 3);
    return &g_cores[id];
}

SystemCpuCore_t*
CpuCoreCurrent(void)
{
    return &g_cores[g_current];
}

PlatformCpuCoreBlock_t*
CpuCorePlatformBlock(
    _In_ SystemCpuCore_t* core)
{
    return &core->PlatformData;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)level;
    (void)format;
}

uintptr_t
Arm64MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    if (g_denyMap) {
        return 0;
    }
    if (physical == 0x8000000) {
        assert(length == sizeof(g_dist));
        return (uintptr_t)g_dist;
    }
    assert(physical >= 0x80a0000 && physical < 0x80a0000 + sizeof(g_redists));
    assert((physical - 0x80a0000) % 0x20000 == 0 && length == 0x20000);
    return (uintptr_t)g_redists[(physical - 0x80a0000) / 0x20000];
}

static uint32_t
__GicRead32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    if (offset == 0x14 && g_stuckWake) {
        return 4;
    }
    if (!offset && g_stuckRwp) {
        return base == (uintptr_t)g_dist ? (1U << 31) : 8;
    }
    return *(uint32_t*)(base + offset);
}

static void
__GicWrite32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    // Set/clear register pairs: enable, pending and active, for the classic
    // arrays and the extended SPI arrays. A set write ORs bits into the state
    // word, and a clear write removes them from the same word. The offsets are
    // written out here, independent of the driver, from Linux arm-gic-v3.h.
    static const struct {
        unsigned int Set;
        unsigned int Clear;
        unsigned int Size;
    } pairs[] = {
        {0x100, 0x180, 0x80}, {0x200, 0x280, 0x80}, {0x300, 0x380, 0x80},
        {0x1200, 0x1400, 0x80}, {0x1600, 0x1800, 0x80}, {0x1a00, 0x1c00, 0x80}
    };
    unsigned int i;

    for (i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        if (offset >= pairs[i].Set && offset < pairs[i].Set + pairs[i].Size) {
            *(uint32_t*)(base + offset) |= value;
            return;
        }
        if (offset >= pairs[i].Clear && offset < pairs[i].Clear + pairs[i].Size) {
            *(uint32_t*)(base + offset - (pairs[i].Clear - pairs[i].Set)) &= ~value;
            return;
        }
    }
    *(uint32_t*)(base + offset) = value;
}

static uint64_t
__GicRead64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    return *(uint64_t*)(base + offset);
}

static void
__GicWrite64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint64_t     value)
{
    *(uint64_t*)(base + offset) = value;
}

static uint64_t
__ReadSystem(
    _In_ const char* name)
{
    if (!strcmp(name, "cntfrq_el0")) {
        return 100;
    }
    if (!strcmp(name, "cntpct_el0")) {
        return ++g_counter;
    }
    if (!strcmp(name, "id_aa64pfr0_el1")) {
        return g_features;
    }
    if (!strcmp(name, "icc_sre_el1")) {
        return g_sre;
    }
    if (!strcmp(name, "icc_ctlr_el1")) {
        return g_ctlr;
    }
    if (!strcmp(name, "icc_iar1_el1")) {
        return g_iar;
    }
    assert(!"unexpected system register read");
    return 0;
}

static void
__WriteSystem(
    _In_ const char* name,
    _In_ uint64_t    value)
{
    if (!strcmp(name, "icc_sre_el1") && !g_denySre) {
        g_sre = value;
    } else if (!strcmp(name, "icc_ctlr_el1")) {
        g_ctlr = value;
    } else if (!strcmp(name, "icc_sgi1r_el1")) {
        g_sgi = value;
    } else if (!strcmp(name, "icc_eoir1_el1")) {
        g_eoi = value;
        g_eoiCount++;
    }
}

#define GIC_READ_SYSTEM(name, value) ((value) = __ReadSystem(#name))
#define GIC_WRITE_SYSTEM(name, value) __WriteSystem(#name, value)
#define GIC_BARRIER() ((void)0)
#define GIC_RELAX() ((void)0)
#include "../../kernel/arch/aarch64/common/gicv3.c"

static void
__Reset(void)
{
    static struct Arm64GicRegion region = {0x80a0000, 0x60000};
    unsigned int i;
    uint64_t affinities[] = {0x100, 0x203, 0x1200340211ULL};

    memset(g_dist, 0, sizeof(g_dist));
    memset(g_redists, 0, sizeof(g_redists));
    memset(g_cores, 0, sizeof(g_cores));
    memset(&g_arm64Platform, 0, sizeof(g_arm64Platform));
    g_machine.Processor.NumberOfCores = 3;
    g_machine.Processor.Cores = g_cores;
    g_arm64Platform.Gic.Version = 3;
    g_arm64Platform.Gic.Distributor = 0x8000000;
    g_arm64Platform.Gic.Regions = &region;
    g_arm64Platform.Gic.RegionCount = 1;
    g_arm64Platform.TimerInterrupt = 30;
    g_stuckWake = g_stuckRwp = g_denySre = g_denyMap = 0;
    g_sre = g_counter = g_sgi = g_eoi = 0;
    g_eoiCount = 0;
    g_ctlr = ICC_CTLR_RSS | ICC_CTLR_EOIMODE;
    g_features = 1ULL << 24;
    g_current = 0;
    g_needsRangeSelector = 0;
    __GicWrite32((uintptr_t)g_dist, GIC_PIDR2, 0x30);
    __GicWrite32((uintptr_t)g_dist, ARM64_GICD_TYPER, 3 | GICD_RSS);
    __GicWrite32((uintptr_t)g_dist, ARM64_GICD_CTLR, GICD_DS);
    for (i = 0; i < 3; i++) {
        g_cores[i].PlatformData.Affinity = affinities[i];
        // Hardware discovery order differs from CPU-table order.
        __GicWrite32((uintptr_t)g_redists[i], GIC_PIDR2, 0x30);
        __GicWrite64((uintptr_t)g_redists[i], GICR_TYPER,
            (uint64_t)__AffinityValue(affinities[2-i]) << 32 | (i == 2 ? GICR_LAST : 0));
    }
}

// Extended SPI register offsets, written out independently of the driver
// (Linux include/linux/irqchip/arm-gic-v3.h). Each array starts at ID 4096.
#define MODEL_IGROUPR_E    0x1000U
#define MODEL_ISENABLER_E  0x1200U
#define MODEL_ISPENDR_E    0x1600U
#define MODEL_ISACTIVER_E  0x1a00U
#define MODEL_IPRIORITYR_E 0x2000U
#define MODEL_ICFGR_E      0x3000U
#define MODEL_IROUTER_E    0x8000U
#define MODEL_PATTERN      0xa5a5a5a5U

static uint32_t
__Dist32(
    _In_ unsigned int offset)
{
    return *(uint32_t*)(g_dist + offset);
}

static void
__SeedDist32(
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    *(uint32_t*)(g_dist + offset) = value;
}

// TYPER with 128 classic IDs and ESPI_range set for the given extended count.
static void
__SetExtendedRange(
    _In_ unsigned int count)
{
    __GicWrite32((uintptr_t)g_dist, ARM64_GICD_TYPER,
        3 | GICD_RSS | GICD_ESPI | ((count / 32 - 1) << GICD_ESPI_RANGE_SHIFT));
}
