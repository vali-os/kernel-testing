// Compile the production ITS code against the ITS register model
// (its_model.inc) and check the device records and the four message backend
// calls of its-device.c: creating a device controller, AllocateOrdinal,
// SetEnabled, Release and Capacity, with the exact command words, every
// failure point and its rollback, and the lock rules.

// The fake device pool of its_model.inc hands out host addresses as
// physical addresses. An identity limit above every user address makes
// Arm64RamKernelAddress return them unchanged.
#define ARM64_BOOT_IDENTITY_LIMIT (1ULL << 47)

#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arch/utils.h>
#include <component/cpu.h>
#include <machine.h>
#include <log.h>
#include "../../kernel/components/cpu_private.h"
#include <arm64/cpu.h>
#include <arm64/gic-ids.h>
#include <arm64/gic-its.h>
#include <arm64/its.h>
#include <arm64/lpi.h>
#include <arm64/memory.h>
#include <arm64/platform.h>
#include "../../kernel/arch/aarch64/interrupts/gic/its/its-unit.h"

#include "its_model.inc"

// The pool allocations the LPI tables take before any ITS table, and the
// allocations of one unit: the first level of the device table, the
// collection table and the command queue.
#define LPI_TABLE_ALLOCATIONS 2U
#define UNIT_ALLOCATIONS      3U

// The first LPI and the doorbell of unit 0.
#define FIRST_LPI     8192U
#define DOORBELL_UNIT0 (MODEL_ITS_BASE(0) + 0x10040ULL)

// The processor number of the boot CPU, which SYNC names on QEMU's ITS.
#define TARGET 3ULL

// The DeviceIDs of the tests. 9000 lives in another second level page of
// the device table than 8 (8192 DeviceIDs per 64 KiB page).
#define DEVICE_A 8U
#define DEVICE_B 9000U

// Bring up count units with LPIs on, as the platform hook does.
static void
__Boot(
    _In_ unsigned int count)
{
    __ModelSetProcessorNumber((unsigned int)TARGET);
    g_arm64Platform.Gic.ItsCount = count;
    g_arm64Platform.Gic.ItsControllers = g_descriptions;
    __ModelLpisOn();
    assert(Arm64BoardInterruptInitialize(0, 64) == OS_EOK);
    assert(g_lockDepth == 0 && !g_mutexHeld);
}

static Arm64ItsUnit_t*
__Unit(
    _In_ unsigned int index)
{
    assert(index < g_itsUnitCount && g_itsUnits[index].State == Arm64ItsUnitReady);
    return &g_itsUnits[index];
}

// A PciFunction identity in segment 0.
static InterruptMessageControllerIdentity_t
__Identity(
    _In_ uint32_t requesterId)
{
    InterruptMessageControllerIdentity_t identity = {
        .Version = 1, .Kind = InterruptMessageControllerKindPciFunction,
        .FirmwareNode = 0, .RequesterId = requesterId
    };
    return identity;
}

// Create the controller of deviceId on a unit and return its backend.
static const struct InterruptMessageBackend*
__Create(
    _In_ Arm64ItsUnit_t* unit,
    _In_ uint32_t        deviceId,
    _In_ uint32_t        requesterId)
{
    InterruptMessageControllerIdentity_t identity = __Identity(requesterId);
    uuid_t                               id = 0;

    assert(Arm64ItsCreateDeviceController(unit, deviceId, &identity, Arm64ItsDoorbellPhysical, &id) == OS_EOK);
    assert(id >= 1 && id <= g_controllerCount && !g_mutexHeld && g_lockDepth == 0);
    return &g_controllers[id - 1].Backend;
}

static struct Arm64ItsDevice*
__Device(
    _In_ const struct InterruptMessageBackend* backend)
{
    return backend->Context;
}

// The number of records in a unit's device list.
static unsigned int
__DeviceCount(
    _In_ const Arm64ItsUnit_t* unit)
{
    const struct Arm64ItsDevice* device;
    unsigned int                 count = 0;

    for (device = unit->Devices; device != NULL; device = device->Link) {
        count++;
    }
    return count;
}

// AllocateOrdinal as the interrupt core calls it: thread context, with a
// resource the core has zeroed. The call must take the mutex once and give
// it back, and leave no spinlock held.
static oserr_t
__Allocate(
    _In_  const struct InterruptMessageBackend* backend,
    _In_  uint32_t                              ordinal,
    _Out_ InterruptControllerResource_t*        resource)
{
    unsigned int locks = g_mutexLocks;
    oserr_t      status;

    memset(resource, 0, sizeof(*resource));
    status = backend->Operations.AllocateOrdinal(backend->Context, ordinal, resource);
    assert(g_lockDepth == 0 && !g_mutexHeld);
    assert(g_mutexLocks == locks + (ordinal < backend->Operations.Capacity(backend->Context) ? 1 : 0));
    return status;
}

// SetEnabled as the core calls it: interrupts off, so no mutex, no heap and
// no pool may be used.
static oserr_t
__SetEnabled(
    _In_ const struct InterruptMessageBackend* backend,
    _In_ const InterruptControllerResource_t*  resource,
    _In_ int                                   enable)
{
    oserr_t status;

    g_interruptsOff = 1;
    status = backend->Operations.SetEnabled(backend->Context, resource, enable);
    g_interruptsOff = 0;
    assert(g_lockDepth == 0 && !g_mutexHeld);
    return status;
}

// Release as the core calls it for a kernel handler that releases itself:
// in interrupt context, with the same limits as SetEnabled.
static oserr_t
__Release(
    _In_ const struct InterruptMessageBackend* backend,
    _In_ const InterruptControllerResource_t*  resource,
    _In_ int                                   retire)
{
    oserr_t status;

    g_interruptsOff = 1;
    status = backend->Operations.Release(backend->Context, resource, retire);
    g_interruptsOff = 0;
    assert(g_lockDepth == 0 && !g_mutexHeld);
    return status;
}

// The words of the command at a byte offset in a unit's queue.
static const uint64_t*
__Command(
    _In_ const Arm64ItsUnit_t* unit,
    _In_ unsigned int          offset)
{
    return (const uint64_t*)(uintptr_t)(unit->CommandQueue.PhysicalBase + offset % 0x1000);
}

