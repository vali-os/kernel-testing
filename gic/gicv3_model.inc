// GICv3 register and system-register model shared by the GIC host tests.
// The including file must first include <assert.h>, <stdint.h>, <string.h>,
// <component/cpu.h>, <machine.h>, <log.h>, <arch/utils.h>,
// kernel/components/cpu_private.h and kernel/arch/aarch64/common/private.h.
// Including this file also compiles the production GICv3 backend (gicv3.c),
// its LPI tables (gicv3-lpi.c) and the time limit of its register polls
// (gic-wait.c) against the model.
//
// MMIO commands use set/clear semantics, and counter-driven waits can be forced
// to time out. EOIR writes are counted in g_eoiCount, so a test can check when
// an interrupt was completed.
//
// The LPI tables come from a fake device pool of host buffers, whose host
// addresses stand in for physical addresses. gicv3-lpi.c reaches them through
// Arm64RamKernelAddress, so the including file must define
// ARM64_BOOT_IDENTITY_LIMIT above every host address before it includes
// private.h. Then that function returns the address unchanged.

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

// LPI registers of a redistributor (RD) frame, written out independently of
// the driver (Linux arm-gic-v3.h): GICR_CTLR.EnableLPIs, GICR_PROPBASER and
// GICR_PENDBASER, whose PTZ bit always reads as zero.
#define MODEL_GICR_ENABLE_LPIS 1U
#define MODEL_GICR_PROPBASER   0x70U
#define MODEL_GICR_PENDBASER   0x78U
#define MODEL_PENDBASER_PTZ    (1ULL << 62)
#define MODEL_BASE_PROPERTY    0
#define MODEL_BASE_PENDING     1

// A base register field can be made to read back differently than written:
// the bits in g_baseForcedMask[i] read as the same bits of g_baseForced[i].
// g_baseWritten[i] holds the last value written, PTZ included. With
// g_denyEnableLpis set, EnableLPIs cannot be set.
static uint64_t g_baseForcedMask[2], g_baseForced[2], g_baseWritten[2];
static int      g_denyEnableLpis;

// The order of the LPI register writes to any RD frame, as a list of events.
enum ModelLpiEvent {
    ModelPropertyBaseWritten = 1,
    ModelPendingBaseWritten,
    ModelLpisEnabled
};
static enum ModelLpiEvent g_lpiEvents[8];
static unsigned int       g_lpiEventCount;

// The fake device pool: four 64 KiB slots, one per allocation. A request for
// less than 64 KiB alignment gets the slot's second page, so its address is
// aligned to exactly 4 KiB and a wrong alignment request shows. A slot is
// filled with 0xff when it is handed out, so a test can see what the code
// cleared. g_poolCached is what each allocation reports as Allocation.Cached.
// The allocation numbered g_poolFailAt (counting from 1) fails, 0 for none.
// g_poolRequests records the length and alignment of each request, failed
// ones included, as the slots hide both.
#define MODEL_POOL_SLOTS     4
#define MODEL_POOL_SLOT_SIZE 0x10000U
static uint8_t      g_poolSlots[MODEL_POOL_SLOTS][MODEL_POOL_SLOT_SIZE] __attribute__((aligned(0x10000)));
static int          g_poolSlotTaken[MODEL_POOL_SLOTS];
static int          g_poolCached;
static unsigned int g_poolFailAt;
static unsigned int g_poolAllocationCount;
static struct {
    size_t Length;
    size_t Alignment;
} g_poolRequests[MODEL_POOL_SLOTS];

// Cache maintenance calls: how many, and the range of the last one.
static unsigned int g_cleanCount, g_cleanInvalidateCount;
static uintptr_t    g_lastClean;
static size_t       g_lastCleanLength;

// The tests run on one thread, so the spinlocks only count how deep they are
// held. g_lockDepth must be zero again after every call.
static int g_lockDepth;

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

void
SpinlockConstruct(
    _In_ Spinlock_t* spinlock)
{
    (void)spinlock;
}

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* spinlock)
{
    (void)spinlock;
    assert(g_lockDepth == 0);
    g_lockDepth++;
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* spinlock)
{
    (void)spinlock;
    assert(g_lockDepth == 1);
    g_lockDepth--;
}

