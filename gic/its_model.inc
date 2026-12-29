// GICv3 ITS register model for the ITS host tests.
// The including file must first define ARM64_BOOT_IDENTITY_LIMIT above every
// host address and include <assert.h>, <stdarg.h>, <stdint.h>, <stdio.h>,
// <stdlib.h>, <string.h>, <component/cpu.h>, <machine.h>, <log.h>,
// <arch/cpu.h>, <arch/cache.h>, kernel/components/cpu_private.h and
// kernel/arch/aarch64/common/private.h.
// Including this file compiles the production ITS code (its.c,
// its-commands.c, its-device.c), the platform hook that calls it
// (platform.c), the LPI tables it depends on (gicv3-lpi.c) and the time
// limit of its polls (gic-wait.c) against the model.
//
// The model replaces the accessors of its-registers.h and keeps the
// definitions. It decodes everything with its own register constants below,
// written out independently of the driver from Linux
// include/linux/irqchip/arm-gic-v3.h, so a wrong constant in the driver
// shows as a wrong value in the model.
//
// Each unit is a set of register values, not an array of bytes. The
// command queue runs when GITS_CWRITER moves or Enabled is set, as on
// hardware. Each command is decoded and checked, and the model keeps the
// collection, device and event mappings it was given. A command the model
// cannot run (a wrong target, an unmapped device or event, a DeviceID
// without a device table entry, reserved bits set) stalls the queue, as an
// ITS does.
//
// Faults a test can inject per unit: GITS_CREADR held still, Stalled at the
// Nth command, a GITS_BASER<n> field fixed (page size, Indirect refused,
// any other bits through a mask), GITS_CBASER bits fixed, Enabled left on by
// firmware, Enabled refused, Quiescent never reported, any PIDR2 and TYPER.
// Global faults: the Nth device pool allocation fails, kmalloc fails, a
// mapping is refused, the counter has no frequency, the registration of a
// message controller fails.
//
// The doorbell lookup of the DMA code (DMADoorbellGetPciDeviceAddress) is
// replaced by a fake that answers what a test sets: the device address the
// DMA domain of a function gives the doorbell page, or that it has none.
//
// The interrupt core is replaced by a small registry of message
// controllers (InterruptMessageControllerCreate). The ITS device mutex is
// replaced by a flag that must not be set twice. A test sets
// g_interruptsOff around a backend call that runs with interrupts off, and
// then the mutex, the heap and the pool must not be used.

#define __VALI_ARM64_GICV3_REGISTERS_H__
#define __VALI_ARM64_ITS_ACCESSORS_H__

#include <interrupts/controller.h>
#include <dma/doorbell.h>
#include <mutex.h>

// ITS registers (Linux arm-gic-v3.h).
#define MODEL_GITS_CTLR           0x0000U
#define MODEL_GITS_TYPER          0x0008U
#define MODEL_GITS_CBASER         0x0080U
#define MODEL_GITS_CWRITER        0x0088U
#define MODEL_GITS_CREADR         0x0090U
#define MODEL_GITS_BASER0         0x0100U
#define MODEL_GITS_PIDR2          0xffe8U
#define MODEL_CTLR_ENABLE         (1U << 0)
#define MODEL_CTLR_QUIESCENT      (1U << 31)
#define MODEL_TYPER_PLPIS         (1ULL << 0)
#define MODEL_TYPER_PTA           (1ULL << 19)
#define MODEL_VALID               (1ULL << 63)
#define MODEL_INDIRECT            (1ULL << 62)
#define MODEL_INNER_SHIFT         59
#define MODEL_TYPE_SHIFT          56
#define MODEL_ENTRY_SIZE_SHIFT    48
#define MODEL_SHAREABILITY_SHIFT  10
#define MODEL_PAGE_SIZE_SHIFT     8
#define MODEL_CREADR_STALLED      1ULL
#define MODEL_LVL1_VALID          (1ULL << 63)

// Field values used by the tests.
#define MODEL_INNER_NC            (1ULL << MODEL_INNER_SHIFT)
#define MODEL_INNER_WB            (7ULL << MODEL_INNER_SHIFT)
#define MODEL_INNER_MASK          (7ULL << MODEL_INNER_SHIFT)
#define MODEL_INNER_SHAREABLE     (1ULL << MODEL_SHAREABILITY_SHIFT)
#define MODEL_SHAREABILITY_MASK   (3ULL << MODEL_SHAREABILITY_SHIFT)
#define MODEL_PAGE_SIZE_MASK      (3ULL << MODEL_PAGE_SIZE_SHIFT)
#define MODEL_BASER_ADDRESS(v)    ((v) & 0x0000fffffffff000ULL)
#define MODEL_CBASER_ADDRESS(v)   ((v) & 0x000ffffffffff000ULL)
#define MODEL_TYPE_DEVICE         1U
#define MODEL_TYPE_VPE            2U
#define MODEL_TYPE_COLLECTION     4U

// GITS_TYPER fields: ITT entry size [7:4], ID bits [12:8], Devbits [17:13],
// HCC [31:24], each as the register holds it.
#define MODEL_TYPER(ittSize, eventBits, deviceBits) \
    (MODEL_TYPER_PLPIS | ((uint64_t)((ittSize) - 1) << 4) | ((uint64_t)((eventBits) - 1) << 8) | \
     ((uint64_t)((deviceBits) - 1) << 13))