// Check count commands in a unit's queue from offset on against expected,
// and that the ITS ran them all.
static void
__CheckCommands(
    _In_ const Arm64ItsUnit_t* unit,
    _In_ unsigned int          offset,
    _In_ const uint64_t        (*expected)[4],
    _In_ unsigned int          count)
{
    unsigned int i;

    for (i = 0; i < count; i++) {
        const uint64_t* words = __Command(unit, offset + i * 32);

        if (memcmp(words, expected[i], 32) != 0) {
            fprintf(stderr, "command %u: %llx %llx %llx %llx\n", i, (unsigned long long)words[0],
                (unsigned long long)words[1], (unsigned long long)words[2], (unsigned long long)words[3]);
            assert(!"command words differ");
        }
    }
    assert(unit->CommandOffset == (offset + count * 32) % 0x1000);
}

// The command words, written out by hand from the GIC specification.
#define MAPD(device, bits, itt) { ((uint64_t)(device) << 32) | 0x08, (bits) - 1, (1ULL << 63) | (itt), 0 }
#define MAPTI(device, event, lpi) { ((uint64_t)(device) << 32) | 0x0a, ((uint64_t)(lpi) << 32) | (event), 0, 0 }
#define INV(device, event) { ((uint64_t)(device) << 32) | 0x0c, (event), 0, 0 }
#define DISCARD(device, event) { ((uint64_t)(device) << 32) | 0x0f, (event), 0, 0 }
#define SYNC { 0x05, 0, TARGET << 16, 0 }

// The enable bit in an LPI's property byte.
static int
__LpiEnabled(
    _In_ uint32_t lpi)
{
    return g_propertyTable[lpi - FIRST_LPI] & 1;
}

// Tell whether an LPI is taken in the free set of gicv3-lpi.c.
static int
__LpiTaken(
    _In_ uint32_t lpi)
{
    unsigned int bit = lpi - FIRST_LPI;

    return (g_lpiTaken[bit / 64] >> (bit % 64)) & 1;
}

static enum __ItsEventState
__EventState(
    _In_ const struct InterruptMessageBackend* backend,
    _In_ uint32_t                              eventId)
{
    return __Device(backend)->Events[eventId].State;
}

// Let a unit run commands again after an injected stall or a held read
// offset, as if the hardware had recovered. Production code never does this:
// a failed unit stays failed. Tests use it to show that a failed call left
// the device record so that the next call can work.
static void
__RecoverUnit(
    _In_ unsigned int index)
{
    Arm64ItsUnit_t* unit = &g_itsUnits[index];

    g_its[index].StallAtCommand = 0;
    g_its[index].HoldReadOffset = 0;
    g_its[index].Creadr = g_its[index].Cwriter;
    unit->CommandOffset = (unsigned int)g_its[index].Cwriter;
    unit->State = Arm64ItsUnitReady;
}

// The device whose event states __CheckMiddleStates looks at, and how many
// MAPTI and DISCARD commands it saw.
static const struct InterruptMessageBackend* g_watchedDevice;
static unsigned int                          g_watchedMaps;
static unsigned int                          g_watchedDiscards;

// While the ITS runs MAPTI for an event, AllocateOrdinal holds the event in
// Mapping. While it runs DISCARD, Release holds it in Releasing. So neither
// event can be taken or used by another call in the meantime.
static void
__CheckMiddleStates(
    _In_ int             unit,
    _In_ unsigned int    number,
    _In_ const uint64_t* words)
{
    struct Arm64ItsDevice* device = g_watchedDevice->Context;
    uint32_t               eventId = (uint32_t)words[1];

    (void)unit;
    if (number == MODEL_CMD_MAPTI) {
        assert(device->Events[eventId].State == ItsEventMapping);
        g_watchedMaps++;
    } else if (number == MODEL_CMD_DISCARD) {
        assert(device->Events[eventId].State == ItsEventReleasing);
        assert(device->Events[eventId].Lpi != 0);
        g_watchedDiscards++;
    }
}