oserr_t
SystemMemoryAllocateDevice(
    _In_    SystemMemory_t*                systemMemory,
    _In_    size_t                         length,
    _In_    size_t                         alignment,
    _In_    size_t                         boundary,
    _InOut_ struct SystemMemoryAllocation* allocation)
{
    unsigned int slot;
    size_t       offset = alignment < MODEL_POOL_SLOT_SIZE ? 0x1000 : 0;

    assert(systemMemory == &g_machine.PhysicalMemory);
    assert(length && offset + length <= MODEL_POOL_SLOT_SIZE && alignment <= MODEL_POOL_SLOT_SIZE && !boundary);
    assert(allocation->Owner == NULL);
    assert(g_poolAllocationCount < MODEL_POOL_SLOTS);
    g_poolRequests[g_poolAllocationCount].Length = length;
    g_poolRequests[g_poolAllocationCount].Alignment = alignment;
    if (++g_poolAllocationCount == g_poolFailAt) {
        return OS_EOOM;
    }
    for (slot = 0; slot < MODEL_POOL_SLOTS && g_poolSlotTaken[slot]; slot++) {
    }
    assert(slot < MODEL_POOL_SLOTS);
    assert((uint64_t)(uintptr_t)g_poolSlots[slot] < ARM64_BOOT_IDENTITY_LIMIT);
    g_poolSlotTaken[slot] = 1;
    memset(g_poolSlots[slot], 0xff, MODEL_POOL_SLOT_SIZE);
    allocation->Owner        = systemMemory;
    allocation->PhysicalBase = (paddr_t)(uintptr_t)(g_poolSlots[slot] + offset);
    allocation->Length       = (length + 0xfff) & ~(size_t)0xfff;
    allocation->Cached       = g_poolCached != 0;
    return OS_EOK;
}

oserr_t
SystemMemoryReleaseAllocation(
    _InOut_ struct SystemMemoryAllocation* allocation)
{
    unsigned int slot;

    if (allocation->Owner == NULL) {
        return OS_EOK;
    }
    for (slot = 0; slot < MODEL_POOL_SLOTS; slot++) {
        if (allocation->PhysicalBase >= (paddr_t)(uintptr_t)g_poolSlots[slot] &&
            allocation->PhysicalBase < (paddr_t)(uintptr_t)g_poolSlots[slot] + MODEL_POOL_SLOT_SIZE) {
            break;
        }
    }
    assert(slot < MODEL_POOL_SLOTS && g_poolSlotTaken[slot]);
    g_poolSlotTaken[slot] = 0;
    memset(allocation, 0, sizeof(*allocation));
    return OS_EOK;
}

// The number of pool slots handed out and not given back.
static unsigned int
__PoolSlotsTaken(void)
{
    unsigned int slot;
    unsigned int taken = 0;

    for (slot = 0; slot < MODEL_POOL_SLOTS; slot++) {
        taken += g_poolSlotTaken[slot] ? 1 : 0;
    }
    return taken;
}

void
CpuDataCacheClean(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    g_cleanCount++;
    g_lastClean = physical;
    g_lastCleanLength = length;
}

void
CpuDataCacheCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    (void)physical;
    (void)length;
    g_cleanInvalidateCount++;
}

// Tell whether base is the RD frame of a redistributor slot, which holds
// GICR_CTLR and the LPI base registers.
static int
__IsRedistributorFrame(
    _In_ uintptr_t base)
{
    return base >= (uintptr_t)g_redists && base < (uintptr_t)g_redists + sizeof(g_redists) &&
        (base - (uintptr_t)g_redists) % sizeof(g_redists[0]) == 0;
}

static void
__RecordLpiEvent(
    _In_ enum ModelLpiEvent event)
{
    assert(g_lpiEventCount < sizeof(g_lpiEvents) / sizeof(g_lpiEvents[0]));
    g_lpiEvents[g_lpiEventCount++] = event;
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

    // GICR_CTLR: EnableLPIs may be refused, and setting it is recorded.
    if (!offset && __IsRedistributorFrame(base)) {
        if (g_denyEnableLpis) {
            value &= ~MODEL_GICR_ENABLE_LPIS;
        }
        if (value & MODEL_GICR_ENABLE_LPIS) {
            __RecordLpiEvent(ModelLpisEnabled);
        }
    }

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
    uint64_t     value = *(uint64_t*)(base + offset);
    unsigned int index = offset == MODEL_GICR_PROPBASER ? MODEL_BASE_PROPERTY : MODEL_BASE_PENDING;

    if (__IsRedistributorFrame(base) && (offset == MODEL_GICR_PROPBASER || offset == MODEL_GICR_PENDBASER)) {
        value = (value & ~g_baseForcedMask[index]) | (g_baseForced[index] & g_baseForcedMask[index]);
        if (offset == MODEL_GICR_PENDBASER) {
            value &= ~MODEL_PENDBASER_PTZ;
        }
    }
    return value;
}