#define MODEL_TYPER_HCC(n)        ((uint64_t)(n) << 24)

// Command numbers (Linux arm-gic-v3.h).
#define MODEL_CMD_INT     0x03U
#define MODEL_CMD_SYNC    0x05U
#define MODEL_CMD_MAPD    0x08U
#define MODEL_CMD_MAPC    0x09U
#define MODEL_CMD_MAPTI   0x0aU
#define MODEL_CMD_INV     0x0cU
#define MODEL_CMD_DISCARD 0x0fU

// RDbase [51:16] of MAPC and SYNC, ITT_addr [51:8] of MAPD.
#define MODEL_RDBASE(w2)  (((w2) >> 16) & ((1ULL << 36) - 1))
#define MODEL_ITT(w2)     ((w2) & 0x000fffffffffff00ULL)

// Up to three units, each at its own physical base.
#define MODEL_ITS_UNITS     3
#define MODEL_ITS_BASE(i)   (0x8080000ULL + (uint64_t)(i) * 0x40000ULL)
#define MODEL_ITS_SIZE      0x20000ULL
#define MODEL_RD_PHYSICAL   0x80a0000ULL
#define MODEL_FIXED_NONE    (-1)

/**
 * One GITS_BASER<n> as the hardware builds it. Type and EntrySize are read
 * only. FixedPageSize is the page size field the register always reads, or
 * MODEL_FIXED_NONE when it keeps what is written. RefuseIndirect makes
 * Indirect read as 0. The bits in FixedMask always read as the same bits of
 * FixedValue. The bits in ValidFixedMask read as the same bits of
 * ValidFixedValue only after a write with Valid set, so a field can change
 * between the probe and the final write.
 */
struct ModelBaserSetup {
    unsigned int Type;
    unsigned int EntrySize;
    int          FixedPageSize;
    int          RefuseIndirect;
    uint64_t     FixedMask;
    uint64_t     FixedValue;
    uint64_t     ValidFixedMask;
    uint64_t     ValidFixedValue;
};

struct ModelDevice {
    uint32_t     DeviceId;
    unsigned int EventBits;
    uint64_t     Itt;
};

struct ModelEvent {
    uint32_t DeviceId;
    uint32_t EventId;
    uint32_t Lpi;
    uint16_t Collection;
};

struct ModelIts {
    uint8_t                Frame[0x100] __attribute__((aligned(8)));
    // Registers.
    uint32_t               Control;
    uint64_t               Type;
    uint32_t               Pidr2;
    uint64_t               Cbaser;
    uint64_t               Cwriter;
    uint64_t               Creadr;
    uint64_t               Baser[8];
    // Hardware shape and faults.
    struct ModelBaserSetup BaserSetup[8];
    uint64_t               CbaserFixedMask;
    uint64_t               CbaserFixedValue;
    int                    NeverQuiescent;
    int                    RefuseEnable;
    int                    HoldReadOffset;
    unsigned int           StallAtCommand;
    int                    DenyMap;
    // Reads of GITS_CTLR or GITS_CREADR since the last write to GITS_CTLR or
    // GITS_CWRITER. A poll gives up after about 100 reads (see the counter
    // below), so far more than that means the poll never ends.
    unsigned int           Polls;
    // What the commands did.
    unsigned int           CommandsRun;
    unsigned int           MapcCount;
    unsigned int           SyncCount;
    unsigned int           InvCount;
    int                    CollectionValid[4];
    uint64_t               CollectionTarget[4];
    struct ModelDevice     Devices[8];
    unsigned int           DeviceCount;
    struct ModelEvent      Events[32];
    unsigned int           EventCount;
    uint32_t               Raised[32];
    unsigned int           RaisedCount;
};

static struct ModelIts g_its[MODEL_ITS_UNITS];

// Called for every command the model runs, before it runs it, when set. A
// test uses it to look at the kernel's own records while the ITS runs a
// command. It runs with the unit's spinlock held.
static void (*g_commandHook)(int unit, unsigned int number, const uint64_t* words);

// The ordered list of register writes, barriers and commands of all units.
enum ModelEventKind {
    ModelBaserWritten = 1,
    ModelCbaserWritten,
    ModelCwriterWritten,
    ModelControlWritten,
    ModelBarrier,
    ModelCommandRun
};

struct ModelRecord {
    enum ModelEventKind Kind;
    int                 Unit;
    unsigned int        Index;
    uint64_t            Value;
};

#define MODEL_RECORDS 512
static struct ModelRecord g_records[MODEL_RECORDS];
static unsigned int       g_recordCount;

static void
__Record(
    _In_ enum ModelEventKind kind,
    _In_ int                 unit,
    _In_ unsigned int        index,
    _In_ uint64_t            value)
{
    assert(g_recordCount < MODEL_RECORDS);
    g_records[g_recordCount++] = (struct ModelRecord) { kind, unit, index, value };
}

// The boot CPU and its redistributor. GICR_TYPER holds the processor number
// in bits 23:8, Last in bit 4 and the affinity in bits 63:32.
static SystemMachine_t g_machine;
static SystemCpuCore_t g_cores[1];
static uint8_t         g_redistributor[0x100] __attribute__((aligned(8)));

