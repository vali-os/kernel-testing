// Compile the generic AArch64 code that creates the message controller of a
// PCI function (kernel/arch/aarch64/interrupts/gic/its/pci.c) against the ITS register
// model (its_model.inc) and a real IORT catalogue. The IORT is written byte
// by byte, as testing/smmu/discovery_test.c does, and parsed by the
// production IORT reader, so the route the code follows is the one firmware
// would describe. The MADT side is the list of units in its_model.inc.
// The SMMU state is a stub of DMAIOMMUStartWait and ArchIommuResolvePci,
// which answers what kernel/arch/aarch64/iommu/smmu/units.c answers for a started
// unit, an unit that is listed but not started, and no SMMU at all. The
// doorbell mapping of the function's DMA domain is the fake lookup of
// its_model.inc. The board code registers the two calls of the file
// (InterruptPciMessageRegisterOperations), and the tests call them through the
// registered table. GetDoorbellPage is checked against the unit of every
// controller that CreateController creates.

// The fake device pool of its_model.inc hands out host addresses as
// physical addresses. An identity limit above every user address makes
// Arm64RamKernelAddress return them unchanged.
#define ARM64_BOOT_IDENTITY_LIMIT (1ULL << 47)

// The board code registers the calls only in a build with ACPI.
#define __OSCONFIG_ACPI_SUPPORT

#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arch/iommu.h>
#include <component/cpu.h>
#include <machine.h>
#include <log.h>
#include <dma/iommu.h>
#include "../../kernel/components/cpu_private.h"
#include <arm64/acpi.h>
#include <arm64/cpu.h>
#include <arm64/gic-ids.h>
#include <arm64/gic-its.h>
#include <arm64/its.h>
#include <arm64/lpi.h>
#include <arm64/memory.h>
#include <arm64/platform.h>
#include "../../kernel/arch/aarch64/interrupts/gic/its/its-unit.h"

#include "its_model.inc"

// The catalogue is included, so a test can drop the catalogue of the last
// boot. The rest of the IORT reader is built from its own sources.
#include "../../kernel/arch/aarch64/firmware/acpi/iort/iort-catalogue.c"
#include "../../kernel/arch/aarch64/interrupts/gic/its/pci.c"

// IORT node types and the size of one ID mapping (ACPI IORT specification).
#define IORT_ITS_GROUP    0U
#define IORT_PCI_ROOT     2U
#define IORT_SMMU_V3      4U
#define IORT_MAPPING_SIZE 20U
// The bytes before the fields of a node, and before the first node.
#define IORT_NODE_HEADER_SIZE  16U
#define IORT_TABLE_HEADER_SIZE 48U
// The single-mapping flag of an ID mapping: every input ID maps to the output
// base.
#define IORT_SINGLE_MAPPING 1U

// The segment and requester IDs of the tests: bus 1, device 2, function 0,
// and the next function of the same device. The segment is not 0, so a
// segment that is dropped shows.
#define SEGMENT     1U
#define REQUESTER_A 0x0110U
#define REQUESTER_B 0x0111U

// The SMMU routes of the tests: the root maps its requester IDs to the same
// stream IDs, and the SMMU maps stream IDs 0 to 0xFFF to DeviceIDs from
// 0x2000.
#define SMMU_DEVICE_BASE 0x2000U

// The table that the board code registered at the last boot. The interrupt core
// is a fake here, so it only keeps the table. A test makes it refuse the table
// with g_registerOperationsStatus.
static struct InterruptPciMessageOperations g_operations;
static oserr_t                              g_registerOperationsStatus;
static unsigned int                         g_registerOperationsCalls;

oserr_t
InterruptPciMessageRegisterOperations(
    _In_ const struct InterruptPciMessageOperations* operations)
{
    // The units are up already, so an early call would find them.
    assert(g_itsUnitCount == g_arm64Platform.Gic.ItsCount);
    assert(operations->CreateController != NULL && operations->GetDoorbellPage != NULL);
    g_registerOperationsCalls++;
    if (g_registerOperationsStatus == OS_EOK) {
        g_operations = *operations;
    }
    return g_registerOperationsStatus;
}