static void
__GicWrite64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint64_t     value)
{
    if (__IsRedistributorFrame(base) && offset == MODEL_GICR_PROPBASER) {
        g_baseWritten[MODEL_BASE_PROPERTY] = value;
        __RecordLpiEvent(ModelPropertyBaseWritten);
    } else if (__IsRedistributorFrame(base) && offset == MODEL_GICR_PENDBASER) {
        g_baseWritten[MODEL_BASE_PENDING] = value;
        __RecordLpiEvent(ModelPendingBaseWritten);
    }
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

#undef ARM64_READ_SYSTEM
#undef ARM64_RELAX
#define ARM64_READ_SYSTEM(name, value) ((value) = __ReadSystem(#name))
#define ARM64_RELAX() ((void)0)
#define GIC_READ_SYSTEM(name, value) ((value) = __ReadSystem(#name))
#define GIC_WRITE_SYSTEM(name, value) __WriteSystem(#name, value)
#define GIC_BARRIER() ((void)0)
#define GIC_RELAX() ((void)0)
#include "../../kernel/arch/aarch64/interrupts/gic/gicv3.c"
#include "../../kernel/arch/aarch64/interrupts/gic/gicv3-redistributor.c"
#include "../../kernel/arch/aarch64/interrupts/gic/lpi/lpi.c"
#include "../../kernel/arch/aarch64/cpu/poll.c"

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
    g_gicV3NeedsRangeSelector = 0;

    // The LPI tables and the free set live until shutdown in the kernel, so
    // put gicv3-lpi.c back to its boot state by hand.
    g_lpiState = LpiTablesMissing;
    g_propertyTable = NULL;
    memset(&g_propertyMemory, 0, sizeof(g_propertyMemory));
    memset(&g_pendingMemory, 0, sizeof(g_pendingMemory));
    memset(g_lpiTaken, 0, sizeof(g_lpiTaken));
    memset(g_poolSlotTaken, 0, sizeof(g_poolSlotTaken));
    memset(g_baseForcedMask, 0, sizeof(g_baseForcedMask));
    memset(g_baseWritten, 0, sizeof(g_baseWritten));
    memset(g_poolRequests, 0, sizeof(g_poolRequests));
    g_denyEnableLpis = g_poolCached = g_lockDepth = 0;
    g_poolFailAt = g_poolAllocationCount = g_lpiEventCount = 0;
    g_cleanCount = g_cleanInvalidateCount = 0;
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

// GICD_TYPER LPIS (bit 17) and IDbits (bits 23:19, 16 ID bits as on the X2
// Elite laptop), and GICR_TYPER PLPIS (bit 0), from Linux arm-gic-v3.h.
#define MODEL_GICD_LPIS        (1U << 17)
#define MODEL_GICD_IDBITS(n)   ((uint32_t)((n) - 1) << 19)
#define MODEL_GICR_PLPIS       1ULL

// Make the model a GIC that can use LPIs: an ITS in the MADT, a distributor
// with LPIs and 16 ID bits, and redistributors that support physical LPIs.
static void
__SetLpiSupport(void)
{
    unsigned int i;

    g_arm64Platform.Gic.ItsCount = 1;
    __GicWrite32((uintptr_t)g_dist, ARM64_GICD_TYPER,
        __GicRead32((uintptr_t)g_dist, ARM64_GICD_TYPER) | MODEL_GICD_LPIS | MODEL_GICD_IDBITS(16));
    for (i = 0; i < 3; i++) {
        __GicWrite64((uintptr_t)g_redists[i], GICR_TYPER,
            __GicRead64((uintptr_t)g_redists[i], GICR_TYPER) | MODEL_GICR_PLPIS);
    }
}