// The counter: the frequency is 100 ticks per second, and every read of the
// count moves it on by one tick. A one second poll gives up after 100 reads.
static uint64_t g_counter;
static uint64_t g_counterFrequency;

// Spinlocks only count how deep they are held, as the tests run on one
// thread. Allocation and logging must not happen while one is held.
static int g_lockDepth;

// The ITS device mutex is held (1) or not (0). g_interruptsOff is set by a
// test while a backend call runs that the interrupt core makes with
// interrupts off. g_mutexLocks counts every MutexLock.
static int          g_mutexHeld;
static int          g_interruptsOff;
static unsigned int g_mutexLocks;

// The registered message controllers, as the interrupt core keeps them. A
// registration fails with g_registerStatus when that is not OS_EOK.
#define MODEL_CONTROLLERS 8
static struct {
    InterruptMessageControllerIdentity_t Identity;
    struct InterruptMessageBackend       Backend;
} g_controllers[MODEL_CONTROLLERS];
static unsigned int g_controllerCount;
static oserr_t      g_registerStatus;

// The fake doorbell lookup. It answers g_doorbellStatus, and with OS_EOK the
// device address g_doorbellDeviceAddress. It records the last function and
// page it was asked for, and counts the lookups.
static oserr_t      g_doorbellStatus;
static uint64_t     g_doorbellDeviceAddress;
static unsigned int g_doorbellLookups;
static uint32_t     g_doorbellSegment;
static uint16_t     g_doorbellRequesterId;
static uint64_t     g_doorbellPage;

// The fake device pool. Each allocation gets a 256 KiB slot that is 128 KiB
// aligned. A request for less than 64 KiB alignment is placed at that
// alignment into the slot, so its address is aligned to exactly what was
// asked and a wrong request shows. A slot is filled with 0xff when it is
// handed out. The allocation numbered g_poolFailAt (from 1) fails.
#define MODEL_POOL_SLOTS     20
#define MODEL_POOL_SLOT_SIZE 0x40000U
static uint8_t      g_poolSlots[MODEL_POOL_SLOTS][MODEL_POOL_SLOT_SIZE] __attribute__((aligned(0x20000)));
static int          g_poolSlotTaken[MODEL_POOL_SLOTS];
static int          g_poolCached;
static unsigned int g_poolFailAt;
static unsigned int g_poolAllocationCount;
static unsigned int g_poolReleaseCount;
static struct {
    size_t   Length;
    size_t   Alignment;
    uint64_t Physical;
} g_poolRequests[64];

// Cache maintenance calls: the ranges, in order.
static struct {
    int       Invalidate;
    uintptr_t Physical;
    size_t    Length;
} g_cacheCalls[256];
static unsigned int g_cacheCallCount;

// kmalloc fails while g_denyHeap is set. g_heapLive counts the blocks that
// kmalloc handed out and kfree has not taken back.
static int          g_denyHeap;
static unsigned int g_heapLive;

// Log lines, formatted, with their level.
#define MODEL_LOG_LINES 64
static struct {
    enum OSSysLogLevel Level;
    char               Text[512];
} g_logLines[MODEL_LOG_LINES];
static unsigned int g_logCount;

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

SystemCpuCore_t*
CpuCoreCurrent(void)
{
    return &g_cores[0];
}

ArchCpuCoreBlock_t*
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
    va_list arguments;

    assert(g_lockDepth == 0);
    assert(g_logCount < MODEL_LOG_LINES);
    va_start(arguments, format);
    vsnprintf(g_logLines[g_logCount].Text, sizeof(g_logLines[0].Text), format, arguments);
    va_end(arguments);
    g_logLines[g_logCount++].Level = level;
}

// The number of log lines of level that contain text.
static unsigned int
__LogCount(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        text)
{
    unsigned int i;
    unsigned int count = 0;

    for (i = 0; i < g_logCount; i++) {
        if (g_logLines[i].Level == level && strstr(g_logLines[i].Text, text)) {
            count++;
        }
    }
    return count;
}

void*
kmalloc(
    _In_ size_t size)
{
    void* object;

    assert(g_lockDepth == 0 && !g_interruptsOff);
    if (g_denyHeap) {
        return NULL;
    }
    object = malloc(size);
    assert(object != NULL);
    g_heapLive++;
    return object;
}

void
kfree(
    _In_ void* object)
{
    if (object != NULL) {
        assert(g_heapLive > 0);
        g_heapLive--;
    }
    free(object);
}

uintptr_t
Arm64MapDevice(
    _In_ uint64_t physical,
    _In_ uint64_t length)
{
    unsigned int i;

    assert(g_lockDepth == 0);
    for (i = 0; i < MODEL_ITS_UNITS; i++) {
        if (physical == MODEL_ITS_BASE(i)) {
            assert(length == MODEL_ITS_SIZE);
            return g_its[i].DenyMap ? 0 : (uintptr_t)g_its[i].Frame;
        }
    }
    assert(!"mapping outside the ITS units");
    return 0;
}