// Creating controllers: covered and uncovered DeviceIDs, duplicates, a failed
// unit and failed allocations. Creating sends no command and allocates no
// table.
static void
__TestCreate(void)
{
    InterruptMessageControllerIdentity_t identity = __Identity(0x0108);
    const struct InterruptMessageBackend* backend;
    Arm64ItsUnit_t*                       unit;
    unsigned int                          commands;
    unsigned int                          allocations;
    unsigned int                          heap;
    uuid_t                                id = 0xdead;

    __ModelReset();
    __Boot(2);
    unit = __Unit(0);
    commands = g_its[0].CommandsRun;
    allocations = g_poolAllocationCount;
    heap = g_heapLive;

    backend = __Create(unit, DEVICE_A, 0x0108);
    assert(g_controllerCount == 1 && __DeviceCount(unit) == 1);
    assert(!memcmp(&g_controllers[0].Identity, &identity, sizeof(identity)));

    // DISCARD makes the ITS drop the late writes of an event, so the backend
    // tells the interrupt core that a released LPI can be given out again.
    assert(backend->LateWrites == InterruptMessageLateWritesDropped);
    assert(__Device(backend)->DeviceId == DEVICE_A && __Device(backend)->Unit == unit);
    assert(backend->Operations.Capacity(backend->Context) == 256);
    assert(g_its[0].CommandsRun == commands && g_poolAllocationCount == allocations);
    assert(g_mutexLocks == 1 && g_heapLive == heap + 1);

    // A DeviceID past the device table is refused before anything is
    // created.
    identity = __Identity(0x0200);
    assert(Arm64ItsCreateDeviceController(unit, 65536, &identity, Arm64ItsDoorbellPhysical, &id) == OS_ENOTSUPPORTED);
    assert(id == 0xdead && g_controllerCount == 1 && __DeviceCount(unit) == 1 && g_mutexLocks == 1);
    assert(g_heapLive == heap + 1);

    // A second record for DeviceID 8 is refused, also under another
    // identity, and the log names both identities.
    assert(Arm64ItsCreateDeviceController(unit, DEVICE_A, &identity, Arm64ItsDoorbellPhysical, &id) == OS_EEXISTS);
    assert(id == 0xdead && g_controllerCount == 1 && __DeviceCount(unit) == 1 && g_heapLive == heap + 1);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "GICv3 ITS 0: DeviceID 8 already belongs to kind 4 node 0 requester 108, "
        "refused for kind 4 node 0 requester 200") == 1);

    // An identity that already has a controller is refused by the registry,
    // and the new record is not kept.
    identity = __Identity(0x0108);
    assert(Arm64ItsCreateDeviceController(unit, DEVICE_B, &identity, Arm64ItsDoorbellPhysical, &id) == OS_EEXISTS);
    assert(id == 0xdead && __DeviceCount(unit) == 1 && g_heapLive == heap + 1);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "registering DeviceID 9000 as kind 4 node 0 requester 108 failed") == 1);

    // A registration that fails leaves no record, so the DeviceID can be
    // created again afterwards.
    identity = __Identity(0x0109);
    g_registerStatus = OS_EOOM;
    assert(Arm64ItsCreateDeviceController(unit, DEVICE_B, &identity, Arm64ItsDoorbellPhysical, &id) == OS_EOOM);
    assert(id == 0xdead && __DeviceCount(unit) == 1 && g_controllerCount == 1 && g_heapLive == heap + 1);
    g_registerStatus = OS_EOK;

    // The record cannot be allocated.
    g_denyHeap = 1;
    assert(Arm64ItsCreateDeviceController(unit, DEVICE_B, &identity, Arm64ItsDoorbellPhysical, &id) == OS_EOOM);
    g_denyHeap = 0;
    assert(id == 0xdead && __DeviceCount(unit) == 1 && g_controllerCount == 1 && g_heapLive == heap + 1);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "allocating the record of DeviceID 9000 failed") == 1);

    (void)__Create(unit, DEVICE_B, 0x0109);
    assert(__DeviceCount(unit) == 2 && g_controllerCount == 2);

    // The same DeviceID on another unit is another device.
    (void)__Create(__Unit(1), DEVICE_A, 0x0300);
    assert(__DeviceCount(__Unit(1)) == 1 && __DeviceCount(unit) == 2 && g_heapLive == heap + 3);
    assert(g_its[0].CommandsRun == commands && g_poolAllocationCount == allocations);

    // A failed unit refuses new devices.
    unit->State = Arm64ItsUnitFailed;
    identity = __Identity(0x0400);
    assert(Arm64ItsCreateDeviceController(unit, 12, &identity, Arm64ItsDoorbellPhysical, &id) == OS_EDEVFAULT);
    assert(id == 0xdead && __DeviceCount(unit) == 2 && g_heapLive == heap + 3);
    assert(!g_mutexHeld && g_lockDepth == 0);
}

// The first allocation of a device gives the ITS its ITT, later ones do not.
static void
__TestAllocate(void)
{
    const struct InterruptMessageBackend* backend;
    InterruptControllerResource_t         resource;
    Arm64ItsUnit_t*                       unit;
    uint64_t*                             level1;
    uint64_t                              itt;
    unsigned int                          offset;
    unsigned int                          commands;

    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    level1 = (uint64_t*)(uintptr_t)unit->DeviceTable.Memory.PhysicalBase;
    backend = __Create(unit, DEVICE_A, 0x0108);

    // First allocation: the ITT (one zeroed 4 KiB page, 4 KiB aligned), the
    // second level page of DeviceID 8, then MAPD and SYNC, MAPTI, INV, SYNC.
    offset = unit->CommandOffset;
    assert(__Allocate(backend, 0, &resource) == OS_EOK);
    assert(g_poolAllocationCount == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS + 2);
    assert(g_poolRequests[5].Length == 0x1000 && g_poolRequests[5].Alignment == 0x1000);
    assert(g_poolRequests[6].Length == 0x10000 && g_poolRequests[6].Alignment == 0x10000);
    itt = g_poolRequests[5].Physical;
    assert(__Device(backend)->Itt.PhysicalBase == itt);
    assert(level1[0] == (g_poolRequests[6].Physical | MODEL_LVL1_VALID));
    {
        const uint64_t expected[][4] = {
            MAPD(DEVICE_A, 8, itt), SYNC, MAPTI(DEVICE_A, 0, FIRST_LPI), INV(DEVICE_A, 0), SYNC
        };

        __CheckCommands(unit, offset, expected, 5);
    }
    assert(g_its[0].DeviceCount == 1 && g_its[0].Devices[0].Itt == itt && g_its[0].Devices[0].EventBits == 8);

    // One line names the mapped device, so a boot log shows which devices
    // use the ITS.
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS device mapped: id=0 device-id=8 itt=") == 1);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "event-id-bits=8 node=0 requester=0108") == 1);

    // One line per mapped event names its LPI, so a boot log shows which LPI
    // each reservation got.
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS event mapped: id=0 device-id=8 event-id=0 lpi=8192") == 1);

    // The resource: the LPI, the EventID, no line, the doorbell and the
    // EventID as data. The LPI is disabled and raised by event 0.
    assert(resource.TableIndex == FIRST_LPI && resource.Token == 0 && resource.Line == INTERRUPT_NONE);
    assert(resource.Message.Address == DOORBELL_UNIT0 && resource.Message.Data == 0);
    assert(__ModelTranslate(0, DEVICE_A, 0) == FIRST_LPI && !__LpiEnabled(FIRST_LPI));
    assert(__EventState(backend, 0) == ItsEventMapped && __Device(backend)->Events[0].Lpi == FIRST_LPI);

    // A later allocation sends no MAPD and allocates nothing.
    offset = unit->CommandOffset;
    assert(__Allocate(backend, 1, &resource) == OS_EOK);
    assert(g_poolAllocationCount == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS + 2);
    {
        const uint64_t expected[][4] = { MAPTI(DEVICE_A, 1, FIRST_LPI + 1), INV(DEVICE_A, 1), SYNC };

        __CheckCommands(unit, offset, expected, 3);
    }
    assert(resource.TableIndex == FIRST_LPI + 1 && resource.Token == 1 && resource.Message.Data == 1);
    assert(g_its[0].DeviceCount == 1);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS device mapped") == 1);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS event mapped: id=0 device-id=8 event-id=1 lpi=8193") == 1);

    // A mapped ordinal is busy. Nothing is sent, no LPI is taken and no
    // event line is logged.
    commands = g_its[0].CommandsRun;
    assert(__Allocate(backend, 0, &resource) == OS_EBUSY);
    assert(g_its[0].CommandsRun == commands && !__LpiTaken(FIRST_LPI + 2));
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS event mapped") == 2);

    // The last EventID of the ITT works, the next one is refused.
    assert(__Allocate(backend, 255, &resource) == OS_EOK);
    assert(resource.Token == 255 && resource.Message.Data == 255 && resource.TableIndex == FIRST_LPI + 2);
    assert(__ModelTranslate(0, DEVICE_A, 255) == FIRST_LPI + 2);
    commands = g_its[0].CommandsRun;
    assert(__Allocate(backend, 256, &resource) == OS_EINVALPARAMS);
    assert(g_its[0].CommandsRun == commands);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "EventID 256 of DeviceID 8 is past the 256 events of its ITT") == 1);
}