static uint8_t     g_table[4096];
static size_t      g_length;
static oserr_t g_tableStatus = OS_EOK;

// The SMMU stub. ArchIommuResolvePci must only run after
// DMAIOMMUStartWait, as a unit that is still starting is reported as not
// started.
static oserr_t      g_iommuWaitStatus;
static oserr_t      g_iommuRouteStatus;
static int          g_iommuWaited;
static unsigned int g_iommuRoutes;
static OSDmaRequester_t g_iommuRequester;

oserr_t
DMAIOMMUStartWait(void)
{
    g_iommuWaited = 1;
    return g_iommuWaitStatus;
}

oserr_t
ArchIommuResolvePci(
    _In_  const OSDmaRequester_t* requester,
    _Out_ DMAIOMMURoute_t*        routeOut)
{
    assert(g_iommuWaited && requester != NULL && routeOut != NULL);
    g_iommuRoutes++;
    g_iommuRequester = *requester;
    if (g_iommuRouteStatus == OS_EOK) {
        routeOut->Unit = NULL;
        routeOut->HardwareID = requester->Id;
        routeOut->AddressLimit = UINT64_MAX;
    }
    return g_iommuRouteStatus;
}

// The kernel's table reader keeps tables mapped for good, so each lookup
// hands out an exactly sized copy that is never freed. ASan still catches a
// read past the table.
oserr_t
AcpiTableFind(
    const char*               signature,
    uint32_t                  instance,
    const ACPI_TABLE_HEADER** result)
{
    ACPI_TABLE_HEADER* header = (void*)g_table;
    size_t size = header->Length;
    void* copy;

    assert(!memcmp(signature, "IORT", 4) && instance == 0);
    if (g_tableStatus != OS_EOK) {
        return g_tableStatus;
    }
    copy = malloc(size);
    assert(copy != NULL);
    memcpy(copy, g_table, size);
    *result = copy;
    return OS_EOK;
}

static ACPI_IORT_NODE*
__Node(
    _In_ uint32_t offset)
{
    return (void*)(g_table + offset);
}

static void*
__Body(
    _In_ uint32_t offset)
{
    return g_table + offset + IORT_NODE_HEADER_SIZE;
}

static ACPI_IORT_ID_MAPPING*
__Map(
    _In_ uint32_t offset,
    _In_ uint32_t index)
{
    return (void*)(g_table + offset + __Node(offset)->MappingOffset + index * IORT_MAPPING_SIZE);
}

// Start an empty IORT, revision 5.
static void
__IortReset(void)
{
    ACPI_TABLE_IORT* table = (void*)g_table;

    memset(g_table, 0, sizeof(g_table));
    memcpy(table->Header.Signature, "IORT", 4);
    table->Header.Revision = 5;
    table->NodeOffset = IORT_TABLE_HEADER_SIZE;
    g_length = IORT_TABLE_HEADER_SIZE;
    g_tableStatus = OS_EOK;
}

static uint32_t
__AddNode(
    _In_ uint8_t  type,
    _In_ uint8_t  revision,
    _In_ uint16_t fixed,
    _In_ uint32_t maps)
{
    ACPI_TABLE_IORT* table = (void*)g_table;
    uint32_t         offset = (uint32_t)g_length;
    ACPI_IORT_NODE*  node = __Node(offset);

    g_length += fixed + maps * IORT_MAPPING_SIZE;
    assert(g_length <= sizeof(g_table));
    node->Type = type;
    node->Revision = revision;
    node->Length = fixed + maps * IORT_MAPPING_SIZE;
    node->Identifier = table->NodeCount++;
    node->MappingCount = maps;
    node->MappingOffset = maps == 0 ? 0 : fixed;
    return offset;
}