void
SpinlockConstruct(
    _In_ Spinlock_t* spinlock)
{
    memset(spinlock, 0, sizeof(*spinlock));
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

// OS_MUTEX_INIT names the default compare of libds lists. The model's
// mutex never uses its list.
int
list_cmp_default(
    _In_ void* first,
    _In_ void* second)
{
    return first == second ? 0 : 1;
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    (void)mutex;
    assert(g_lockDepth == 0 && !g_interruptsOff && !g_mutexHeld);
    g_mutexHeld = 1;
    g_mutexLocks++;
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    (void)mutex;
    assert(g_mutexHeld && g_lockDepth == 0);
    g_mutexHeld = 0;
}

// The registry of the interrupt core: a duplicate identity is refused with
// OS_EEXISTS, as kernel/interrupts/controller/message.c does. IDs start at 1.
oserr_t
InterruptMessageControllerCreate(
    _In_  const InterruptMessageControllerIdentity_t* identity,
    _In_  const struct InterruptMessageBackend*       backend,
    _Out_ uuid_t*                                     idOut)
{
    unsigned int i;

    assert(g_lockDepth == 0 && !g_interruptsOff);
    assert(backend->Operations.Capacity && backend->Operations.AllocateOrdinal &&
        backend->Operations.SetEnabled && backend->Operations.Release && backend->Context);
    if (g_registerStatus != OS_EOK) {
        return g_registerStatus;
    }
    for (i = 0; i < g_controllerCount; i++) {
        if (!memcmp(&g_controllers[i].Identity, identity, sizeof(*identity))) {
            return OS_EEXISTS;
        }
    }
    assert(g_controllerCount < MODEL_CONTROLLERS);
    g_controllers[g_controllerCount].Identity = *identity;
    g_controllers[g_controllerCount].Backend = *backend;
    *idOut = ++g_controllerCount;
    return OS_EOK;
}

// The DMA code takes its own mutexes, so the lookup may run under the ITS
// device mutex, but never with a spinlock held or interrupts off.
oserr_t
DMADoorbellGetPciDeviceAddress(
    _In_  uint32_t  segment,
    _In_  uint16_t  requesterId,
    _In_  uint64_t  physicalPage,
    _Out_ uint64_t* deviceAddressOut)
{
    assert(g_lockDepth == 0 && !g_interruptsOff && deviceAddressOut != NULL);
    g_doorbellLookups++;
    g_doorbellSegment = segment;
    g_doorbellRequesterId = requesterId;
    g_doorbellPage = physicalPage;
    if (g_doorbellStatus != OS_EOK) {
        return g_doorbellStatus;
    }
    *deviceAddressOut = g_doorbellDeviceAddress;
    return OS_EOK;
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
    size_t       offset = 0;

    assert(g_lockDepth == 0 && !g_interruptsOff);
    assert(systemMemory == &g_machine.PhysicalMemory);
    assert(length && !boundary && alignment <= 0x10000);
    assert(allocation->Owner == NULL);
    if (alignment < 0x10000) {
        offset = alignment < 0x1000 ? 0x1000 : alignment;
    }
    assert(offset + length <= MODEL_POOL_SLOT_SIZE);
    assert(g_poolAllocationCount < sizeof(g_poolRequests) / sizeof(g_poolRequests[0]));
    g_poolRequests[g_poolAllocationCount].Length = length;
    g_poolRequests[g_poolAllocationCount].Alignment = alignment;
    g_poolRequests[g_poolAllocationCount].Physical = 0;
    if (++g_poolAllocationCount == g_poolFailAt) {
        return OS_EOOM;
    }
    for (slot = 0; slot < MODEL_POOL_SLOTS && g_poolSlotTaken[slot]; slot++) {
    }
    assert(slot < MODEL_POOL_SLOTS);
    g_poolSlotTaken[slot] = 1;
    memset(g_poolSlots[slot], 0xff, MODEL_POOL_SLOT_SIZE);
    allocation->Owner        = systemMemory;
    allocation->PhysicalBase = (paddr_t)(uintptr_t)(g_poolSlots[slot] + offset);
    allocation->Length       = (length + 0xfff) & ~(size_t)0xfff;
    allocation->Cached       = g_poolCached != 0;
    g_poolRequests[g_poolAllocationCount - 1].Physical = allocation->PhysicalBase;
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
    g_poolReleaseCount++;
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

static void
__RecordCacheCall(
    _In_ int       invalidate,
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    assert(g_cacheCallCount < sizeof(g_cacheCalls) / sizeof(g_cacheCalls[0]));
    g_cacheCalls[g_cacheCallCount].Invalidate = invalidate;
    g_cacheCalls[g_cacheCallCount].Physical = physical;
    g_cacheCalls[g_cacheCallCount].Length = length;
    g_cacheCallCount++;
}

void
ArchDataCacheClean(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __RecordCacheCall(0, physical, length);
}

void
ArchDataCacheCleanInvalidate(
    _In_ uintptr_t physical,
    _In_ size_t    length)
{
    __RecordCacheCall(1, physical, length);
}

// The unit whose control frame base is, or -1 for the redistributor.
static int
__ModelUnit(
    _In_ uintptr_t base)
{
    int i;

    for (i = 0; i < MODEL_ITS_UNITS; i++) {
        if (base == (uintptr_t)g_its[i].Frame) {
            return i;
        }
    }
    assert(base == (uintptr_t)g_redistributor);
    return -1;
}

// Find the mapped event of a device, or NULL.
static struct ModelEvent*
__ModelFindEvent(
    _In_ struct ModelIts* its,
    _In_ uint32_t         deviceId,
    _In_ uint32_t         eventId)
{
    unsigned int i;

    for (i = 0; i < its->EventCount; i++) {
        if (its->Events[i].DeviceId == deviceId && its->Events[i].EventId == eventId) {
            return &its->Events[i];
        }
    }
    return NULL;
}

static struct ModelDevice*
__ModelFindDevice(
    _In_ struct ModelIts* its,
    _In_ uint32_t         deviceId)
{
    unsigned int i;

    for (i = 0; i < its->DeviceCount; i++) {
        if (its->Devices[i].DeviceId == deviceId) {
            return &its->Devices[i];
        }
    }
    return NULL;
}

// The page size in bytes of a GITS_BASER value.
static uint64_t
__ModelPageSize(
    _In_ uint64_t baser)
{
    static const uint64_t sizes[] = { 0x1000, 0x4000, 0x10000 };
    unsigned int          field = (unsigned int)((baser >> MODEL_PAGE_SIZE_SHIFT) & 3);

    assert(field < 3);
    return sizes[field];
}

// Tell whether the device table of a unit has an entry for deviceId, as the
// ITS looks it up: in the flat table, or through a valid first level entry.
static int
__ModelHasDeviceEntry(
    _In_ struct ModelIts* its,
    _In_ uint32_t         deviceId)
{
    unsigned int i;

    for (i = 0; i < 8; i++) {
        uint64_t baser = its->Baser[i];
        uint64_t pageSize;
        uint64_t entrySize;
        uint64_t tableSize;

        if (its->BaserSetup[i].Type != MODEL_TYPE_DEVICE || !(baser & MODEL_VALID)) {
            continue;
        }
        pageSize = __ModelPageSize(baser);
        entrySize = ((baser >> MODEL_ENTRY_SIZE_SHIFT) & 0x1f) + 1;
        tableSize = ((baser & 0xff) + 1) * pageSize;
        if (!(baser & MODEL_INDIRECT)) {
            return deviceId < tableSize / entrySize;
        } else {
            uint64_t  index = deviceId / (pageSize / entrySize);
            uint64_t* level1 = (uint64_t*)(uintptr_t)MODEL_BASER_ADDRESS(baser);
            uint64_t  entry;

            if (index >= tableSize / 8) {
                return 0;
            }
            entry = level1[index];
            if (!(entry & MODEL_LVL1_VALID)) {
                return 0;
            }
            // The second level page must be a whole page of zeros the first
            // time it is used.
            assert((entry & 0x000ffffffffff000ULL) % pageSize == 0);
            return 1;
        }
    }
    return 0;
}

// The RDbase value that names the boot CPU's redistributor.
static uint64_t
__ModelTarget(
    _In_ struct ModelIts* its)
{
    if (its->Type & MODEL_TYPER_PTA) {
        return MODEL_RD_PHYSICAL >> 16;
    }
    return (*(uint64_t*)(g_redistributor + 8) >> 8) & 0xffff;
}

// Run one command. Returns 0 when the ITS cannot run it, which stalls the
// queue. Reserved fields must be zero.
static int
__ModelRunCommand(
    _In_ int             unit,
    _In_ const uint64_t* words)
{
    struct ModelIts*    its = &g_its[unit];
    unsigned int        number = (unsigned int)(words[0] & 0xff);
    uint32_t            deviceId = (uint32_t)(words[0] >> 32);
    uint32_t            eventId = (uint32_t)words[1];
    struct ModelEvent*  event;
    struct ModelDevice* device;

    __Record(ModelCommandRun, unit, number, words[2]);
    if (g_commandHook) {
        g_commandHook(unit, number, words);
    }
    if (words[3] != 0 || (words[0] & 0xffffff00ULL) != 0) {
        return 0;
    }

    switch (number) {
        case MODEL_CMD_MAPC: {
            unsigned int collection = (unsigned int)(words[2] & 0xffff);

            if (deviceId || words[1] || !(words[2] & MODEL_VALID) || collection >= 4 ||
                MODEL_RDBASE(words[2]) != __ModelTarget(its) ||
                (words[2] & ~(MODEL_VALID | 0x000fffffffffffffULL)) != 0) {
                return 0;
            }
            its->CollectionValid[collection] = 1;
            its->CollectionTarget[collection] = MODEL_RDBASE(words[2]);
            its->MapcCount++;
            return 1;
        }
        case MODEL_CMD_SYNC:
            if (deviceId || words[1] || (words[2] & 0xffff) || (words[2] >> 52) ||
                MODEL_RDBASE(words[2]) != __ModelTarget(its)) {
                return 0;
            }
            its->SyncCount++;
            return 1;
        case MODEL_CMD_MAPD:
            if ((words[1] & ~0x1fULL) || (words[2] & 0x7ff00000000000ffULL) || !(words[2] & MODEL_VALID) ||
                !__ModelHasDeviceEntry(its, deviceId) || __ModelFindDevice(its, deviceId) ||
                its->DeviceCount == 8) {
                return 0;
            }
            its->Devices[its->DeviceCount++] = (struct ModelDevice) {
                deviceId, (unsigned int)(words[1] & 0x1f) + 1, MODEL_ITT(words[2])
            };
            return 1;
        case MODEL_CMD_MAPTI: {
            uint32_t lpi = (uint32_t)(words[1] >> 32);
            uint16_t collection = (uint16_t)(words[2] & 0xffff);

            device = __ModelFindDevice(its, deviceId);
            if (!device || (words[2] & ~0xffffULL) || collection >= 4 || !its->CollectionValid[collection] ||
                lpi < 8192 || (device->EventBits < 32 && eventId >= (1U << device->EventBits)) ||
                __ModelFindEvent(its, deviceId, eventId) || its->EventCount == 32) {
                return 0;
            }
            its->Events[its->EventCount++] = (struct ModelEvent) { deviceId, eventId, lpi, collection };
            return 1;
        }
        case MODEL_CMD_INV:
        case MODEL_CMD_DISCARD:
        case MODEL_CMD_INT:
            event = __ModelFindEvent(its, deviceId, eventId);
            if (!event || (words[1] >> 32) || words[2]) {
                return 0;
            }
            if (number == MODEL_CMD_INV) {
                its->InvCount++;
            } else if (number == MODEL_CMD_DISCARD) {
                *event = its->Events[--its->EventCount];
            } else {
                assert(its->RaisedCount < 32);
                its->Raised[its->RaisedCount++] = event->Lpi;
            }
            return 1;
        default:
            return 0;
    }
}

// Run the queue from GITS_CREADR to GITS_CWRITER while the unit is enabled.
static void
__ModelRunQueue(
    _In_ int unit)
{
    struct ModelIts* its = &g_its[unit];
    uint64_t         queueSize = ((its->Cbaser & 0xff) + 1) * 0x1000;
    uint8_t*         queue = (uint8_t*)(uintptr_t)MODEL_CBASER_ADDRESS(its->Cbaser);

    if (!(its->Control & MODEL_CTLR_ENABLE) || its->HoldReadOffset) {
        return;
    }
    assert((its->Cbaser & MODEL_VALID) && queue != NULL);
    assert(its->Cwriter < queueSize && !(its->Cwriter & 0x1f));
    while (its->Creadr != its->Cwriter && !(its->Creadr & MODEL_CREADR_STALLED)) {
        uint64_t words[4];

        memcpy(words, queue + its->Creadr, sizeof(words));
        its->CommandsRun++;
        if (its->CommandsRun == its->StallAtCommand || !__ModelRunCommand(unit, words)) {
            its->Creadr |= MODEL_CREADR_STALLED;
            return;
        }
        its->Creadr = (its->Creadr + 32) % queueSize;
    }
}

static uint32_t
__ItsRead32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    int              unit = __ModelUnit(base);
    struct ModelIts* its;

    assert(unit >= 0);
    its = &g_its[unit];
    if (offset == MODEL_GITS_CTLR) {
        assert(++its->Polls < 1000);
        if (!(its->Control & MODEL_CTLR_ENABLE) && !its->NeverQuiescent) {
            return its->Control | MODEL_CTLR_QUIESCENT;
        }
        return its->Control;
    }
    if (offset == MODEL_GITS_PIDR2) {
        return its->Pidr2;
    }
    assert(!"unexpected 32-bit ITS read");
    return 0;
}

static void
__ItsWrite32(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint32_t     value)
{
    int              unit = __ModelUnit(base);
    struct ModelIts* its;
    uint32_t         before;

    assert(unit >= 0 && offset == MODEL_GITS_CTLR);
    its = &g_its[unit];
    before = its->Control;
    __Record(ModelControlWritten, unit, 0, value);
    its->Polls = 0;
    its->Control = value & ~MODEL_CTLR_QUIESCENT;
    if (its->RefuseEnable) {
        its->Control &= ~MODEL_CTLR_ENABLE;
    }
    if (!(before & MODEL_CTLR_ENABLE) && (its->Control & MODEL_CTLR_ENABLE)) {
        __ModelRunQueue(unit);
    }
}

static uint64_t
__ItsRead64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset)
{
    int              unit = __ModelUnit(base);
    struct ModelIts* its;

    if (unit < 0) {
        assert(offset == 8);
        return *(uint64_t*)(g_redistributor + offset);
    }
    its = &g_its[unit];
    if (offset == MODEL_GITS_TYPER) {
        return its->Type;
    }
    if (offset == MODEL_GITS_CBASER) {
        return its->Cbaser;
    }
    if (offset == MODEL_GITS_CWRITER) {
        return its->Cwriter;
    }
    if (offset == MODEL_GITS_CREADR) {
        assert(++its->Polls < 1000);
        return its->Creadr;
    }
    if (offset >= MODEL_GITS_BASER0 && offset < MODEL_GITS_BASER0 + 64 && !(offset & 7)) {
        return its->Baser[(offset - MODEL_GITS_BASER0) / 8];
    }
    assert(!"unexpected 64-bit ITS read");
    return 0;
}