// A unit with fewer EventID bits than an ITT page holds gives the device
// fewer events, and MAPD says so.
static void
__TestFewEventBits(void)
{
    const struct InterruptMessageBackend* backend;
    InterruptControllerResource_t         resource;
    Arm64ItsUnit_t*                       unit;
    unsigned int                          offset;

    __ModelReset();
    g_its[0].Type = MODEL_TYPER(8, 5, 16);
    __Boot(1);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    assert(backend->Operations.Capacity(backend->Context) == 32);
    offset = unit->CommandOffset;
    assert(__Allocate(backend, 31, &resource) == OS_EOK);
    {
        const uint64_t expected[][4] = {
            MAPD(DEVICE_A, 5, __Device(backend)->Itt.PhysicalBase), SYNC,
            MAPTI(DEVICE_A, 31, FIRST_LPI), INV(DEVICE_A, 31), SYNC
        };

        __CheckCommands(unit, offset, expected, 5);
    }
    assert(__Allocate(backend, 32, &resource) == OS_EINVALPARAMS);

    // A resource whose EventID is past the ITT is refused by SetEnabled and
    // Release.
    resource.Token = 32;
    assert(__SetEnabled(backend, &resource, 1) == OS_EINVALPARAMS);
    assert(__Release(backend, &resource, 0) == OS_EINVALPARAMS);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "DeviceID 8 has no EventID 32") == 2);
}

// Every failure point of AllocateOrdinal and what it leaves behind.
static void
__TestAllocateFailures(void)
{
    const struct InterruptMessageBackend* backend;
    InterruptControllerResource_t         resource;
    Arm64ItsUnit_t*                       unit;
    uint64_t                              itt;
    unsigned int                          commands;
    unsigned int                          offset;
    unsigned int                          word;

    // The ITT cannot be allocated: nothing is sent, the event is free and
    // the next try works.
    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    commands = g_its[0].CommandsRun;
    g_poolFailAt = g_poolAllocationCount + 1;
    assert(__Allocate(backend, 0, &resource) == OS_EOOM);
    assert(g_its[0].CommandsRun == commands && __EventState(backend, 0) == ItsEventFree);
    assert(__Device(backend)->State == ItsDeviceNoTable && !__LpiTaken(FIRST_LPI));
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "no ITT for DeviceID 8") == 1);
    assert(__Allocate(backend, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI);

    // The second level page cannot be allocated: the ITT is kept, and the
    // next try sends MAPD with the same ITT.
    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    g_poolFailAt = g_poolAllocationCount + 2;
    assert(__Allocate(backend, 0, &resource) == OS_EOOM);
    itt = g_poolRequests[LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS].Physical;
    assert(__Device(backend)->State == ItsDeviceTableAllocated && __Device(backend)->Itt.PhysicalBase == itt);
    assert(__EventState(backend, 0) == ItsEventFree && !__LpiTaken(FIRST_LPI));
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "no device table entry for DeviceID 8") == 1);
    offset = unit->CommandOffset;
    assert(__Allocate(backend, 0, &resource) == OS_EOK);
    assert(g_poolAllocationCount == LPI_TABLE_ALLOCATIONS + UNIT_ALLOCATIONS + 3);
    assert(((const uint64_t*)__Command(unit, offset))[2] == ((1ULL << 63) | itt));

    // MAPD stalls: the unit fails, the event is free, no LPI was taken and
    // the ITT is kept. Once the unit runs commands again, MAPD is sent again
    // with the same ITT.
    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    g_its[0].StallAtCommand = g_its[0].CommandsRun + 1;
    assert(__Allocate(backend, 0, &resource) == OS_EDEVFAULT);
    assert(unit->State == Arm64ItsUnitFailed && g_its[0].DeviceCount == 0);
    assert(__EventState(backend, 0) == ItsEventFree && !__LpiTaken(FIRST_LPI));
    assert(__Device(backend)->State == ItsDeviceTableAllocated);
    itt = __Device(backend)->Itt.PhysicalBase;
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "MAPD of DeviceID 8") == 1);

    // While the unit is failed, every allocation answers OS_EDEVFAULT and
    // takes nothing.
    assert(__Allocate(backend, 0, &resource) == OS_EDEVFAULT);
    assert(__EventState(backend, 0) == ItsEventFree && !__LpiTaken(FIRST_LPI));
    __RecoverUnit(0);
    offset = unit->CommandOffset;
    assert(__Allocate(backend, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI);
    {
        const uint64_t expected[][4] = {
            MAPD(DEVICE_A, 8, itt), SYNC, MAPTI(DEVICE_A, 0, FIRST_LPI), INV(DEVICE_A, 0), SYNC
        };

        __CheckCommands(unit, offset, expected, 5);
    }

    // MAPTI stalls: the ITS state of the event is unknown, so the event is
    // unusable and the LPI stays taken. The ordinal stays busy, and the next
    // one gets the next LPI.
    commands = g_its[0].CommandsRun;
    g_its[0].StallAtCommand = commands + 1;
    assert(__Allocate(backend, 1, &resource) == OS_EDEVFAULT);
    assert(__EventState(backend, 1) == ItsEventUnusable && __Device(backend)->Events[1].Lpi == FIRST_LPI + 1);
    assert(__LpiTaken(FIRST_LPI + 1));
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "MAPTI of DeviceID 8 EventID 1 to LPI 8193 failed") == 1);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS event mapped: id=0 device-id=8 event-id=1") == 0);
    __RecoverUnit(0);
    assert(__Allocate(backend, 1, &resource) == OS_EBUSY);
    assert(__Allocate(backend, 2, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI + 2);

    // The same when the group fails after MAPTI ran (at INV).
    g_its[0].StallAtCommand = g_its[0].CommandsRun + 2;
    assert(__Allocate(backend, 3, &resource) == OS_EDEVFAULT);
    assert(__EventState(backend, 3) == ItsEventUnusable && __LpiTaken(FIRST_LPI + 3));

    // No LPI is free: the event is free again, the device stays mapped, and
    // once an LPI is free the allocation works.
    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    for (word = 0; word < LPI_SET_WORDS; word++) {
        g_lpiTaken[word] = UINT64_MAX;
    }
    assert(__Allocate(backend, 0, &resource) == OS_EOOM);
    assert(__EventState(backend, 0) == ItsEventFree && __Device(backend)->State == ItsDeviceMapped);
    assert(g_its[0].EventCount == 0 && g_its[0].DeviceCount == 1);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "no LPI for DeviceID 8 EventID 0") == 1);
    g_lpiTaken[0] &= ~(1ULL << 5);
    offset = unit->CommandOffset;
    assert(__Allocate(backend, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI + 5);
    {
        const uint64_t expected[][4] = { MAPTI(DEVICE_A, 0, FIRST_LPI + 5), INV(DEVICE_A, 0), SYNC };

        __CheckCommands(unit, offset, expected, 3);
    }
}