// An ITS group that lists the units with the given MADT identifiers.
static uint32_t
__ItsGroup(
    _In_ const uint32_t* identifiers,
    _In_ uint32_t        count)
{
    uint32_t offset = __AddNode(IORT_ITS_GROUP, 1, IORT_NODE_HEADER_SIZE + 4 + count * 4, 0);
    uint8_t* body = __Body(offset);

    // ItsCount, then one identifier per unit.
    memcpy(body, &count, sizeof(count));
    memcpy(body + 4, identifiers, count * sizeof(uint32_t));
    return offset;
}

// A PCI root of segment with one mapping: requester IDs first to
// first + count (inclusive) go to target from output on.
static uint32_t
__Root(
    _In_ uint32_t target,
    _In_ uint32_t first,
    _In_ uint32_t count,
    _In_ uint32_t output,
    _In_ uint32_t flags)
{
    uint32_t                offset = __AddNode(IORT_PCI_ROOT, 3, 36, 1);
    ACPI_IORT_ROOT_COMPLEX* root = __Body(offset);

    root->PciSegmentNumber = SEGMENT;
    root->MemoryProperties = 0x0300000000000001ULL;
    root->MemoryAddressLimit = 64;
    *__Map(offset, 0) = (ACPI_IORT_ID_MAPPING){ first, count, output, target, flags };
    return offset;
}

// An SMMUv3 that maps stream IDs 0 to 0xFFF to DeviceIDs from
// SMMU_DEVICE_BASE on the ITS group. Each mapping after the first covers the
// same stream IDs again, from the DeviceID after the last one, which makes
// the route of those stream IDs ambiguous.
static uint32_t
__Smmu(
    _In_ uint32_t group,
    _In_ uint32_t maps)
{
    uint32_t           offset = __AddNode(IORT_SMMU_V3, 4, 68, maps);
    ACPI_IORT_SMMU_V3* smmu = __Body(offset);

    smmu->BaseAddress = 0x100000000ULL;
    smmu->Flags = 1;
    smmu->EventGsiv = 74;
    smmu->GerrGsiv = 75;
    smmu->PriGsiv = 76;
    smmu->SyncGsiv = 77;
    for (uint32_t i = 0; i < maps; i++) {
        *__Map(offset, i) = (ACPI_IORT_ID_MAPPING){ 0, 0xFFF, SMMU_DEVICE_BASE + i * 0x1000, group, 0 };
    }
    return offset;
}

// Finish the table and read it, as ArchAcpiInitialize does at boot. A
// failure is kept in the catalogue's status, as at boot.
static void
__IortRead(void)
{
    ACPI_TABLE_HEADER* header = (void*)g_table;
    uint8_t            checksum = 0;

    header->Length = (uint32_t)g_length;
    header->Checksum = 0;
    for (uint32_t i = 0; i < header->Length; i++) {
        checksum += g_table[i];
    }
    header->Checksum = (uint8_t)-checksum;
    {
        const ACPI_TABLE_HEADER* iort = NULL;
        oserr_t                  status = Arm64AcpiGetTable(ACPI_SIG_IORT, sizeof(ACPI_TABLE_IORT), &iort);

        (void)ArmIortInitialize(iort, status);
    }
}

// Put the model, the catalogue and the SMMU stub back in their boot state.
static void
__Reset(void)
{
    ArmIortDestroy(&g_iortCatalogue);
    g_iortStatus = OS_ENOENT;
    g_iortInitialized = false;
    __ModelReset();
    __IortReset();
    g_iommuWaitStatus = OS_EOK;
    g_iommuRouteStatus = OS_ENOENT;
    g_iommuWaited = 0;
    g_iommuRoutes = 0;
    memset(&g_operations, 0, sizeof(g_operations));
    g_registerOperationsStatus = OS_EOK;
    g_registerOperationsCalls = 0;
}