// A GITS_BASER<n> value as the hardware keeps it: the read-only fields and
// every fixed field replaced.
static uint64_t
__ModelBaserValue(
    _In_ const struct ModelBaserSetup* setup,
    _In_ uint64_t                      value)
{
    value &= ~((7ULL << MODEL_TYPE_SHIFT) | (0x1fULL << MODEL_ENTRY_SIZE_SHIFT));
    value |= (uint64_t)setup->Type << MODEL_TYPE_SHIFT;
    value |= (uint64_t)(setup->EntrySize - 1) << MODEL_ENTRY_SIZE_SHIFT;
    if (setup->FixedPageSize != MODEL_FIXED_NONE) {
        value = (value & ~MODEL_PAGE_SIZE_MASK) | ((uint64_t)setup->FixedPageSize << MODEL_PAGE_SIZE_SHIFT);
    }
    if (setup->RefuseIndirect) {
        value &= ~MODEL_INDIRECT;
    }
    if (value & MODEL_VALID) {
        value = (value & ~setup->ValidFixedMask) | (setup->ValidFixedValue & setup->ValidFixedMask);
    }
    return (value & ~setup->FixedMask) | (setup->FixedValue & setup->FixedMask);
}

static void
__ItsWrite64(
    _In_ uintptr_t    base,
    _In_ unsigned int offset,
    _In_ uint64_t     value)
{
    int              unit = __ModelUnit(base);
    struct ModelIts* its;

    assert(unit >= 0);
    its = &g_its[unit];
    if (offset == MODEL_GITS_CBASER) {
        // The queue may only change while the unit is off.
        assert(!(its->Control & MODEL_CTLR_ENABLE));
        assert(!(value & MODEL_VALID) || MODEL_CBASER_ADDRESS(value) != 0);
        __Record(ModelCbaserWritten, unit, 0, value);
        its->Cbaser = (value & ~its->CbaserFixedMask) | (its->CbaserFixedValue & its->CbaserFixedMask);
        its->Creadr = 0;
        return;
    }
    if (offset == MODEL_GITS_CWRITER) {
        __Record(ModelCwriterWritten, unit, 0, value);
        its->Polls = 0;
        its->Cwriter = value;
        __ModelRunQueue(unit);
        return;
    }
    if (offset >= MODEL_GITS_BASER0 && offset < MODEL_GITS_BASER0 + 64 && !(offset & 7)) {
        unsigned int index = (offset - MODEL_GITS_BASER0) / 8;

        // The tables may only change while the unit is off. A register
        // that is not implemented is read as zero and ignores writes.
        assert(!(its->Control & MODEL_CTLR_ENABLE));
        assert(!(value & MODEL_VALID) || MODEL_BASER_ADDRESS(value) != 0);
        __Record(ModelBaserWritten, unit, index, value);
        if (its->BaserSetup[index].Type != 0) {
            its->Baser[index] = __ModelBaserValue(&its->BaserSetup[index], value);
        }
        return;
    }
    assert(!"unexpected 64-bit ITS write");
}