// SetEnabled sets or clears the enable bit, then sends INV and SYNC.
static void
__TestSetEnabled(void)
{
    const struct InterruptMessageBackend* backend;
    InterruptControllerResource_t         resource;
    InterruptControllerResource_t         wrong;
    InterruptControllerResource_t         other;
    Arm64ItsUnit_t*                       unit;
    unsigned int                          commands;
    unsigned int                          offset;

    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    assert(__Allocate(backend, 4, &resource) == OS_EOK);

    offset = unit->CommandOffset;
    assert(__SetEnabled(backend, &resource, 1) == OS_EOK);
    assert(__LpiEnabled(FIRST_LPI));
    {
        const uint64_t expected[][4] = { INV(DEVICE_A, 4), SYNC };

        __CheckCommands(unit, offset, expected, 2);
    }

    offset = unit->CommandOffset;
    assert(__SetEnabled(backend, &resource, 0) == OS_EOK);
    assert(!__LpiEnabled(FIRST_LPI));
    {
        const uint64_t expected[][4] = { INV(DEVICE_A, 4), SYNC };

        __CheckCommands(unit, offset, expected, 2);
    }
    assert(__EventState(backend, 4) == ItsEventMapped);

    // A resource whose Token names the mapped event 4 but whose TableIndex
    // is the LPI of event 5 is refused by SetEnabled and Release. Event 4,
    // its LPI and both property bytes stay as they were.
    assert(__Allocate(backend, 5, &other) == OS_EOK && other.TableIndex == FIRST_LPI + 1);
    wrong = resource;
    wrong.TableIndex = other.TableIndex;
    commands = g_its[0].CommandsRun;
    assert(__SetEnabled(backend, &wrong, 1) == OS_EINVALPARAMS);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "DeviceID 8 EventID 4 is not mapped to LPI 8193 (state 2, LPI 8192)") == 1);
    assert(__Release(backend, &wrong, 0) == OS_EINVALPARAMS);
    assert(g_its[0].CommandsRun == commands);
    assert(__EventState(backend, 4) == ItsEventMapped && __Device(backend)->Events[4].Lpi == FIRST_LPI);
    assert(__EventState(backend, 5) == ItsEventMapped && __Device(backend)->Events[5].Lpi == FIRST_LPI + 1);
    assert(__LpiTaken(FIRST_LPI) && __LpiTaken(FIRST_LPI + 1));
    assert(!__LpiEnabled(FIRST_LPI) && !__LpiEnabled(FIRST_LPI + 1));
    assert(__ModelTranslate(0, DEVICE_A, 4) == FIRST_LPI && __ModelTranslate(0, DEVICE_A, 5) == FIRST_LPI + 1);
    wrong = resource;
    wrong.Token = 6;
    assert(__SetEnabled(backend, &wrong, 1) == OS_EINVALPARAMS);
    wrong.Token = 256;
    assert(__SetEnabled(backend, &wrong, 1) == OS_EINVALPARAMS);
    assert(g_its[0].CommandsRun == commands && !__LpiEnabled(FIRST_LPI));

    // INV does not complete when enabling: the unit fails and the bit is
    // left clear.
    g_its[0].HoldReadOffset = 1;
    assert(__SetEnabled(backend, &resource, 1) == OS_EDEVFAULT);
    assert(!__LpiEnabled(FIRST_LPI) && unit->State == Arm64ItsUnitFailed);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR,
        "INV of DeviceID 8 EventID 4 (LPI 8192) failed, the LPI stays disabled") == 1);

    // On a failed unit enabling does not touch the bit or the queue.
    // Disabling clears the bit and completes, so the core can go on to
    // release the interrupt.
    g_its[0].HoldReadOffset = 0;
    commands = g_its[0].CommandsRun;
    assert(__SetEnabled(backend, &resource, 1) == OS_EDEVFAULT);
    assert(!__LpiEnabled(FIRST_LPI) && g_its[0].CommandsRun == commands);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "GICv3 ITS 0 failed, LPI 8192 of DeviceID 8 EventID 4 stays disabled") == 1);
    g_propertyTable[0] |= 1;
    assert(__SetEnabled(backend, &resource, 0) == OS_EOK);
    assert(!__LpiEnabled(FIRST_LPI) && g_its[0].CommandsRun == commands);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR,
        "INV of DeviceID 8 EventID 4 (LPI 8192) failed, the LPI may still arrive and finds no handler") == 1);
    assert(__EventState(backend, 4) == ItsEventMapped);
}