// Bring up count units, with LPIs on when lpis is set, as the platform hook
// does.
static void
__Boot(
    _In_ unsigned int count,
    _In_ int          lpis)
{
    __ModelSetProcessorNumber(3);
    g_arm64Platform.Gic.ItsCount = count;
    g_arm64Platform.Gic.ItsControllers = g_descriptions;
    if (lpis) {
        __ModelLpisOn();
    }
    assert(Arm64BoardInterruptInitialize(0, 64) == OS_EOK);
    assert(g_registerOperationsCalls == 1);
}

// The usual firmware: one root whose requester IDs go to the ITS group of
// the given units unchanged, so the DeviceID equals the requester ID.
static void
__DirectRoute(
    _In_ const uint32_t* identifiers,
    _In_ uint32_t        count)
{
    uint32_t group = __ItsGroup(identifiers, count);

    __Root(group, 0, 0xFFFF, 0, 0);
    __IortRead();
}

// Create a controller as InterruptMessageControllerResolve does: thread context,
// no lock held. Checks that the call leaves no lock held and changes idOut
// only on success.
static oserr_t
__Create(
    _In_  uint16_t requesterId,
    _Out_ uuid_t*  idOut)
{
    uuid_t  id = 0xdead;
    oserr_t status;

    g_iommuWaited = 0;
    status = g_operations.CreateController(SEGMENT, requesterId, &id);
    assert(g_lockDepth == 0 && !g_mutexHeld);
    assert(status == OS_EOK ? id != 0xdead : id == 0xdead);
    *idOut = id;
    return status;
}

// The device record behind a created controller.
static struct Arm64ItsDevice*
__Device(
    _In_ uuid_t id)
{
    assert(id >= 1 && id <= g_controllerCount);
    return g_controllers[id - 1].Backend.Context;
}

// Check that GetDoorbellPage agrees with CreateController: it names
// the doorbell page of the unit the controller is on, or answers
// OS_ENOTSUPPORTED with the page untouched when there is no unit (unit is
// negative). It reads the IORT and the units only, so it never asks the
// SMMU state or the DMA code.
static void
__CheckDoorbellPage(
    _In_ uint16_t requesterId,
    _In_ int      unit)
{
    unsigned int routes = g_iommuRoutes;
    unsigned int lookups = g_doorbellLookups;
    uint64_t     page = 0xdead;

    if (unit < 0) {
        assert(g_operations.GetDoorbellPage(SEGMENT, requesterId, &page) == OS_ENOTSUPPORTED);
        assert(page == 0xdead);
    } else {
        assert(g_operations.GetDoorbellPage(SEGMENT, requesterId, &page) == OS_EOK);
        assert(page == MODEL_ITS_BASE(unit) + 0x10000ULL && page == Arm64ItsDoorbellPage(&g_itsUnits[unit]));
    }
    assert(g_iommuRoutes == routes && g_doorbellLookups == lookups);
    assert(g_lockDepth == 0 && !g_mutexHeld);
}

// Check that controller id was registered under the PciFunction identity of
// requesterId, for deviceId on unit.
static void
__CheckController(
    _In_ uuid_t       id,
    _In_ uint16_t     requesterId,
    _In_ uint32_t     deviceId,
    _In_ unsigned int unit)
{
    const InterruptMessageControllerIdentity_t identity = {
        .Version = 1, .Kind = InterruptMessageControllerKindPciFunction,
        .FirmwareNode = SEGMENT, .RequesterId = requesterId
    };
    struct Arm64ItsDevice* device = __Device(id);

    assert(!memcmp(&g_controllers[id - 1].Identity, &identity, sizeof(identity)));
    assert(device->DeviceId == deviceId && device->Unit == &g_itsUnits[unit]);
}