static uint64_t
__ReadSystem(
    _In_ const char* name)
{
    if (!strcmp(name, "cntfrq_el0")) {
        return g_counterFrequency;
    }
    if (!strcmp(name, "cntpct_el0")) {
        return ++g_counter;
    }
    assert(!"unexpected system register read");
    return 0;
}

#undef ARM64_READ_SYSTEM
#undef ARM64_RELAX
#define ARM64_READ_SYSTEM(name, value) ((value) = __ReadSystem(#name))
#define ARM64_RELAX()                  ((void)0)
#define GIC_READ_SYSTEM(name, value) ((value) = __ReadSystem(#name))
#define GIC_RELAX()                  ((void)0)
#define ITS_BARRIER()                __Record(ModelBarrier, -1, 0, 0)
#include "../../kernel/arch/aarch64/cpu/poll.c"
#include "../../kernel/arch/aarch64/interrupts/gic/lpi/lpi.c"
#include "../../kernel/arch/aarch64/interrupts/gic/its/its.c"
#include "../../kernel/arch/aarch64/interrupts/gic/its/its-commands.c"
#include "../../kernel/arch/aarch64/interrupts/gic/its/its-device.c"
#include "../../kernel/arch/aarch64/platform/platform.c"
#include "../../kernel/arch/aarch64/boards/generic/interrupts.c"