// The order the interrupt core uses on teardown (disable, then release)
// completes when the unit breaks while the interrupt is enabled: at the INV
// of the disable, or before it. The event becomes unusable and its LPI stays
// taken.
static void
__TestTeardownOnBrokenUnit(void)
{
    const struct InterruptMessageBackend* backend;
    InterruptControllerResource_t         resource;
    InterruptControllerResource_t         other;
    Arm64ItsUnit_t*                       unit;
    unsigned int                          commands;

    // The INV group of the disable fails.
    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    assert(__Allocate(backend, 0, &resource) == OS_EOK);
    assert(__SetEnabled(backend, &resource, 1) == OS_EOK && __LpiEnabled(FIRST_LPI));
    g_its[0].HoldReadOffset = 1;
    assert(__SetEnabled(backend, &resource, 0) == OS_EOK);
    assert(!__LpiEnabled(FIRST_LPI) && unit->State == Arm64ItsUnitFailed);
    assert(__EventState(backend, 0) == ItsEventMapped);
    g_its[0].HoldReadOffset = 0;
    commands = g_its[0].CommandsRun;
    assert(__Release(backend, &resource, 0) == OS_EOK);
    assert(__EventState(backend, 0) == ItsEventUnusable && __LpiTaken(FIRST_LPI));
    assert(g_its[0].CommandsRun == commands);

    // The unit failed before the disable, through another command.
    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    assert(__Allocate(backend, 0, &resource) == OS_EOK);
    assert(__Allocate(backend, 1, &other) == OS_EOK);
    assert(__SetEnabled(backend, &resource, 1) == OS_EOK);
    assert(__SetEnabled(backend, &other, 1) == OS_EOK);
    g_its[0].HoldReadOffset = 1;
    assert(__SetEnabled(backend, &other, 0) == OS_EOK);
    assert(unit->State == Arm64ItsUnitFailed);
    g_its[0].HoldReadOffset = 0;
    commands = g_its[0].CommandsRun;
    assert(__SetEnabled(backend, &resource, 0) == OS_EOK && !__LpiEnabled(FIRST_LPI));
    assert(__Release(backend, &resource, 0) == OS_EOK);
    assert(__Release(backend, &other, 0) == OS_EOK);
    assert(g_its[0].CommandsRun == commands);
    assert(__EventState(backend, 0) == ItsEventUnusable && __EventState(backend, 1) == ItsEventUnusable);
    assert(__LpiTaken(FIRST_LPI) && __LpiTaken(FIRST_LPI + 1));
    assert(!__LpiEnabled(FIRST_LPI) && !__LpiEnabled(FIRST_LPI + 1));
}