// A function whose route reaches a ready ITS gets a controller. Its first
// event is mapped for its DeviceID, so a doorbell write of the function
// raises the LPI the event got. The log names the function, the unit, the
// DeviceID and the controller, and the mapping.
static void
__TestRouteFound(void)
{
    const uint32_t                        units[] = { 0 };
    // The path of the function is not known to the interrupt code, so it is
    // left at zero.
    const OSDmaRequester_t                requester = {
        .Kind = DMA_REQUESTER_PCI, .Segment = SEGMENT, .Id = REQUESTER_A
    };
    const struct InterruptMessageBackend* backend;
    InterruptControllerResource_t         resource = { 0 };
    uuid_t                                id;

    __Reset();
    __Boot(1, 1);
    __DirectRoute(units, 1);
    assert(__Create(REQUESTER_A, &id) == OS_EOK);
    assert(g_controllerCount == 1);
    __CheckController(id, REQUESTER_A, REQUESTER_A, 0);
    assert(g_iommuRoutes == 1 && !memcmp(&g_iommuRequester, &requester, sizeof(requester)));
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG,
        "GICv3 ITS PCI function: segment=1 requester=0110 its=0 device-id=272 controller=1 doorbell=physical") == 1);
    assert(__Device(id)->DoorbellAddress == Arm64ItsDoorbellPhysical && g_doorbellLookups == 0);
    __CheckDoorbellPage(REQUESTER_A, 0);

    // Creating sent no command. The first allocation maps the device.
    assert(g_its[0].DeviceCount == 0);
    backend = &g_controllers[id - 1].Backend;
    assert(backend->Operations.AllocateOrdinal(backend->Context, 0, &resource) == OS_EOK);
    assert(g_its[0].DeviceCount == 1 && g_its[0].Devices[0].DeviceId == REQUESTER_A);
    assert(__ModelTranslate(0, REQUESTER_A, 0) == resource.TableIndex);
    assert(resource.Message.Address == MODEL_ITS_BASE(0) + 0x10040ULL && resource.Message.Data == 0);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS device mapped: id=0 device-id=272") == 1);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "node=1 requester=0110") == 1);
    assert(backend->Operations.AllocateOrdinal(backend->Context, 1, &resource) == OS_EOK);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "GICv3 ITS device mapped") == 1);
    assert(resource.Message.Address == MODEL_ITS_BASE(0) + 0x10040ULL && g_doorbellLookups == 0);
    puts("ITS PCI function: route found, controller created, first event mapped passed");
}