// The MADT descriptions of the units.
static Arm64ItsDescription_t g_descriptions[MODEL_ITS_UNITS];

// Set up one unit as QEMU virt has it: a GICv3 ITS with physical LPIs,
// 12-byte ITT entries, 16 EventID and 16 DeviceID bits, processor numbers
// as targets, a device table in GITS_BASER0 and a collection table in
// GITS_BASER1 with 8-byte entries, and every page size and Indirect
// accepted.
static void
__ModelResetUnit(
    _In_ int unit)
{
    struct ModelIts* its = &g_its[unit];
    unsigned int     i;

    memset(its, 0, sizeof(*its));
    its->Type  = MODEL_TYPER(12, 16, 16);
    its->Pidr2 = 0x3b;
    for (i = 0; i < 8; i++) {
        its->BaserSetup[i].FixedPageSize = MODEL_FIXED_NONE;
    }
    its->BaserSetup[0].Type = MODEL_TYPE_DEVICE;
    its->BaserSetup[0].EntrySize = 8;
    its->BaserSetup[1].Type = MODEL_TYPE_COLLECTION;
    its->BaserSetup[1].EntrySize = 8;
}

// Put the reset values into the GITS_BASER<n> registers after a test has
// changed the setup.
static void
__ModelApplyBaserSetup(
    _In_ int unit)
{
    unsigned int i;

    for (i = 0; i < 8; i++) {
        g_its[unit].Baser[i] = g_its[unit].BaserSetup[i].Type ?
            __ModelBaserValue(&g_its[unit].BaserSetup[i], 0) : 0;
    }
}