// Release sends DISCARD and SYNC, frees the event and the LPI. With retire
// set the LPI stays taken. When the ITS state is unknown the event becomes
// unusable, the LPI stays taken and the call still succeeds.
static void
__TestRelease(void)
{
    const struct InterruptMessageBackend* backend;
    const struct InterruptMessageBackend* healthy;
    InterruptControllerResource_t         resource;
    InterruptControllerResource_t         other;
    Arm64ItsUnit_t*                       unit;
    unsigned int                          commands;
    unsigned int                          offset;
    unsigned int                          records;

    __ModelReset();
    __Boot(2);
    unit = __Unit(0);
    backend = __Create(unit, DEVICE_A, 0x0108);
    healthy = __Create(__Unit(1), DEVICE_A, 0x0110);

    // Enable, disable and release, as the core does. The event is Mapping
    // during MAPTI and Releasing during DISCARD.
    g_watchedDevice = backend;
    g_watchedMaps = g_watchedDiscards = 0;
    g_commandHook = __CheckMiddleStates;
    assert(__Allocate(backend, 0, &resource) == OS_EOK);
    assert(__SetEnabled(backend, &resource, 1) == OS_EOK);
    assert(__SetEnabled(backend, &resource, 0) == OS_EOK);
    offset = unit->CommandOffset;
    assert(__Release(backend, &resource, 0) == OS_EOK);
    {
        const uint64_t expected[][4] = { DISCARD(DEVICE_A, 0), SYNC };

        __CheckCommands(unit, offset, expected, 2);
    }
    assert(__ModelTranslate(0, DEVICE_A, 0) == 0 && __EventState(backend, 0) == ItsEventFree);
    assert(!__LpiTaken(FIRST_LPI) && __Device(backend)->Events[0].Lpi == 0);
    assert(g_watchedMaps == 1 && g_watchedDiscards == 1);
    g_commandHook = NULL;

    // The event and the LPI are given out again, without a new MAPD.
    offset = unit->CommandOffset;
    assert(__Allocate(backend, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI);
    assert(__Command(unit, offset)[0] == (((uint64_t)DEVICE_A << 32) | 0x0a));

    // The rollback of the core: allocate, then release without enabling.
    assert(__Release(backend, &resource, 0) == OS_EOK);
    assert(!__LpiTaken(FIRST_LPI) && !__LpiEnabled(FIRST_LPI) && __EventState(backend, 0) == ItsEventFree);

    // Retire: DISCARD and SYNC, the event is free, the LPI stays taken.
    assert(__Allocate(backend, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI);
    offset = unit->CommandOffset;
    assert(__Release(backend, &resource, 1) == OS_EOK);
    {
        const uint64_t expected[][4] = { DISCARD(DEVICE_A, 0), SYNC };

        __CheckCommands(unit, offset, expected, 2);
    }
    assert(__EventState(backend, 0) == ItsEventFree && __LpiTaken(FIRST_LPI));
    assert(__Allocate(backend, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI + 1);

    // An event that is not mapped cannot be released.
    commands = g_its[0].CommandsRun;
    assert(__Release(backend, &resource, 0) == OS_EOK);
    assert(__Release(backend, &resource, 0) == OS_EINVALPARAMS);
    assert(g_its[0].CommandsRun == commands + 2);

    // DISCARD fails: the call succeeds, the event is unusable, the LPI stays
    // taken, and the ordinal is never given out again.
    assert(__Allocate(backend, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI + 1);
    assert(__Allocate(backend, 1, &other) == OS_EOK && other.TableIndex == FIRST_LPI + 2);
    g_its[0].HoldReadOffset = 1;
    assert(__Release(backend, &resource, 0) == OS_EOK);
    assert(unit->State == Arm64ItsUnitFailed && __EventState(backend, 0) == ItsEventUnusable);
    assert(__LpiTaken(FIRST_LPI + 1));

    // The unusable event still names the LPI of the resource, but neither
    // SetEnabled nor a second Release may use it.
    assert(__SetEnabled(backend, &resource, 0) == OS_EINVALPARAMS);
    assert(__Release(backend, &resource, 0) == OS_EINVALPARAMS);
    assert(__EventState(backend, 0) == ItsEventUnusable);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "DISCARD of DeviceID 8 EventID 0 failed, the event and LPI 8193 "
        "are not used again") == 1);

    // On the failed unit Release sends nothing, still succeeds, and leaves
    // the event unusable with its LPI taken.
    g_its[0].HoldReadOffset = 0;
    records = g_recordCount;
    assert(__Release(backend, &other, 0) == OS_EOK);
    assert(g_recordCount == records && __EventState(backend, 1) == ItsEventUnusable && __LpiTaken(FIRST_LPI + 2));
    assert(__Allocate(backend, 0, &resource) == OS_EBUSY);
    assert(__Allocate(backend, 1, &resource) == OS_EBUSY);

    // A device on a healthy unit gets the next free LPI, never one that
    // stays taken.
    assert(__Allocate(healthy, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI + 3);
    assert(__ModelTranslate(1, DEVICE_A, 0) == FIRST_LPI + 3);
    assert(__Release(healthy, &resource, 0) == OS_EOK && !__LpiTaken(FIRST_LPI + 3));
}

// The teardown of the interrupt core on this backend, which says
// InterruptMessageLateWritesDropped: disable, then release without retire.
// The LPI is free again, and the next allocation of any device gets it back
// (the lowest free LPI first), while the released event reaches nothing.
static void
__TestReuseAfterTeardown(void)
{
    const struct InterruptMessageBackend* first;
    const struct InterruptMessageBackend* second;
    InterruptControllerResource_t         resource;
    InterruptControllerResource_t         kept;
    InterruptControllerResource_t         reused;
    Arm64ItsUnit_t*                       unit;

    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    first = __Create(unit, DEVICE_A, 0x0108);
    second = __Create(unit, DEVICE_B, 0x0109);

    // Device A holds LPI 8192 and 8193, both enabled.
    assert(__Allocate(first, 0, &resource) == OS_EOK && resource.TableIndex == FIRST_LPI);
    assert(__Allocate(first, 1, &kept) == OS_EOK && kept.TableIndex == FIRST_LPI + 1);
    assert(__SetEnabled(first, &resource, 1) == OS_EOK);
    assert(__SetEnabled(first, &kept, 1) == OS_EOK);

    // Event 0 is torn down in the order the core uses.
    assert(__SetEnabled(first, &resource, 0) == OS_EOK && !__LpiEnabled(FIRST_LPI));
    assert(__Release(first, &resource, 0) == OS_EOK);
    assert(!__LpiTaken(FIRST_LPI) && __ModelTranslate(0, DEVICE_A, 0) == 0);

    // Device B gets the LPI back, disabled. Event 0 of device A still reaches
    // nothing, and event 1 keeps its own LPI.
    assert(__Allocate(second, 0, &reused) == OS_EOK && reused.TableIndex == FIRST_LPI);
    assert(!__LpiEnabled(FIRST_LPI) && __ModelTranslate(0, DEVICE_B, 0) == FIRST_LPI);
    assert(__ModelTranslate(0, DEVICE_A, 0) == 0 && __ModelTranslate(0, DEVICE_A, 1) == FIRST_LPI + 1);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS event mapped: id=0 device-id=9000 event-id=0 lpi=8192") == 1);

    // A device that releases an event and reserves it again gets its old LPI.
    assert(__SetEnabled(first, &kept, 0) == OS_EOK);
    assert(__Release(first, &kept, 0) == OS_EOK && !__LpiTaken(FIRST_LPI + 1));
    assert(__Allocate(first, 1, &kept) == OS_EOK && kept.TableIndex == FIRST_LPI + 1);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS event mapped: id=0 device-id=8 event-id=1 lpi=8193") == 2);
}

// Two devices on one unit have their own ITT and their own events.
static void
__TestTwoDevices(void)
{
    const struct InterruptMessageBackend* first;
    const struct InterruptMessageBackend* second;
    InterruptControllerResource_t         firstResource;
    InterruptControllerResource_t         secondResource;
    Arm64ItsUnit_t*                       unit;

    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    first = __Create(unit, DEVICE_A, 0x0108);
    second = __Create(unit, DEVICE_B, 0x0109);
    assert(__Allocate(first, 0, &firstResource) == OS_EOK);
    assert(__Allocate(second, 0, &secondResource) == OS_EOK);
    assert(firstResource.TableIndex == FIRST_LPI && secondResource.TableIndex == FIRST_LPI + 1);
    assert(firstResource.Message.Data == 0 && secondResource.Message.Data == 0);
    assert(firstResource.Message.Address == secondResource.Message.Address);
    assert(g_its[0].DeviceCount == 2 && g_its[0].Devices[0].Itt != g_its[0].Devices[1].Itt);
    assert(__ModelTranslate(0, DEVICE_A, 0) == FIRST_LPI && __ModelTranslate(0, DEVICE_B, 0) == FIRST_LPI + 1);

    // Each device's DeviceID lives in its own second level page.
    assert(unit->DeviceTable.Layout == Arm64ItsDeviceTableTwoLevel);
    assert(((uint64_t*)(uintptr_t)unit->DeviceTable.Memory.PhysicalBase)[1] & MODEL_LVL1_VALID);

    // Releasing one leaves the other mapped.
    assert(__Release(first, &firstResource, 0) == OS_EOK);
    assert(__ModelTranslate(0, DEVICE_A, 0) == 0 && __ModelTranslate(0, DEVICE_B, 0) == FIRST_LPI + 1);
    assert(__SetEnabled(second, &secondResource, 1) == OS_EOK && __LpiEnabled(FIRST_LPI + 1));

    // A raised event reaches the LPI of its own device.
    {
        struct Arm64ItsCommand commands[2];

        Arm64ItsCommandInt(&commands[0], DEVICE_B, 0);
        Arm64ItsCommandSync(&commands[1], unit->Target);
        assert(Arm64ItsSendCommands(unit, commands, 2) == OS_EOK);
        assert(g_its[0].RaisedCount == 1 && g_its[0].Raised[0] == FIRST_LPI + 1);
    }
}

// The cached pool: the ITT is zeroed in RAM and thrown out of the cache
// before the ITS gets it.
static void
__TestCachedItt(void)
{
    const struct InterruptMessageBackend* backend;
    InterruptControllerResource_t         resource;
    unsigned int                          i;
    int                                   found = 0;

    __ModelReset();
    g_poolCached = 1;
    __Boot(1);
    backend = __Create(__Unit(0), DEVICE_A, 0x0108);
    g_cacheCallCount = 0;
    assert(__Allocate(backend, 0, &resource) == OS_EOK);
    for (i = 0; i < g_cacheCallCount; i++) {
        if (g_cacheCalls[i].Invalidate && g_cacheCalls[i].Physical == __Device(backend)->Itt.PhysicalBase) {
            assert(g_cacheCalls[i].Length == 0x1000);
            found = 1;
        }
    }
    assert(found);
    for (i = 0; i < 0x1000; i++) {
        assert(((const uint8_t*)(uintptr_t)__Device(backend)->Itt.PhysicalBase)[i] == 0);
    }
}

// A device behind a started SMMU writes to the device address that its DMA
// domain gives the doorbell page, plus the offset of GITS_TRANSLATER in the
// page. The address is asked for at every allocation and never kept, as the
// domain can be destroyed and created again while the record lives. A lookup
// that finds no address fails the allocation before an event or an LPI is
// taken or a command is sent. A device that is not translated never asks.
static void
__TestTranslatedDoorbell(void)
{
    InterruptMessageControllerIdentity_t  identity = __Identity(0x0110);
    InterruptMessageControllerIdentity_t  tree = {
        .Version = 1, .Kind = InterruptMessageControllerKindDeviceTree, .FirmwareNode = 5
    };
    const struct InterruptMessageBackend* physical;
    const struct InterruptMessageBackend* translated;
    InterruptControllerResource_t         resource;
    Arm64ItsUnit_t*                       unit;
    unsigned int                          commands;
    unsigned int                          allocations;
    uuid_t                                id = 0xdead;

    __ModelReset();
    __Boot(1);
    unit = __Unit(0);
    assert(Arm64ItsDoorbellPage(unit) == MODEL_ITS_BASE(0) + 0x10000ULL);

    // Only a PciFunction is found by its segment and requester ID, so no
    // other identity can have a translated doorbell. An unknown kind of
    // doorbell address is refused too. Neither takes the mutex.
    assert(Arm64ItsCreateDeviceController(unit, DEVICE_B, &tree, Arm64ItsDoorbellTranslated, &id) ==
        OS_EINVALPARAMS);
    assert(Arm64ItsCreateDeviceController(unit, DEVICE_B, &identity, (enum Arm64ItsDoorbellAddress)7, &id) ==
        OS_EINVALPARAMS);
    assert(id == 0xdead && g_controllerCount == 0 && __DeviceCount(unit) == 0 && g_mutexLocks == 0);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "DeviceID 9000 of kind 2 gets no doorbell address of kind 1") == 1);

    physical = __Create(unit, DEVICE_A, 0x0108);
    assert(Arm64ItsCreateDeviceController(unit, DEVICE_B, &identity, Arm64ItsDoorbellTranslated, &id) == OS_EOK);
    translated = &g_controllers[id - 1].Backend;
    assert(__Device(physical)->DoorbellAddress == Arm64ItsDoorbellPhysical);
    assert(__Device(translated)->DoorbellAddress == Arm64ItsDoorbellTranslated);
    assert(g_doorbellLookups == 0);

    // The physical device writes to GITS_TRANSLATER and never asks.
    assert(__Allocate(physical, 0, &resource) == OS_EOK);
    assert(resource.Message.Address == DOORBELL_UNIT0 && g_doorbellLookups == 0);

    // The domain of the translated device maps the doorbell page at 0x100000.
    g_doorbellStatus = OS_EOK;
    g_doorbellDeviceAddress = 0x100000;
    assert(__Allocate(translated, 0, &resource) == OS_EOK);
    assert(resource.Message.Address == 0x100040ULL && resource.Message.Data == 0);
    assert(resource.TableIndex == FIRST_LPI + 1 && __ModelTranslate(0, DEVICE_B, 0) == FIRST_LPI + 1);
    assert(g_doorbellLookups == 1 && g_doorbellSegment == 0 && g_doorbellRequesterId == 0x0110);
    assert(g_doorbellPage == MODEL_ITS_BASE(0) + 0x10000ULL);

    // The domain is gone. The allocation fails with the lookup's answer and
    // leaves the event free, takes no LPI and sends no command.
    g_doorbellStatus = OS_ENOENT;
    commands = g_its[0].CommandsRun;
    allocations = g_poolAllocationCount;
    assert(__Allocate(translated, 1, &resource) == OS_ENOENT);
    assert(g_doorbellLookups == 2 && g_its[0].CommandsRun == commands && g_poolAllocationCount == allocations);
    assert(__EventState(translated, 1) == ItsEventFree && !__LpiTaken(FIRST_LPI + 2));
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "GICv3 ITS 0: DeviceID 9000 EventID 1 (segment 0 requester 0110) gets no "
        "message, the DMA domain of the function does not map doorbell page 8090000") == 1);

    // A new domain gives the page another address, which the next message
    // gets. The physical device still never asks.
    g_doorbellStatus = OS_EOK;
    g_doorbellDeviceAddress = 0x200000;
    assert(__Allocate(translated, 1, &resource) == OS_EOK);
    assert(resource.Message.Address == 0x200040ULL && resource.TableIndex == FIRST_LPI + 2);
    assert(__Allocate(physical, 1, &resource) == OS_EOK);
    assert(resource.Message.Address == DOORBELL_UNIT0 && g_doorbellLookups == 3);
}

int
main(void)
{
    __TestCreate();
    // Before __TestAllocate, so a capacity check that lets one ordinal too
    // many through stops on an assertion here and not on a write past the
    // event array there.
    __TestFewEventBits();
    __TestAllocate();
    __TestAllocateFailures();
    __TestSetEnabled();
    __TestTeardownOnBrokenUnit();
    __TestRelease();
    __TestReuseAfterTeardown();
    __TestTwoDevices();
    __TestCachedItt();
    __TestTranslatedDoorbell();
    puts("GICv3 ITS device records, allocation, enable, release and failure tests: PASS");
    return 0;
}