// No IORT, a requester ID that no mapping covers, and a route the lookup
// cannot use all leave the function without a controller, with
// OS_ENOTSUPPORTED so that deviced falls back.
static void
__TestNoRoute(void)
{
    const uint32_t units[] = { 0 };
    uint32_t       group;
    uint32_t       smmu;
    uuid_t         id;

    __Reset();
    __Boot(1, 1);
    g_tableStatus = OS_ENOENT;
    (void)ArmIortInitialize(NULL, g_tableStatus);
    assert(__Create(REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0 && g_iommuRoutes == 0);
    __CheckDoorbellPage(REQUESTER_A, -1);

    __Reset();
    __Boot(1, 1);
    group = __ItsGroup(units, 1);
    __Root(group, 0x0200, 0xFF, 0x0200, 0);
    __IortRead();
    assert(__Create(REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0 && g_iommuRoutes == 0);
    __CheckDoorbellPage(REQUESTER_A, -1);
    __CheckDoorbellPage(0x0200, 0);

    // The segment is part of the route.
    assert(g_operations.CreateController(SEGMENT + 1, REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0);

    // A route that ends in an ITS group without units is one the lookup
    // cannot use. It gets a warning, as the firmware table is wrong.
    __Reset();
    __Boot(1, 1);
    __Root(__ItsGroup(units, 0), 0, 0xFFFF, 0, 0);
    __IortRead();
    assert(g_iortStatus == OS_EOK);
    assert(__Create(REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0 && g_iommuRoutes == 0);
    assert(__LogCount(OSSYSLOGLEVEL_WARNING, "1:0110 has no usable ITS route, the IORT lookup failed") == 1);

    // An SMMU with two mappings that both cover the function's stream ID.
    // The IORT reader keeps the table, as it only checks PCI roots and named
    // components for overlaps, and the lookup finds the route ambiguous
    // (OS_EINVALPARAMS). The function gets no controller either, and the
    // answer is still OS_ENOTSUPPORTED, so deviced falls back.
    __Reset();
    __Boot(1, 1);
    group = __ItsGroup(units, 1);
    smmu = __Smmu(group, 2);
    __Root(smmu, 0, 0xFFFF, 0, 0);
    __IortRead();
    assert(g_iortStatus == OS_EOK);
    assert(__Create(REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0 && g_iommuRoutes == 0);
    assert(__LogCount(OSSYSLOGLEVEL_WARNING, "1:0110 has no usable ITS route, the IORT lookup failed: 4") == 1);
    __CheckDoorbellPage(REQUESTER_A, -1);
    puts("ITS PCI function: no IORT, no mapping, an unusable route and another segment answer OS_ENOTSUPPORTED passed");
}

// The first unit of the group failed its bring-up, so the second one is
// taken and not the third. An identifier that the MADT does not list is
// skipped too.
static void
__TestFirstUnitFailed(void)
{
    const uint32_t units[] = { 7, 0, 1, 2 };
    uuid_t         id;

    __Reset();
    g_its[0].Pidr2 = 0x2b;
    __Boot(3, 1);
    assert(g_itsUnits[0].State == Arm64ItsUnitFailed && g_itsUnits[1].State == Arm64ItsUnitReady);
    assert(g_itsUnits[2].State == Arm64ItsUnitReady);
    __DirectRoute(units, 4);
    assert(__Create(REQUESTER_A, &id) == OS_EOK);
    __CheckController(id, REQUESTER_A, REQUESTER_A, 1);
    __CheckDoorbellPage(REQUESTER_A, 1);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG, "its=1 device-id=272") == 1);
    puts("ITS PCI function: a failed unit and an unknown identifier are skipped passed");
}

// No unit of the group is ready: the only one failed, or LPIs are off and
// no unit is used. The SMMU state is not asked then.
static void
__TestNoReadyUnit(void)
{
    const uint32_t units[] = { 0 };
    uuid_t         id;

    __Reset();
    g_its[0].Pidr2 = 0x2b;
    __Boot(1, 1);
    __DirectRoute(units, 1);
    assert(__Create(REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0 && g_iommuRoutes == 0);
    __CheckDoorbellPage(REQUESTER_A, -1);

    __Reset();
    __Boot(1, 0);
    assert(g_itsUnits[0].State == Arm64ItsUnitUnused);
    __DirectRoute(units, 1);
    assert(__Create(REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0 && g_iommuRoutes == 0);
    __CheckDoorbellPage(REQUESTER_A, -1);
    puts("ITS PCI function: no ready unit answers OS_ENOTSUPPORTED passed");
}

// A function behind an SMMU. Its DeviceID is the one after the SMMU's
// mapping. Behind a started SMMU the function gets a controller only when
// its DMA domain maps the doorbell page of its unit, and then writes to the
// device address of that page. Without the mapping it is refused with one
// warning. An SMMU that is listed but not started does not translate, so the
// function writes to the physical doorbell and the DMA code is not asked. A
// failed wait for the SMMU start and a failed route lookup keep their errors,
// as they are faults and not an answer.
static void
__TestBehindSmmu(void)
{
    const uint32_t                        units[] = { 0 };
    const struct InterruptMessageBackend* backend;
    InterruptControllerResource_t         resource = { 0 };
    uint32_t                              group;
    uuid_t                                id;

    __Reset();
    __Boot(1, 1);
    group = __ItsGroup(units, 1);
    __Root(__Smmu(group, 1), 0, 0xFFFF, 0, 0);
    __IortRead();
    __CheckDoorbellPage(REQUESTER_A, 0);

    // A started SMMU, and no domain maps the doorbell.
    g_iommuRouteStatus = OS_EOK;
    assert(__Create(REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0 && g_iommuRoutes == 1 && g_doorbellLookups == 1);
    assert(g_doorbellSegment == SEGMENT && g_doorbellRequesterId == REQUESTER_A);
    assert(g_doorbellPage == MODEL_ITS_BASE(0) + 0x10000ULL);
    assert(__LogCount(OSSYSLOGLEVEL_WARNING, "1:0110 gets no MSI, its DMA goes through a started SMMU and its "
        "DMA domain does not map doorbell page 8090000 of GICv3 ITS 0") == 1);

    // Faults keep their errors, and the DMA code is not asked.
    g_iommuRouteStatus = OS_EOOM;
    assert(__Create(REQUESTER_A, &id) == OS_EOOM);
    g_iommuRouteStatus = OS_ENOTSUPPORTED;
    g_iommuWaitStatus = OS_ETIMEOUT;
    assert(__Create(REQUESTER_A, &id) == OS_ETIMEOUT);
    assert(g_controllerCount == 0 && g_iommuRoutes == 2 && g_doorbellLookups == 1);

    // An SMMU that is not started: the physical doorbell, without a lookup.
    g_iommuWaitStatus = OS_EOK;
    assert(__Create(REQUESTER_A, &id) == OS_EOK);
    __CheckController(id, REQUESTER_A, SMMU_DEVICE_BASE + REQUESTER_A, 0);
    assert(__Device(id)->DoorbellAddress == Arm64ItsDoorbellPhysical && g_doorbellLookups == 1);
    backend = &g_controllers[id - 1].Backend;
    assert(backend->Operations.AllocateOrdinal(backend->Context, 0, &resource) == OS_EOK);
    assert(resource.Message.Address == MODEL_ITS_BASE(0) + 0x10040ULL && g_doorbellLookups == 1);

    // A started SMMU whose domain maps the doorbell page at 0x100000. The
    // controller is created, and each message is the device address plus
    // the offset of GITS_TRANSLATER, asked for again at every allocation.
    g_iommuRouteStatus = OS_EOK;
    g_doorbellStatus = OS_EOK;
    g_doorbellDeviceAddress = 0x100000;
    assert(__Create(REQUESTER_B, &id) == OS_EOK);
    __CheckController(id, REQUESTER_B, SMMU_DEVICE_BASE + REQUESTER_B, 0);
    assert(__Device(id)->DoorbellAddress == Arm64ItsDoorbellTranslated && g_doorbellLookups == 2);
    assert(__LogCount(OSSYSLOGLEVEL_DEBUG,
        "requester=0111 its=0 device-id=8465 controller=2 doorbell=translated") == 1);
    backend = &g_controllers[id - 1].Backend;
    memset(&resource, 0, sizeof(resource));
    assert(backend->Operations.AllocateOrdinal(backend->Context, 0, &resource) == OS_EOK);
    assert(resource.Message.Address == 0x100040ULL && g_doorbellLookups == 3);
    assert(g_doorbellRequesterId == REQUESTER_B && g_doorbellPage == MODEL_ITS_BASE(0) + 0x10000ULL);
    assert(__ModelTranslate(0, SMMU_DEVICE_BASE + REQUESTER_B, 0) == resource.TableIndex);
    __CheckDoorbellPage(REQUESTER_B, 0);

    // The domain is destroyed. The next allocation fails, and takes nothing.
    g_doorbellStatus = OS_ENOENT;
    memset(&resource, 0, sizeof(resource));
    assert(backend->Operations.AllocateOrdinal(backend->Context, 1, &resource) == OS_ENOENT);
    assert(g_doorbellLookups == 4 && resource.Message.Address == 0);
    assert(__LogCount(OSSYSLOGLEVEL_ERROR, "(segment 1 requester 0111) gets no message") == 1);
    puts("ITS PCI function: behind a started SMMU only a mapped doorbell gives a controller, at its device address passed");
}

// A DeviceID past the device table of the unit (65536 DeviceIDs on the
// model) is refused when the controller is created.
static void
__TestDeviceIdPastTable(void)
{
    const uint32_t units[] = { 0 };
    uuid_t         id;

    __Reset();
    __Boot(1, 1);
    __Root(__ItsGroup(units, 1), 0, 0xFFFF, 0x10000, 0);
    __IortRead();
    assert(__Create(REQUESTER_A, &id) == OS_ENOTSUPPORTED);
    assert(g_controllerCount == 0 && __LogCount(OSSYSLOGLEVEL_ERROR, "DeviceID 65808 is past the device table") == 1);
    puts("ITS PCI function: a DeviceID past the device table is refused passed");
}

// Two requester IDs that the IORT maps to one DeviceID (a single mapping)
// cannot share an ITT. The second function is refused with OS_EEXISTS,
// which the interrupt core turns into OS_ENOTSUPPORTED. A second call for a
// function that has its controller answers OS_EEXISTS too. The interrupt
// core only makes it when two callers race, and then finds the controller.
// A failed registration and a failed allocation keep their errors.
static void
__TestSharedDeviceId(void)
{
    const uint32_t units[] = { 0 };
    uuid_t         first;
    uuid_t         id;

    __Reset();
    __Boot(1, 1);
    __Root(__ItsGroup(units, 1), 0, 0xFFFF, 0x40, IORT_SINGLE_MAPPING);
    __IortRead();
    assert(__Create(REQUESTER_A, &first) == OS_EOK);
    __CheckController(first, REQUESTER_A, 0x40, 0);
    assert(__Create(REQUESTER_B, &id) == OS_EEXISTS);
    assert(__Create(REQUESTER_A, &id) == OS_EEXISTS);
    assert(g_controllerCount == 1 && g_itsUnits[0].Devices->Link == NULL);

    __Reset();
    __Boot(1, 1);
    __DirectRoute(units, 1);
    g_registerStatus = OS_EOOM;
    assert(__Create(REQUESTER_A, &id) == OS_EOOM);
    g_registerStatus = OS_EOK;
    g_denyHeap = 1;
    assert(__Create(REQUESTER_A, &id) == OS_EOOM);
    g_denyHeap = 0;
    assert(g_controllerCount == 0 && g_itsUnits[0].Devices == NULL);
    assert(__Create(REQUESTER_A, &id) == OS_EOK);
    puts("ITS PCI function: a shared DeviceID and a second call answer OS_EEXISTS, faults keep their errors passed");
}

// The board code registers the calls also when the machine has no ITS, as they
// answer OS_ENOTSUPPORTED by themselves then. A refused table does not stop the
// boot, and is logged once.
static void
__TestRegistration(void)
{
    __Reset();
    __Boot(0, 1);
    assert(g_operations.CreateController != NULL && g_operations.GetDoorbellPage != NULL);
    (void)ArmIortInitialize(NULL, OS_ENOENT);
    __CheckDoorbellPage(REQUESTER_A, -1);
    assert(__LogCount(OSSYSLOGLEVEL_WARNING, "PCI functions get no ITS controllers") == 0);

    __Reset();
    g_registerOperationsStatus = OS_EEXISTS;
    __Boot(1, 1);
    assert(g_itsUnits[0].State == Arm64ItsUnitReady && g_operations.CreateController == NULL);
    assert(__LogCount(OSSYSLOGLEVEL_WARNING, "PCI functions get no ITS controllers") == 1);
    puts("ITS PCI registration: with and without an ITS, a refused table does not stop the boot passed");
}

int
main(void)
{
    __TestRegistration();
    __TestRouteFound();
    __TestNoRoute();
    __TestFirstUnitFailed();
    __TestNoReadyUnit();
    __TestBehindSmmu();
    __TestDeviceIdPastTable();
    __TestSharedDeviceId();
    __Reset();
    puts("GICv3 ITS PCI function tests: PASS");
    return 0;
}