static void
__ModelReset(void)
{
    int i;

    for (i = 0; i < MODEL_ITS_UNITS; i++) {
        __ModelResetUnit(i);
        __ModelApplyBaserSetup(i);
        g_descriptions[i].Identifier = (uint32_t)i;
        g_descriptions[i].Base = MODEL_ITS_BASE(i);
        g_descriptions[i].Length = MODEL_ITS_SIZE;
    }

    // The ITS records and the device records live until shutdown in the
    // kernel, so free them here.
    for (i = 0; i < (int)g_itsUnitCount; i++) {
        while (g_itsUnits[i].Devices) {
            struct Arm64ItsDevice* device = g_itsUnits[i].Devices;

            g_itsUnits[i].Devices = device->Link;
            free(device);
        }
    }
    free(g_itsUnits);
    g_itsUnits = NULL;
    g_itsUnitCount = 0;

    // The LPI tables live until shutdown in the kernel, so put gicv3-lpi.c
    // back to its boot state by hand.
    g_lpiState = LpiTablesMissing;
    g_propertyTable = NULL;
    memset(&g_propertyMemory, 0, sizeof(g_propertyMemory));
    memset(&g_pendingMemory, 0, sizeof(g_pendingMemory));
    memset(g_lpiTaken, 0, sizeof(g_lpiTaken));

    memset(&g_arm64Platform, 0, sizeof(g_arm64Platform));
    memset(g_cores, 0, sizeof(g_cores));
    memset(g_redistributor, 0, sizeof(g_redistributor));
    memset(g_poolSlotTaken, 0, sizeof(g_poolSlotTaken));
    memset(g_poolRequests, 0, sizeof(g_poolRequests));
    g_machine.Processor.NumberOfCores = 1;
    g_machine.Processor.Cores = g_cores;
    g_cores[0].PlatformData.Gic.RedistributorPhysical = MODEL_RD_PHYSICAL;
    g_cores[0].PlatformData.Gic.Redistributor = (uintptr_t)g_redistributor;
    g_counter = 0;
    g_counterFrequency = 100;
    g_lockDepth = 0;
    g_poolCached = 0;
    g_poolFailAt = g_poolAllocationCount = g_poolReleaseCount = 0;
    g_cacheCallCount = 0;
    g_denyHeap = 0;
    g_heapLive = 0;
    g_logCount = 0;
    g_recordCount = 0;
    g_mutexHeld = 0;
    g_interruptsOff = 0;
    g_mutexLocks = 0;
    memset(g_controllers, 0, sizeof(g_controllers));
    g_controllerCount = 0;
    g_registerStatus = OS_EOK;
    g_doorbellStatus = OS_ENOENT;
    g_doorbellDeviceAddress = 0;
    g_doorbellLookups = 0;
    g_doorbellSegment = 0;
    g_doorbellRequesterId = 0;
    g_doorbellPage = 0;
    g_commandHook = NULL;
}

// Give the boot CPU's redistributor its GICR_TYPER: the processor number in
// bits 23:8, with Last (bit 4) and an affinity in bits 63:32 around it.
static void
__ModelSetProcessorNumber(
    _In_ unsigned int number)
{
    *(uint64_t*)(g_redistributor + 8) = (0x0102ULL << 32) | ((uint64_t)number << 8) | (1ULL << 4) | 1ULL;
}

// Turn LPIs on with the production LPI tables, as the GICv3 backend does.
// The two tables take the first two pool allocations.
static void
__ModelLpisOn(void)
{
    struct Arm64GicLpiTables tables;

    assert(Arm64GicLpiCreateTables(&tables) == OS_EOK);
    assert(Arm64GicLpiMarkTablesInUse() == OS_EOK);
}

// The number of the first record of kind for unit at or after start, or
// g_recordCount when there is none.
static unsigned int
__FindRecord(
    _In_ unsigned int        start,
    _In_ enum ModelEventKind kind,
    _In_ int                 unit)
{
    unsigned int i;

    for (i = start; i < g_recordCount; i++) {
        if (g_records[i].Kind == kind && (g_records[i].Unit == unit || kind == ModelBarrier)) {
            return i;
        }
    }
    return g_recordCount;
}

// The LPI a doorbell write of eventId by deviceId would raise on a unit, or
// 0 when the unit drops the write.
static uint32_t
__ModelTranslate(
    _In_ int      unit,
    _In_ uint32_t deviceId,
    _In_ uint32_t eventId)
{
    struct ModelEvent* event = __ModelFindEvent(&g_its[unit], deviceId, eventId);

    if (!(g_its[unit].Control & MODEL_CTLR_ENABLE) || !event ||
        !g_its[unit].CollectionValid[event->Collection]) {
        return 0;
    }
    return event->Lpi;
}
