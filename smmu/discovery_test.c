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
 */

// Exercise copied discovery through the real ACPICA table-validation boundary.
// Every lookup receives an exactly sized allocation, released before queries.
// Fixture builders use wire offsets directly so a wrong production structure
// size cannot silently produce matching test input. Sizes are bytes.
#include <arch/iommu.h>
#include <arm64/smmu-discovery.h>
#include <arm64/acpi.h>
#include <arm64/iort.h>
#include <dma/iommu.h>
#include <os/types/acpi_pci.h>
#include <os/types/interrupt.h>
#include <firmware/acpi/path.h>
#include <log.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

struct Arm64Platform g_arm64Platform;

static uint8_t  g_table[65536];
static size_t   g_length;
static unsigned g_allocations;
static int      g_failAfter = -1;
static unsigned g_getCalls;
static oserr_t g_tableStatus = OS_EOK;

void*
kmalloc(
    size_t size)
{
    void* pointer;

    if (g_failAfter == 0) {
        return NULL;
    }
    if (g_failAfter > 0) {
        g_failAfter--;
    }
    pointer = malloc(size);
    assert(pointer != NULL);
    g_allocations++;
    return pointer;
}

void
kfree(
    void* pointer)
{
    if (pointer != NULL) {
        assert(g_allocations != 0);
        g_allocations--;
        free(pointer);
    }
}

void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char* format,
    ...)
{
    (void)level;
    (void)format;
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
    size_t size = header->Length < sizeof(*header) ? sizeof(*header) : header->Length;
    void* copy;

    assert(!memcmp(signature, "IORT", 4) && instance == 0);
    g_getCalls++;
    if (g_tableStatus != OS_EOK) {
        return g_tableStatus;
    }
    assert(size <= sizeof(g_table));
    copy = malloc(size);
    assert(copy != NULL);
    memcpy(copy, g_table, size);
    *result = copy;
    return OS_EOK;
}

static ACPI_IORT_NODE*
__Node(
    uint32_t offset)
{
    return (void*)(g_table + offset);
}

static void*
__Body(
    uint32_t offset)
{
    return g_table + offset + 16;
}

static ACPI_IORT_ID_MAPPING*
__Map(
    uint32_t offset,
    uint32_t index)
{
    return (void*)(g_table + offset + __Node(offset)->MappingOffset + index * 20);
}

// The SMMU units of a normal generic AArch64 build. iommu.c asks them, and no
// unit of these tables is started, so a named component behind an MMU-500
// gets no direct route.
oserr_t ArmSMMUUnitsDiscover(void) { return OS_ENOENT; }

oserr_t
ArmSMMUUnitsResolvePci(uint32_t segment, uint16_t requesterId, DMAIOMMURoute_t* routeOut)
{
    (void)segment;
    (void)requesterId;
    (void)routeOut;
    return OS_ENOTSUPPORTED;
}

oserr_t
ArmSMMUUnitsCheckNamedComponent(const char* path)
{
    (void)path;
    return OS_ENOTSUPPORTED;
}

oserr_t
ArmSMMUUnitsGetNamedComponentRoute(const char* path, uint32_t* flagsOut)
{
    (void)path;
    (void)flagsOut;
    return OS_ENOTSUPPORTED;
}

oserr_t
ArmSMMUUnitsResolveAcpiDevice(
    const char*                path,
    DMAIOMMUUnit_t**           unitOut,
    uint32_t*                  hardwareIDs,
    uint32_t                   capacity,
    uint32_t*                  countOut,
    enum SHMDeviceCachePolicy* cachePolicyOut,
    uint64_t*                  addressLimitOut)
{
    (void)path;
    (void)unitOut;
    (void)hardwareIDs;
    (void)capacity;
    (void)countOut;
    (void)cachePolicyOut;
    (void)addressLimitOut;
    return OS_ENOTSUPPORTED;
}

static void
__Reset(void)
{
    ACPI_TABLE_IORT* table = (void*)g_table;

    assert(g_allocations == 0);
    memset(g_table, 0, sizeof(g_table));
    memcpy(table->Header.Signature, "IORT", 4);
    table->Header.Revision = 5;
    table->NodeOffset = 48;
    g_length = 48;
    g_failAfter = -1;
    g_tableStatus = OS_EOK;
}

static uint32_t
__AddNode(
    uint8_t type,
    uint8_t revision,
    uint16_t fixed,
    uint32_t maps)
{
    ACPI_TABLE_IORT* table = (void*)g_table;
    uint32_t offset = (uint32_t)g_length;
    ACPI_IORT_NODE* node = __Node(offset);

    g_length += fixed + maps * 20;
    assert(g_length <= sizeof(g_table));
    node->Type = type;
    node->Revision = revision;
    node->Length = fixed + maps * 20;
    node->Identifier = table->NodeCount++;
    node->MappingCount = maps;
    node->MappingOffset = maps == 0 ? 0 : fixed;
    return offset;
}

static uint32_t
__V3(
    uint32_t maps)
{
    uint32_t offset = __AddNode(4, 4, 68, maps);
    ACPI_IORT_SMMU_V3* smmu = __Body(offset);

    smmu->BaseAddress = 0x100000000ULL;
    smmu->Flags = 1;
    smmu->EventGsiv = 74;
    smmu->GerrGsiv = 75;
    smmu->PriGsiv = 76;
    smmu->SyncGsiv = 77;
    return offset;
}

static uint32_t
__Mmu500(void)
{
    uint32_t offset = __AddNode(3, 3, 92, 0);
    ACPI_IORT_SMMU* smmu = __Body(offset);
    ACPI_IORT_SMMU_GSI* global = (void*)(g_table + offset + 60);
    uint32_t contexts[] = {100, 1, 100, 1};

    smmu->BaseAddress = 0x200000000ULL;
    smmu->Span = 0x40000;
    smmu->Model = 3;
    smmu->Flags = 2;
    smmu->GlobalInterruptOffset = 60;
    smmu->ContextInterruptCount = 2;
    smmu->ContextInterruptOffset = 76;
    global->NSgIrpt = 99;
    memcpy(g_table + offset + 76, contexts, sizeof(contexts));
    return offset;
}

static uint32_t
__Root(
    uint32_t target,
    uint32_t segment,
    uint32_t first,
    uint32_t count,
    uint32_t output)
{
    uint32_t offset = __AddNode(2, 3, 36, 1);
    ACPI_IORT_ROOT_COMPLEX* root = __Body(offset);

    root->PciSegmentNumber = segment;
    root->MemoryProperties = 0x0300000000000001ULL;
    root->MemoryAddressLimit = 64;
    *__Map(offset, 0) = (ACPI_IORT_ID_MAPPING){first, count, output, target, 0};
    return offset;
}

static uint32_t
__Named(
    uint32_t target,
    uint32_t count)
{
    uint32_t offset = __AddNode(1, 4, 40, count);
    ACPI_IORT_NAMED_COMPONENT* named = __Body(offset);

    named->MemoryAddressLimit = 40;
    memcpy(named->DeviceName, "\\_SB_.DEV0", 11);
    for (uint32_t i = 0; i < count; i++) {
        // The ignored fields deliberately overflow if incorrectly added.
        *__Map(offset, i) = (ACPI_IORT_ID_MAPPING){UINT32_MAX, UINT32_MAX, i, target, 1};
    }
    return offset;
}

// A named component like __Named, with its own device path. The fixed part
// leaves 11 bytes for the path and its NUL.
static uint32_t
__NamedPath(
    uint32_t    target,
    uint32_t    count,
    const char* path)
{
    uint32_t offset = __Named(target, count);
    ACPI_IORT_NAMED_COMPONENT* named = __Body(offset);

    assert(strlen(path) < 11);
    memset(named->DeviceName, 0, 11);
    memcpy(named->DeviceName, path, strlen(path) + 1);
    return offset;
}

static uint32_t
__Rmr(
    uint32_t target,
    uint32_t first,
    uint32_t count)
{
    uint32_t offset = __AddNode(6, 3, 48, 1);
    ACPI_IORT_RMR* rmr = __Body(offset);
    ACPI_IORT_RMR_DESC descriptor = {0x100000, 0x10000, 0};

    rmr->RmrCount = 1;
    rmr->RmrOffset = 28;
    memcpy(g_table + offset + 28, &descriptor, sizeof(descriptor));
    *__Map(offset, 0) = (ACPI_IORT_ID_MAPPING){UINT32_MAX, count, first, target, 0};
    return offset;
}

static void
__Checksum(void)
{
    ACPI_TABLE_HEADER* header = (void*)g_table;
    uint8_t checksum = 0;

    header->Checksum = 0;
    for (uint32_t i = 0; i < header->Length; i++) {
        checksum += g_table[i];
    }
    header->Checksum = (uint8_t)-checksum;
}

static void
__Finish(void)
{
    ((ACPI_TABLE_HEADER*)g_table)->Length = (uint32_t)g_length;
    __Checksum();
}

static oserr_t
__CreateIort(ArmIortCatalogue_t** catalogueOut)
{
    const ACPI_TABLE_HEADER* header = NULL;
    oserr_t                  status;

    if (catalogueOut == NULL) {
        return ArmIortCreate(NULL, NULL);
    }
    if (*catalogueOut != NULL) {
        return ArmIortCreate((const ACPI_TABLE_HEADER*)g_table, catalogueOut);
    }
    status = Arm64AcpiGetTable(ACPI_SIG_IORT, sizeof(ACPI_TABLE_IORT), &header);
    if (status != OS_EOK) {
        return status;
    }
    return ArmIortCreate(header, catalogueOut);
}

static oserr_t
__InitIort(void)
{
    const ACPI_TABLE_HEADER* header = NULL;
    oserr_t                  status;

    if (ArmIortIsInitialized()) {
        return ArmIortInitialize(NULL, OS_EOK);
    }
    status = Arm64AcpiGetTable(ACPI_SIG_IORT, sizeof(ACPI_TABLE_IORT), &header);
    return ArmIortInitialize(header, status);
}

static oserr_t
__DiscoverAcpi(ArmSMMUDiscovery_t** discoveryOut)
{
    ArmIortCatalogue_t* catalogue = NULL;
    oserr_t status;

    if (discoveryOut == NULL) return OS_EINVALPARAMS;
    if (*discoveryOut != NULL) return OS_EBUSY;
    status = __CreateIort(&catalogue);
    if (status != OS_EOK) return status;
    status = ArmSMMUDiscoverIort(catalogue, discoveryOut);
    ArmIortDestroy(&catalogue);
    return status;
}

static ArmSMMUDiscovery_t*
__Discover(void)
{
    ArmSMMUDiscovery_t* discovery = NULL;

    __Finish();
    assert(__DiscoverAcpi(&discovery) == OS_EOK);
    assert(discovery != NULL);
    return discovery;
}

static void
__Reject(
    oserr_t expected)
{
    ArmSMMUDiscovery_t* discovery = NULL;

    __Finish();
    assert(__DiscoverAcpi(&discovery) == expected);
    assert(discovery == NULL && g_allocations == 0);
}

static void
__LookupError(
    ArmSMMUDiscovery_t* discovery,
    uint32_t segment,
    uint16_t rid,
    oserr_t expected)
{
    ArmSMMUDeviceRoute_t result;
    ArmSMMUDeviceRoute_t before;

    memset(&result, 0xa5, sizeof(result));
    before = result;
    assert(ArmSMMUResolvePci(discovery, segment, rid, &result) == expected);
    assert(!memcmp(&result, &before, sizeof(result)));
}

static void
__NamedError(
    ArmSMMUDiscovery_t* discovery,
    oserr_t expected)
{
    ArmSMMUDeviceRoute_t result;
    ArmSMMUDeviceRoute_t before;

    memset(&result, 0xa5, sizeof(result));
    before = result;
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.DEV0", &result) == expected);
    assert(!memcmp(&result, &before, sizeof(result)));
}

static void
__MixedCatalogue(void)
{
    uint32_t v3, mmu500, its, named;
    ArmSMMUDiscovery_t* discovery;
    ArmSMMUDescription_t unit;
    ArmSMMUDeviceRoute_t route;

    __Reset();
    v3 = __V3(1);
    mmu500 = __Mmu500();
    its = __AddNode(0, 1, 24, 0);
    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    *__Map(v3, 0) = (ACPI_IORT_ID_MAPPING){0, 65535, 0x10000, its, 0};
    __Root(v3, 0, 0, 65535, 0);
    __Root(mmu500, 1, 0x100, 255, 0x20);
    named = __Named(v3, 3);
    __Map(named, 0)->OutputBase = 9;
    __Map(named, 1)->OutputBase = 3;
    __Map(named, 2)->OutputBase = 9;
    discovery = __Discover();
    // Poison firmware bytes after release. Queries must use copied records.
    memset(g_table, 0xe5, g_length);
    assert(ArmSMMUGetUnitCount(discovery) == 2);
    assert(ArmSMMUGetUnitDescription(discovery, 0, &unit) == OS_EOK);
    assert(unit.Kind == ArmSMMUv3 && unit.RegisterBase == 0x100000000ULL);
    assert(unit.RegisterLength == 0x20000 && unit.TableCoherent);
    assert(unit.V3.EventQueue.Line == 74 && unit.V3.GlobalError.Line == 75);
    assert(unit.V3.EventQueue.Flags == INTERRUPT_ACPICONFORM_PRESENT);
    assert(unit.V3.GlobalError.Flags == INTERRUPT_ACPICONFORM_PRESENT);
    unit.RegisterBase = 0;
    assert(ArmSMMUGetUnitDescription(discovery, 0, &unit) == OS_EOK && unit.RegisterBase != 0);
    assert(ArmSMMUGetUnitDescription(discovery, 1, &unit) == OS_EOK);
    assert(unit.Kind == ArmSMMU500 && unit.Mmu500.ContextInterruptCount == 2);
    assert(unit.Mmu500.GlobalFault.Line == 99);
    assert(unit.Mmu500.ConfigurationFault.Line == UINT32_MAX && unit.Mmu500.ConfigurationFault.Flags == 0);
    assert(unit.Mmu500.ContextInterrupts[0].Line == 100 && unit.Mmu500.ContextInterrupts[1].Line == 100);
    assert(unit.Mmu500.ContextInterrupts[0].Flags == INTERRUPT_ACPICONFORM_PRESENT);
    assert(ArmSMMUResolvePci(discovery, 0, 0, &route) == OS_EOK && route.Requesters[0] == 0);
    assert(ArmSMMUResolvePci(discovery, 0, 65535, &route) == OS_EOK && route.Requesters[0] == 65535);
    assert(route.UnitIndex == 0 && route.CachePolicy == SHMDeviceCacheCoherent && route.AddressLimit == UINT64_MAX);
    assert(ArmSMMUResolvePci(discovery, 1, 0x1ff, &route) == OS_EOK && route.Requesters[0] == 0x11f);
    assert(route.UnitIndex == 1);
    __LookupError(discovery, 1, 0xff, OS_ENOENT);
    __LookupError(discovery, 1, 0x200, OS_ENOENT);
    __LookupError(discovery, 2, 0, OS_ENOENT);
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.DEV0", &route) == OS_EOK);
    assert(route.RequesterCount == 2 && route.Requesters[0] == 3 && route.Requesters[1] == 9);
    assert(route.CachePolicy == SHMDeviceCacheNonCoherent && route.AddressLimit == 0xffffffffffULL);
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.NONE", &route) == OS_ENOENT);
    ArmSMMUDiscoveryDestroy(&discovery);
    assert(discovery == NULL && g_allocations == 0);
}

// A named component with stream IDs on two MMU-500 units, as the Zenbook's
// GPU0. ArmSMMUResolveAcpiDevice refuses it, as one DMA domain binds to one
// unit. ArmSMMUResolveAcpiDeviceOnUnit gives the IDs of each unit, so the
// check of an MMU-500 that is not started can judge each unit on its own.
static void
__NamedOnTwoUnits(void)
{
    uint32_t             first, second, v3, named;
    ArmSMMUDiscovery_t*  discovery;
    ArmSMMUDeviceRoute_t route;
    ArmSMMUDeviceRoute_t before;

    __Reset();
    first = __Mmu500();
    second = __Mmu500();
    ((ACPI_IORT_SMMU*)__Body(second))->BaseAddress = 0x3da0000ULL;
    v3 = __V3(0);
    __Root(v3, 0, 0, 65535, 0);
    named = __Named(first, 3);
    __Map(named, 0)->OutputBase = 0x400;
    __Map(named, 1)->OutputBase = 0x10;
    __Map(named, 1)->OutputReference = second;
    __Map(named, 2)->OutputBase = 0x401;
    discovery = __Discover();
    assert(ArmSMMUGetUnitCount(discovery) == 3);

    memset(&route, 0xa5, sizeof(route));
    before = route;
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.DEV0", &route) == OS_ENOTSUPPORTED);
    assert(!memcmp(&route, &before, sizeof(route)));

    // Unit 0 is the first MMU-500, unit 1 the second, unit 2 the SMMUv3.
    assert(ArmSMMUResolveAcpiDeviceOnUnit(discovery, "\\_SB.DEV0", 0, &route) == OS_EOK);
    assert(route.UnitIndex == 0 && route.RequesterCount == 2);
    assert(route.Requesters[0] == 0x400 && route.Requesters[1] == 0x401);
    assert(route.CachePolicy == SHMDeviceCacheNonCoherent && route.AddressLimit == 0xffffffffffULL);
    assert(ArmSMMUResolveAcpiDeviceOnUnit(discovery, "\\_SB_.DEV0", 1, &route) == OS_EOK);
    assert(route.UnitIndex == 1 && route.RequesterCount == 1 && route.Requesters[0] == 0x10);

    // No mapping to the SMMUv3, an unknown path, and bad arguments.
    memset(&route, 0xa5, sizeof(route));
    before = route;
    assert(ArmSMMUResolveAcpiDeviceOnUnit(discovery, "\\_SB_.DEV0", 2, &route) == OS_ENOENT);
    assert(ArmSMMUResolveAcpiDeviceOnUnit(discovery, "\\_SB_.NONE", 0, &route) == OS_ENOENT);
    assert(ArmSMMUResolveAcpiDeviceOnUnit(discovery, "\\_SB_.DEV0", 3, &route) == OS_EINVALPARAMS);
    assert(ArmSMMUResolveAcpiDeviceOnUnit(discovery, "_SB_.DEV0", 0, &route) == OS_EINVALPARAMS);
    assert(ArmSMMUResolveAcpiDeviceOnUnit(discovery, "\\_SB_.DEV0", 0, NULL) == OS_EINVALPARAMS);
    assert(ArmSMMUResolveAcpiDeviceOnUnit(NULL, "\\_SB_.DEV0", 0, &route) == OS_EINVALPARAMS);
    assert(!memcmp(&route, &before, sizeof(route)));
    ArmSMMUDiscoveryDestroy(&discovery);
    assert(discovery == NULL && g_allocations == 0);
}

static void
__Boundaries(void)
{
    uint32_t unit, root, named;
    ArmSMMUDiscovery_t* discovery;
    ArmSMMUDeviceRoute_t route;

    __Reset();
    unit = __V3(0);
    __Root(unit, 0, 0, 0x7fff, 0);
    __Root(unit, 0, 0x8000, 0x7fff, 0x8000);
    discovery = __Discover();
    assert(ArmSMMUResolvePci(discovery, 0, 0x8000, &route) == OS_EOK && route.Requesters[0] == 0x8000);
    ArmSMMUDiscoveryDestroy(&discovery);
    __Reset();
    unit = __V3(0);
    root = __Root(unit, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX);
    __Map(root, 0)->Flags = 1;
    discovery = __Discover();
    assert(ArmSMMUResolvePci(discovery, UINT32_MAX, 0, &route) == OS_EOK && route.Requesters[0] == UINT32_MAX);
    assert(ArmSMMUResolvePci(discovery, UINT32_MAX, 65535, &route) == OS_EOK && route.Requesters[0] == UINT32_MAX);
    ArmSMMUDiscoveryDestroy(&discovery);
    for (uint32_t count = 255; count <= 256; count++) {
        __Reset();
        unit = __V3(0);
        named = __Named(unit, 1);
        *__Map(named, 0) = (ACPI_IORT_ID_MAPPING){0, count, UINT32_MAX - count, unit, 0};
        discovery = __Discover();
        if (count == 255) {
            assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.DEV0", &route) == OS_EOK);
            assert(route.RequesterCount == 256 && route.Requesters[255] == UINT32_MAX);
        } else {
            __NamedError(discovery, OS_ENOTSUPPORTED);
        }
        ArmSMMUDiscoveryDestroy(&discovery);
    }
}

static void
__UnsupportedRoutes(void)
{
    uint32_t v3, mmu500, named, root, its;
    ArmSMMUDiscovery_t* discovery;
    ArmSMMUDeviceRoute_t route;

    __Reset();
    v3 = __V3(0);
    mmu500 = __Mmu500();
    __Root(v3, 0, 0, 65535, 0);
    __Root(mmu500, 1, 0, 65535, 0);
    named = __Named(v3, 2);
    __Map(named, 1)->OutputBase = 9;
    __Rmr(v3, 9, 0);
    discovery = __Discover();
    __LookupError(discovery, 0, 9, OS_ENOTSUPPORTED);
    assert(ArmSMMUResolvePci(discovery, 0, 8, &route) == OS_EOK);
    assert(ArmSMMUResolvePci(discovery, 0, 10, &route) == OS_EOK);
    assert(ArmSMMUResolvePci(discovery, 1, 9, &route) == OS_EOK && route.UnitIndex == 1);
    __NamedError(discovery, OS_ENOTSUPPORTED);
    ArmSMMUDiscoveryDestroy(&discovery);
    __Reset();
    v3 = __V3(0);
    mmu500 = __Mmu500();
    ((ACPI_IORT_SMMU*)__Body(mmu500))->Model = 0x80;
    __Root(mmu500, 0, 0, 65535, 0);
    discovery = __Discover();
    assert(ArmSMMUGetUnitCount(discovery) == 1);
    __LookupError(discovery, 0, 0, OS_ENOTSUPPORTED);
    ArmSMMUDiscoveryDestroy(&discovery);
    __Reset();
    v3 = __V3(0);
    mmu500 = __Mmu500();
    named = __Named(v3, 2);
    __Map(named, 1)->OutputReference = mmu500;
    discovery = __Discover();
    __NamedError(discovery, OS_ENOTSUPPORTED);
    ArmSMMUDiscoveryDestroy(&discovery);
    __Reset();
    its = __AddNode(0, 1, 24, 0);
    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    __Root(its, 0, 0, 65535, 0);
    __Named(its, 1);
    discovery = __Discover();
    __LookupError(discovery, 0, 0, OS_ENOENT);
    __NamedError(discovery, OS_ENOENT);
    ArmSMMUDiscoveryDestroy(&discovery);
    __Reset();
    v3 = __V3(1);
    mmu500 = __Mmu500();
    *__Map(v3, 0) = (ACPI_IORT_ID_MAPPING){0, 0, 0, mmu500, 0};
    root = __Root(v3, 0, 0, 0, 0);
    discovery = __Discover();
    __LookupError(discovery, 0, 0, OS_ENOTSUPPORTED);
    ArmSMMUDiscoveryDestroy(&discovery);
    ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryAddressLimit = 0;
    discovery = __Discover();
    __LookupError(discovery, 0, 0, OS_ENOTSUPPORTED);
    ArmSMMUDiscoveryDestroy(&discovery);
}

static void
__Malformed(void)
{
    uint32_t unit, root, other;

    // Each case starts from fresh valid bytes. These are parser contract tests,
    // not replicas of its private helpers or internal catalogue layout.
    for (unsigned test = 0; test < 20; test++) {
        __Reset();
        unit = __V3(0);
        root = __Root(unit, 0, 0, 65535, 0);
        switch (test) {
            case 0: __Node(root)->MappingOffset = 16; break;
            case 1: __Node(root)->MappingOffset = UINT32_MAX; break;
            case 2: __Node(root)->MappingCount = UINT32_MAX; break;
            case 3: __Node(root)->Length = 0; break;
            case 4: __Map(root, 0)->OutputReference++; break;
            case 5: __Map(root, 0)->OutputReference = root; break;
            case 6: __Map(root, 0)->OutputBase = UINT32_MAX; break;
            case 7: __Map(root, 0)->InputBase = 1; break;
            case 8: __Map(root, 0)->Flags = 2; break;
            case 9: __Root(unit, 0, 65535, 0, 0); break;
            case 10: other = __V3(0); (void)other; break;
            case 11: ((ACPI_IORT_SMMU_V3*)__Body(unit))->BaseAddress = UINT64_MAX - 4095; break;
            case 12: ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryAddressLimit = 65; break;
            case 13: __Node(root)->Identifier = __Node(unit)->Identifier; break;
            case 14: ((ACPI_TABLE_IORT*)g_table)->NodeOffset = 0; break;
            case 15: ((ACPI_TABLE_IORT*)g_table)->NodeCount++; break;
            case 16: ((ACPI_TABLE_IORT*)g_table)->NodeCount--; break;
            case 17: ((ACPI_TABLE_IORT*)g_table)->Reserved = 1; break;
            case 18: ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryProperties = 2; break;
            case 19: ((ACPI_IORT_SMMU_V3*)__Body(unit))->Reserved = 1; break;
        }
        __Reject(OS_EINVALPARAMS);
    }
    for (unsigned test = 0; test < 8; test++) {
        __Reset();
        unit = __Mmu500();
        other = __Named(unit, 1);
        switch (test) {
            case 0: ((ACPI_IORT_SMMU*)__Body(unit))->ContextInterruptOffset = 60; break;
            case 1: ((ACPI_IORT_SMMU*)__Body(unit))->GlobalInterruptOffset = 44; break;
            case 2: ((ACPI_IORT_SMMU*)__Body(unit))->PmuInterruptCount = UINT32_MAX; break;
            case 3: memset(g_table + other + 29, 'A', 11); break;
            case 4: g_table[other + 29] = 'A'; break;
            case 5: g_table[other + 30] = '0'; break;
            case 6: __Named(unit, 1); break;
            case 7: ((ACPI_IORT_SMMU_GSI*)(g_table + unit + 60))->NSgIrptFlags = 2; break;
        }
        __Reject(OS_EINVALPARAMS);
    }
    __Reset();
    unit = __V3(1);
    other = __Mmu500();
    // Two-node cycle uses the v3 map and a root in the opposite direction.
    root = __Root(unit, 0, 0, 0, 0);
    *__Map(unit, 0) = (ACPI_IORT_ID_MAPPING){0, 0, 0, root, 0};
    __Reject(OS_EINVALPARAMS);
    __Reset();
    unit = __V3(0);
    other = __Rmr(unit, UINT32_MAX, 1);
    __Reject(OS_EINVALPARAMS);
    __Map(other, 0)->IdCount = 0;
    ((ACPI_IORT_RMR*)__Body(other))->RmrOffset = 16;
    __Reject(OS_EINVALPARAMS);
}

static void
__LimitsAndRevisions(void)
{
    uint32_t unit, root;
    ArmSMMUDiscovery_t* discovery;
    ArmSMMUDeviceRoute_t route;

    __Reset();
    for (uint32_t i = 0; i < 9; i++) {
        unit = __V3(0);
        ((ACPI_IORT_SMMU_V3*)__Body(unit))->BaseAddress += i * 0x20000;
        if (i == 7) {
            discovery = __Discover();
            assert(ArmSMMUGetUnitCount(discovery) == 8);
            ArmSMMUDiscoveryDestroy(&discovery);
        }
    }
    __Reject(OS_ENOTSUPPORTED);
    __Reset();
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t its = __AddNode(0, 1, 24, 0);

        ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    }
    discovery = __Discover();
    assert(ArmSMMUGetUnitCount(discovery) == 0);
    ArmSMMUDiscoveryDestroy(&discovery);
    ((ACPI_TABLE_IORT*)g_table)->NodeCount = 257;
    __Reject(OS_ENOTSUPPORTED);
    __Reset();
    unit = __V3(0);
    __Named(unit, 256);
    discovery = __Discover();
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.DEV0", &route) == OS_EOK);
    assert(route.RequesterCount == 256);
    ArmSMMUDiscoveryDestroy(&discovery);
    __Reset();
    unit = __V3(0);
    __Named(unit, 257);
    __Reject(OS_ENOTSUPPORTED);
    __Reset();
    unit = __V3(0);
    root = __Root(unit, 0, 0, 0, 0);
    __Node(unit)->Revision = 99;
    __Reject(OS_ENOTSUPPORTED);
    __Node(unit)->Revision = 4;
    ((ACPI_TABLE_HEADER*)g_table)->Revision = 6;
    __Reject(OS_ENOTSUPPORTED);
    ((ACPI_TABLE_HEADER*)g_table)->Revision = 0;
    discovery = __Discover();
    assert(ArmSMMUResolvePci(discovery, 0, 0, &route) == OS_EOK);
    ArmSMMUDiscoveryDestroy(&discovery);
    // Root revision 4 has four additional fixed bytes before the mapping.
    ((ACPI_TABLE_HEADER*)g_table)->Revision = 5;
    memmove(g_table + root + 40, g_table + root + 36, 20);
    memset(g_table + root + 36, 0, 4);
    __Node(root)->Revision = 4;
    __Node(root)->Length += 4;
    __Node(root)->MappingOffset = 40;
    g_length += 4;
    discovery = __Discover();
    assert(ArmSMMUResolvePci(discovery, 0, 0, &route) == OS_EOK);
    ArmSMMUDiscoveryDestroy(&discovery);
    __Node(root)->MappingOffset = 36;
    __Reject(OS_EINVALPARAMS);
}

static void
__LegacyLayouts(void)
{
    uint32_t unit, root;
    ACPI_IORT_SMMU_V3* smmu;
    ACPI_IORT_ROOT_COMPLEX* pci;
    ArmSMMUDiscovery_t* discovery;
    ArmSMMUDeviceRoute_t route;

    __Reset();
    ((ACPI_TABLE_HEADER*)g_table)->Revision = 0;
    // Revision-zero v3 stops before PXM and DeviceID index. Revision-zero
    // roots stop before the address limit, so firmware states no limit and
    // the route gets the widest one.
    unit = __AddNode(4, 0, 60, 0);
    smmu = __Body(unit);
    smmu->BaseAddress = 0x8000000;
    smmu->Flags = 1;
    smmu->EventGsiv = 74;
    smmu->GerrGsiv = 75;
    root = __AddNode(2, 0, 32, 1);
    pci = __Body(root);
    pci->MemoryProperties = 0x0300000000000001ULL;
    *__Map(root, 0) = (ACPI_IORT_ID_MAPPING){0, 65535, 0, unit, 0};
    __Named(unit, 1);
    discovery = __Discover();
    assert(ArmSMMUGetUnitCount(discovery) == 1);
    assert(ArmSMMUResolvePci(discovery, 0, 0, &route) == OS_EOK);
    assert(route.AddressLimit == UINT64_MAX);
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.DEV0", &route) == OS_EOK);
    ArmSMMUDiscoveryDestroy(&discovery);
}


static void
__AuxiliaryCoverage(void)
{
    uint32_t unit, its, root, named, monitor, rmrNode;
    ArmSMMUDiscovery_t* discovery;
    ArmSMMUDescription_t description;

    __Reset();
    unit = __V3(1);
    its = __AddNode(0, 1, 24, 0);
    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    // The selected control-MSI mapping ignores both input fields even though
    // its flag is clear. Event IRQ zero is copied as an absent wired line.
    ((ACPI_IORT_SMMU_V3*)__Body(unit))->EventGsiv = 0;
    *__Map(unit, 0) = (ACPI_IORT_ID_MAPPING){UINT32_MAX, UINT32_MAX, 42, its, 0};
    root = __Root(unit, 0, 0, 0, 0);
    named = __Named(unit, 1);
    for (unsigned i = 0; i < 3; i++) {
        ACPI_IORT_PMCG* pmcg;

        monitor = __AddNode(5, 2, 40, 1);
        pmcg = __Body(monitor);
        pmcg->NodeReference = i == 0 ? unit : (i == 1 ? root : named);
        *__Map(monitor, 0) = (ACPI_IORT_ID_MAPPING){UINT32_MAX, UINT32_MAX, 43, its, 0};
    }
    discovery = __Discover();
    assert(ArmSMMUGetUnitDescription(discovery, 0, &description) == OS_EOK);
    assert(description.V3.EventQueue.Line == UINT32_MAX && description.V3.EventQueue.Flags == 0);
    ArmSMMUDiscoveryDestroy(&discovery);
    ((ACPI_IORT_SMMU_V3*)__Body(unit))->IdMappingIndex = 1;
    __Reject(OS_EINVALPARAMS);
    ((ACPI_IORT_SMMU_V3*)__Body(unit))->IdMappingIndex = 0;
    ((ACPI_IORT_PMCG*)__Body(monitor))->NodeReference++;
    __Reject(OS_EINVALPARAMS);

    // Individually bounded RMR nodes can still exceed the catalogue-wide
    // descriptor budget. The boundary case succeeds before one more is added.
    __Reset();
    unit = __V3(0);
    rmrNode = __AddNode(6, 3, 28 + 256 * 20, 1);
    ((ACPI_IORT_RMR*)__Body(rmrNode))->RmrCount = 256;
    ((ACPI_IORT_RMR*)__Body(rmrNode))->RmrOffset = 28;
    for (uint32_t i = 0; i < 256; i++) {
        ACPI_IORT_RMR_DESC range = {0x10000ULL * i, 0x10000, 0};

        memcpy(g_table + rmrNode + 28 + i * 20, &range, sizeof(range));
    }
    *__Map(rmrNode, 0) = (ACPI_IORT_ID_MAPPING){0, 0, 0, unit, 0};
    discovery = __Discover();
    ArmSMMUDiscoveryDestroy(&discovery);
    __Rmr(unit, 1, 0);
    __Reject(OS_ENOTSUPPORTED);
}

static void
__FailureCleanup(void)
{
    uint32_t unit;
    unsigned before;
    ArmSMMUDiscovery_t* discovery = NULL;
    ArmSMMUDescription_t description, saved;

    __Reset();
    unit = __V3(0);
    __Named(unit, 1);
    __Finish();
    for (int failure = 0; failure < 3; failure++) {
        g_failAfter = failure;
        assert(__DiscoverAcpi(&discovery) == OS_EOOM);
        assert(discovery == NULL && g_allocations == 0);
    }
    g_failAfter = -1;
    g_tableStatus = OS_ENOENT;
    assert(__DiscoverAcpi(&discovery) == OS_ENOENT);
    g_tableStatus = OS_EUNKNOWN;
    assert(__DiscoverAcpi(&discovery) == OS_EUNKNOWN);
    g_tableStatus = OS_EOK;
    g_table[10] ^= 1;
    assert(__DiscoverAcpi(&discovery) == OS_EINVALPARAMS);
    assert(g_allocations == 0);
    g_table[10] ^= 1;
    discovery = __Discover();
    before = g_getCalls;
    assert(__DiscoverAcpi(&discovery) == OS_EBUSY);
    assert(__DiscoverAcpi(NULL) == OS_EINVALPARAMS);
    assert(before == g_getCalls);
    memset(&description, 0xa5, sizeof(description));
    saved = description;
    assert(ArmSMMUGetUnitDescription(discovery, 1, &description) == OS_ENOENT);
    assert(!memcmp(&description, &saved, sizeof(description)));
    assert(ArmSMMUGetUnitDescription(NULL, 0, &description) == OS_EINVALPARAMS);
    assert(ArmSMMUGetUnitDescription(discovery, 0, NULL) == OS_EINVALPARAMS);
    assert(ArmSMMUGetUnitCount(NULL) == 0);
    __LookupError(NULL, 0, 0, OS_EINVALPARAMS);
    assert(ArmSMMUResolvePci(discovery, 0, 0, NULL) == OS_EINVALPARAMS);
    assert(ArmSMMUResolveAcpiDevice(discovery, NULL, NULL) == OS_EINVALPARAMS);
    ArmSMMUDiscoveryDestroy(&discovery);
    ArmSMMUDiscoveryDestroy(&discovery);
    ArmSMMUDiscoveryDestroy(NULL);
}

static void
__TruncationAndByteMutations(void)
{
    uint8_t original[512];
    uint32_t unit;
    size_t length;

    __Reset();
    unit = __V3(0);
    __Root(unit, 0, 0, 65535, 0);
    __Finish();
    length = g_length;
    assert(length < sizeof(original));
    memcpy(original, g_table, length);
    for (size_t prefix = 0; prefix < length; prefix++) {
        ArmSMMUDiscovery_t* discovery = NULL;

        memcpy(g_table, original, length);
        ((ACPI_TABLE_HEADER*)g_table)->Length = (uint32_t)prefix;
        __Checksum();
        assert(__DiscoverAcpi(&discovery) != OS_EOK);
        assert(discovery == NULL && g_allocations == 0);
    }
    // Deterministic byte mutations check memory safety and balanced cleanup.
    // They complement the semantic assertions above, not replace them.
    for (size_t byte = 48; byte < length; byte++) {
        ArmSMMUDiscovery_t* discovery = NULL;
        oserr_t status;

        memcpy(g_table, original, length);
        g_table[byte] ^= 0xff;
        __Checksum();
        status = __DiscoverAcpi(&discovery);
        if (status == OS_EOK) {
            assert(ArmSMMUGetUnitCount(discovery) <= 8);
            ArmSMMUDiscoveryDestroy(&discovery);
        } else {
            assert(discovery == NULL);
        }
        assert(g_allocations == 0);
    }
}

/** Build a root with either no output or a complete, split ITS mapping. */
static uint32_t
__DirectRoot(
    uint32_t maps)
{
    uint32_t its = __AddNode(0, 1, 24, 0);
    uint32_t offset = __AddNode(2, 3, 36, maps);
    ACPI_IORT_ROOT_COMPLEX* root = __Body(offset);

    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    root->MemoryProperties = 0x0300000000000001ULL;
    root->MemoryAddressLimit = 64;
    if (maps == 1) {
        *__Map(offset, 0) = (ACPI_IORT_ID_MAPPING){0, 65535, 0, its, 0};
    } else if (maps == 2) {
        // Reverse firmware order to exercise coverage independently of sorting.
        *__Map(offset, 0) = (ACPI_IORT_ID_MAPPING){0x8000, 0x7fff, 0x8000, its, 0};
        *__Map(offset, 1) = (ACPI_IORT_ID_MAPPING){0, 0x7fff, 0, its, 0};
    }
    return offset;
}

static ArmIortCatalogue_t*
__Catalogue(void)
{
    ArmIortCatalogue_t* catalogue = NULL;

    __Finish();
    assert(__CreateIort(&catalogue) == OS_EOK);
    assert(catalogue != NULL);
    return catalogue;
}

static void
__DirectLimitError(
    ArmIortCatalogue_t* discovery,
    uint32_t segment,
    oserr_t expected)
{
    uint64_t limit = 0x9876543210ULL;

    assert(ArmIortGetPciDirectLimit(discovery, segment, &limit) == expected);
    assert(limit == 0x9876543210ULL);
}

// Finds the catalogue node that starts at offset in the test table.
static const ArmIortNode_t*
__CatalogueNode(
    const ArmIortCatalogue_t* catalogue,
    uint32_t                  offset)
{
    for (uint32_t i = 0; i < ArmIortGetNodeCount(catalogue); i++) {
        if (ArmIortGetNode(catalogue, i)->Offset == offset) {
            return ArmIortGetNode(catalogue, i);
        }
    }
    assert(!"node not in the catalogue");
    return NULL;
}

// Builds an ITS group and a PCI root labelled revision 0 whose fixed part is
// fixed bytes long, with one mapping of every requester ID to the ITS group.
// The memory properties allow direct DMA.
static uint32_t
__Revision0Root(
    uint16_t fixed,
    uint8_t  limit)
{
    uint32_t its = __AddNode(0, 1, 24, 0);
    uint32_t root = __AddNode(2, 0, fixed, 1);

    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryProperties = 0x0300000000000001ULL;
    if (fixed >= 36) {
        g_table[root + 32] = limit;
    }
    *__Map(root, 0) = (ACPI_IORT_ID_MAPPING){0, 65535, 0, its, 0};
    return root;
}

// Checks the root at offset in a fresh catalogue: its address size kind, its
// DMA status, its limit, and what the direct DMA lookup answers.
static void
__CheckRootWidth(
    uint32_t                offset,
    enum ArmIortAddressSize size,
    oserr_t                 dmaStatus,
    uint64_t                expectedLimit)
{
    ArmIortCatalogue_t*  catalogue = __Catalogue();
    const ArmIortNode_t* node = __CatalogueNode(catalogue, offset);
    uint64_t             limit = 0;

    assert(node->AddressSize == size && node->DmaStatus == dmaStatus);
    if (dmaStatus == OS_EOK) {
        assert(node->AddressLimit == expectedLimit);
        assert(ArmIortGetPciDirectLimit(catalogue, 0, &limit) == OS_EOK && limit == expectedLimit);
    } else {
        __DirectLimitError(catalogue, 0, OS_ENOTSUPPORTED);
    }
    ArmIortDestroy(&catalogue);
}

// A PCI root labelled revision 0 is read by its layout. When its fixed part
// reaches offset 36 (mappings at 36, or no mappings and a node of 36 bytes or
// more) and bytes 33-35 are zero, the revision 1 address size byte at offset
// 32 is used. A true revision 0 node ends its fixed part at 32 and states no
// width, so DMA is allowed up to ARM_IORT_UNSTATED_LIMIT. A stated width of 0
// stays a firmware error in every revision.
static void
__UnstatedRootWidth(void)
{
    ArmIortCatalogue_t*  catalogue;
    const ArmIortNode_t* node;
    uint32_t             its, root, named;
    uint64_t             limit = 0;

    // True revision 0: 52 bytes, mappings at 32. No width, the widest limit.
    __Reset();
    root = __Revision0Root(32, 0);
    assert(__Node(root)->Length == 52 && __Node(root)->MappingOffset == 32);
    assert(ARM_IORT_UNSTATED_LIMIT == UINT64_MAX);
    __CheckRootWidth(root, ArmIortAddressSizeNotStated, OS_EOK, UINT64_MAX);

    // The laptop's shape: labelled 0, 56 bytes, mappings at 36, 40 bits.
    __Reset();
    root = __Revision0Root(36, 40);
    assert(__Node(root)->Length == 56 && __Node(root)->MappingOffset == 36);
    __CheckRootWidth(root, ArmIortAddressSizeStated, OS_EOK, 0xffffffffffULL);

    // Non-zero bytes after the width do not match revision 1, so the width is
    // not trusted and the root states none.
    for (uint32_t i = 33; i < 36; i++) {
        g_table[root + i] = 1;
        __CheckRootWidth(root, ArmIortAddressSizeNotStated, OS_EOK, UINT64_MAX);
        g_table[root + i] = 0;
    }

    // A width field that is present and 0 is refused.
    g_table[root + 32] = 0;
    __CheckRootWidth(root, ArmIortAddressSizeStated, OS_ENOTSUPPORTED, 0);

    // Without mappings, the node length bounds the fixed part.
    __Reset();
    root = __AddNode(2, 0, 36, 0);
    ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryProperties = 0x0300000000000001ULL;
    g_table[root + 32] = 48;
    __CheckRootWidth(root, ArmIortAddressSizeStated, OS_EOK, 0xffffffffffffULL);
    __Reset();
    root = __AddNode(2, 0, 32, 0);
    ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryProperties = 0x0300000000000001ULL;
    __CheckRootWidth(root, ArmIortAddressSizeNotStated, OS_EOK, UINT64_MAX);

    // Mappings that start inside the four bytes leave no room for the field.
    __Reset();
    root = __Revision0Root(36, 40);
    __Node(root)->MappingOffset = 34;
    memmove(g_table + root + 34, g_table + root + 36, 20);
    __Node(root)->Length = 54;
    g_length -= 2;
    __CheckRootWidth(root, ArmIortAddressSizeNotStated, OS_EOK, UINT64_MAX);

    // A root of revision 1 or 3 always reads the field, whatever follows it.
    // Revision 3 keeps PASID capabilities in bytes 33 and 34.
    __Reset();
    its = __AddNode(0, 1, 24, 0);
    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    root = __AddNode(2, 1, 36, 1);
    ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryProperties = 0x0300000000000001ULL;
    ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryAddressLimit = 12;
    ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->PasidCapabilities = 0x1f;
    *__Map(root, 0) = (ACPI_IORT_ID_MAPPING){0, 65535, 0, its, 0};

    // The same root at revision 1 and 3 reads the field: 12 bits is stated,
    // 0 bits is refused.
    for (uint8_t revision = 1; revision <= 3; revision += 2) {
        __Node(root)->Revision = revision;
        catalogue = __Catalogue();
        node = __CatalogueNode(catalogue, root);
        assert(node->DmaStatus == OS_EOK && node->AddressSize == ArmIortAddressSizeStated);
        assert(node->AddressLimit == 0xfff);
        assert(ArmIortGetPciDirectLimit(catalogue, 0, &limit) == OS_EOK && limit == 0xfff);
        ArmIortDestroy(&catalogue);

        ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryAddressLimit = 0;
        catalogue = __Catalogue();
        node = __CatalogueNode(catalogue, root);
        assert(node->DmaStatus == OS_ENOTSUPPORTED && node->AddressSize == ArmIortAddressSizeStated);
        __DirectLimitError(catalogue, 0, OS_ENOTSUPPORTED);
        ArmIortDestroy(&catalogue);
        ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryAddressLimit = 12;
    }

    // Named components state their width in every revision, and 0 bits stays
    // unsupported even at node revision 0.
    __Reset();
    its = __AddNode(0, 1, 24, 0);
    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    named = __Named(its, 1);
    __Node(named)->Revision = 0;
    ((ACPI_IORT_NAMED_COMPONENT*)__Body(named))->MemoryAddressLimit = 0;
    catalogue = __Catalogue();
    node = __CatalogueNode(catalogue, named);
    assert(node->DmaStatus == OS_ENOTSUPPORTED && node->AddressSize == ArmIortAddressSizeStated);
    ArmIortDestroy(&catalogue);
}

// The IORT of the Snapdragon X2 Elite laptop, rebuilt from its description:
// eight PCI roots on segments 0-7 labelled revision 0 but laid out as
// revision 1 (56 bytes, mappings at 36, a 40-bit address size), coherent
// (CCA 1) with memory flags 1 (CPM set, DACS clear), all sending requester
// IDs to one SMMUv3 as stream IDs segment << 16. The SMMUv3 is labelled
// revision 0 too, with its mapping at 68, and sends its own IDs to an ITS
// group and uses extended SPIs for its wired lines. Every root gets a usable
// translated route with a 40-bit limit. Direct DMA stays refused, because the
// routes reach an SMMU and DACS is clear.
static void
__LaptopShape(void)
{
    ArmIortCatalogue_t*  catalogue;
    ArmSMMUDiscovery_t*  discovery;
    ArmSMMUDeviceRoute_t route;
    const ArmIortNode_t* node;
    uint32_t             its, unit, roots[8];
    ACPI_IORT_SMMU_V3*   smmu;

    __Reset();
    its = __AddNode(0, 1, 24, 0);
    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    unit = __V3(1);
    smmu = __Body(unit);
    smmu->BaseAddress = 0x15480000;
    smmu->Flags = 1;
    smmu->Model = 0;
    smmu->EventGsiv = 4100;
    smmu->GerrGsiv = 4096;
    smmu->SyncGsiv = 4098;
    smmu->PriGsiv = 0;
    *__Map(unit, 0) = (ACPI_IORT_ID_MAPPING){0, 0x7ffff, 0, its, 0};
    __Node(unit)->Revision = 0;
    assert(__Node(unit)->MappingOffset == 68);
    for (uint32_t segment = 0; segment < 8; segment++) {
        ACPI_IORT_ROOT_COMPLEX* root;

        roots[segment] = __AddNode(2, 0, 36, 1);
        assert(__Node(roots[segment])->Length == 56 && __Node(roots[segment])->MappingOffset == 36);
        g_table[roots[segment] + 32] = 40;
        root = __Body(roots[segment]);
        root->PciSegmentNumber = segment;
        root->MemoryProperties = 0x0100000000000001ULL;
        *__Map(roots[segment], 0) = (ACPI_IORT_ID_MAPPING){0, 0xffff, segment << 16, unit, 0};
    }

    catalogue = __Catalogue();
    for (uint32_t segment = 0; segment < 8; segment++) {
        node = __CatalogueNode(catalogue, roots[segment]);
        assert(node->DmaStatus == OS_EOK && node->AddressSize == ArmIortAddressSizeStated);
        assert(node->AddressLimit == 0xffffffffffULL && node->Segment == segment);
        __DirectLimitError(catalogue, segment, OS_ENOTSUPPORTED);
    }
    ArmIortDestroy(&catalogue);

    discovery = __Discover();
    assert(ArmSMMUGetUnitCount(discovery) == 1);
    for (uint32_t segment = 0; segment < 8; segment++) {
        assert(ArmSMMUResolvePci(discovery, segment, 0x0100, &route) == OS_EOK);
        assert(route.RequesterCount == 1 && route.Requesters[0] == ((segment << 16) | 0x0100));
        assert(route.AddressLimit == 0xffffffffffULL && route.CachePolicy == SHMDeviceCacheCoherent);
    }
    ArmSMMUDiscoveryDestroy(&discovery);
}

static void
__DirectSegments(void)
{
    ArmIortCatalogue_t* discovery;
    uint64_t limit;
    uint32_t root, unit;

    for (uint32_t maps = 0; maps <= 2; maps++) {
        __Reset();
        root = __DirectRoot(maps);
        ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryAddressLimit = 40;
        // An unrelated translated segment does not change this root's policy.
        unit = __V3(0);
        __Root(unit, 1, 0, 65535, 0);
        discovery = __Catalogue();
        memset(g_table, 0xa5, g_length);
        assert(ArmIortGetPciDirectLimit(discovery, 0, &limit) == OS_EOK);
        assert(limit == 0xffffffffffULL);
        __DirectLimitError(discovery, 1, OS_ENOTSUPPORTED);
        __DirectLimitError(discovery, 2, OS_ENOTSUPPORTED);
        __DirectLimitError(NULL, 0, OS_EINVALPARAMS);
        assert(ArmIortGetPciDirectLimit(discovery, 0, NULL) == OS_EINVALPARAMS);
        ArmIortDestroy(&discovery);
    }

    __Reset();
    __DirectRoot(1);
    discovery = __Catalogue();
    assert(ArmIortGetPciDirectLimit(discovery, 0, &limit) == OS_EOK && limit == UINT64_MAX);
    // The existing translated lookup still reports no translated route.
    {
        ArmSMMUDiscovery_t* dma = NULL;

        assert(ArmSMMUDiscoverIort(discovery, &dma) == OS_EOK);
        __LookupError(dma, 0, 0, OS_ENOENT);
        ArmSMMUDiscoveryDestroy(&dma);
    }
    ArmIortDestroy(&discovery);

    __Reset();
    root = __DirectRoot(1);
    // SINGLE_MAPPING covers every RID and ignores both input fields.
    __Map(root, 0)->Flags = 1;
    __Map(root, 0)->InputBase = UINT32_MAX;
    __Map(root, 0)->IdCount = UINT32_MAX;
    discovery = __Catalogue();
    assert(ArmIortGetPciDirectLimit(discovery, 0, &limit) == OS_EOK && limit == UINT64_MAX);
    ArmIortDestroy(&discovery);

    // Every coherency bit is required even when the root has no output map.
    for (uint32_t maps = 0; maps <= 1; maps++) {
        const uint64_t properties[] = {
            0x0300000000000000ULL, 0x0200000000000001ULL, 0x0100000000000001ULL
        };

        for (size_t i = 0; i < SIZEOF_ARRAY(properties); i++) {
            __Reset();
            root = __DirectRoot(maps);
            ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryProperties = properties[i];
            discovery = __Catalogue();
            __DirectLimitError(discovery, 0, OS_ENOTSUPPORTED);
            ArmIortDestroy(&discovery);
        }
        __Reset();
        root = __DirectRoot(maps);
        ((ACPI_IORT_ROOT_COMPLEX*)__Body(root))->MemoryAddressLimit = 0;
        discovery = __Catalogue();
        __DirectLimitError(discovery, 0, OS_ENOTSUPPORTED);
        ArmIortDestroy(&discovery);
    }

    __Reset();
    __DirectRoot(0);
    __DirectRoot(0);
    discovery = __Catalogue();
    __DirectLimitError(discovery, 0, OS_ENOTSUPPORTED);
    ArmIortDestroy(&discovery);

    __Reset();
    root = __DirectRoot(2);
    __Map(root, 1)->IdCount--;
    discovery = __Catalogue();
    __DirectLimitError(discovery, 0, OS_ENOTSUPPORTED);
    ArmIortDestroy(&discovery);
    __Map(root, 1)->IdCount += 2;
    __Reject(OS_EINVALPARAMS);

    __Reset();
    root = __DirectRoot(1);
    __Map(root, 0)->InputBase = 1;
    __Reject(OS_EINVALPARAMS);

    __Reset();
    root = __DirectRoot(2);
    unit = __V3(0);
    __Map(root, 1)->OutputReference = unit;
    discovery = __Catalogue();
    __DirectLimitError(discovery, 0, OS_ENOTSUPPORTED);
    ArmIortDestroy(&discovery);
    ((ACPI_IORT_SMMU_V3*)__Body(unit))->Model = 0xff;
    discovery = __Catalogue();
    __DirectLimitError(discovery, 0, OS_ENOTSUPPORTED);
    ArmIortDestroy(&discovery);

    __Reset();
    root = __DirectRoot(1);
    __Map(root, 0)->OutputReference = __AddNode(0xff, 0, 16, 0);
    __Reject(OS_ENOTSUPPORTED);
}

#include "iort_msi_test.inc"

// Wired SMMU interrupts must be SPIs: classic (32..1019) or extended
// (4096..5119). A unit with any other interrupt ID is kept, but routes through
// it are unusable.
static void
__WiredInterruptRange(void)
{
    const uint32_t       lines[] = {32, 1019, 4096, 4101, 5119, 31, 1020, 1023, 2000, 4095, 5120, 8192};
    const size_t         accepted = 5;
    ArmSMMUDiscovery_t*  discovery;
    ArmSMMUDescription_t description;
    ArmSMMUDeviceRoute_t route;
    uint32_t             unit;

    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        __Reset();
        unit = __V3(0);
        ((ACPI_IORT_SMMU_V3*)__Body(unit))->EventGsiv = lines[i];
        __Root(unit, 0, 0, 65535, 0);
        discovery = __Discover();
        if (i < accepted) {
            assert(ArmSMMUResolvePci(discovery, 0, 0, &route) == OS_EOK);
            assert(ArmSMMUGetUnitDescription(discovery, 0, &description) == OS_EOK);
            assert(description.V3.EventQueue.Line == lines[i]);
        } else {
            __LookupError(discovery, 0, 0, OS_ENOTSUPPORTED);
        }
        ArmSMMUDiscoveryDestroy(&discovery);
    }
}

// Checks one path that AcpiPathNormalize must accept, and its padded form.
static void
__PathAccepted(
    const char* path,
    const char* padded)
{
    char output[ACPI_PATH_NORMALIZED_MAX];

    memset(output, 0x5a, sizeof(output));
    assert(AcpiPathNormalize(path, strlen(path) + 1, output, sizeof(output)) == OS_EOK);
    assert(!strcmp(output, padded));
    // The padded form must fit exactly, NUL included.
    assert(AcpiPathNormalize(path, strlen(path) + 1, output, strlen(padded) + 1) == OS_EOK);
    assert(AcpiPathNormalize(path, strlen(path) + 1, output, strlen(padded)) == OS_EBUFFER);
}

// Firmware tables leave out the '_' padding of short names, ACPICA keeps it
// (docs/acpi-device-bus-design.md, D28).
static void
__AcpiPaths(void)
{
    const char* refused[] = {"", "_SB", "\\", "\\_SB.", "\\_SB..DEV0", "\\.DEV0", "\\_sb.DEV0",
                             "\\1ABC", "\\ABCDE", "\\^ABC", "\\_SB.DE-0", "\\_SB/DEV0"};
    char        output[ACPI_PATH_NORMALIZED_MAX];
    char        unterminated[4] = {'\\', 'A', 'B', 'C'};

    __PathAccepted("\\_SB.USB3", "\\_SB_.USB3");
    __PathAccepted("\\_SB_.USB3", "\\_SB_.USB3");
    __PathAccepted("\\_SB.PCI0.RP1", "\\_SB_.PCI0.RP1_");
    __PathAccepted("\\A", "\\A___");
    __PathAccepted("\\_SB.I2C1.MP0", "\\_SB_.I2C1.MP0_");
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        memset(output, 0x5a, sizeof(output));
        assert(AcpiPathNormalize(refused[i], strlen(refused[i]) + 1, output, sizeof(output)) == OS_EINVALPARAMS);
        assert((unsigned char)output[0] == 0x5a);
    }
    assert(AcpiPathNormalize(unterminated, sizeof(unterminated), output, sizeof(output)) == OS_EINVALPARAMS);
    assert(AcpiPathNormalize(NULL, 8, output, sizeof(output)) == OS_EINVALPARAMS);
    assert(AcpiPathNormalize("\\ABC", 5, NULL, sizeof(output)) == OS_EINVALPARAMS);
    assert(AcpiPathNormalize("\\ABC", 5, output, 0) == OS_EINVALPARAMS);
}

// The IORT spells a path without padding and the query with it, and the
// other way around. Both must find the same named component.
static void
__NamedPathSpelling(void)
{
    ArmSMMUDiscovery_t*  discovery;
    ArmSMMUDeviceRoute_t route;
    uint32_t             v3;

    __Reset();
    v3 = __V3(0);
    (void)__NamedPath(v3, 1, "\\_SB.USB3");
    (void)__Named(v3, 1);
    discovery = __Discover();
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.USB3", &route) == OS_EOK);
    assert(route.RequesterCount == 1);
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB.USB3", &route) == OS_EOK);
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB.DEV0", &route) == OS_EOK);
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.DEV0", &route) == OS_EOK);
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.USB", &route) == OS_ENOENT);
    assert(ArmSMMUResolveAcpiDevice(discovery, "\\_SB_.usb3", &route) == OS_EINVALPARAMS);
    ArmSMMUDiscoveryDestroy(&discovery);
    assert(discovery == NULL && g_allocations == 0);
}

// The answers FirmwareDmaQuery gives for a namespace path on AArch64
// (ArchIommuResolveAcpiDevice). The shared IORT catalogue is set up once per
// process, so this case runs last and its catalogue stays allocated.
static void
__FirmwareDmaQueryPaths(void)
{
    OSFirmwareDmaRoute_t route;
    uint32_t             its;
    uint32_t             v3;
    uint32_t             direct;

    __Reset();
    its = __AddNode(0, 1, 24, 0);
    ((ACPI_IORT_ITS_GROUP*)__Body(its))->ItsCount = 1;
    v3 = __V3(0);
    direct = __NamedPath(its, 1, "\\_SB.USB3");
    ((ACPI_IORT_NAMED_COMPONENT*)__Body(direct))->MemoryProperties = 1;
    (void)__NamedPath(v3, 1, "\\_SB.USB4");
    (void)__NamedPath(its, 1, "\\_SB_.UFS0");
    __Finish();
    assert(__InitIort() == OS_EOK);

    // Unpadded in the IORT, padded in the query: direct, with the node's
    // 40-bit limit and coherency.
    memset(&route, 0xa5, sizeof(route));
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", &route) == OS_EOK);
    assert(route.Status == OS_EOK && route.Flags == ACPI_PCI_DMA_DIRECT && route.Reserved == 0);
    assert(route.TableCoherent == 1 && route.AddressLimit == 0xffffffffffULL);

    // Padded in the IORT: found too. Its CCA is 0, so not coherent.
    assert(ArchIommuResolveAcpiDevice("\\_SB_.UFS0", &route) == OS_EOK);
    assert(route.Status == OS_EOK && route.Flags == ACPI_PCI_DMA_DIRECT && route.TableCoherent == 0);

    // Behind an SMMU: no route for named components.
    memset(&route, 0xa5, sizeof(route));
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB4", &route) == OS_EOK);
    assert(route.Status == OS_ENOTSUPPORTED && route.Flags == 0 && route.AddressLimit == 0);

    // Not in the IORT.
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB5", &route) == OS_EOK);
    assert(route.Status == OS_ENOENT && route.Flags == 0);
    assert(ArchIommuResolveAcpiDevice(NULL, &route) == OS_EINVALPARAMS);
    assert(ArchIommuResolveAcpiDevice("\\_SB_.USB3", NULL) == OS_EINVALPARAMS);
}

int
main(void)
{
    __MsiDirect();
    __MsiControllers();
    __MsiThroughSmmu();
    __MsiControlAndAmbiguity();
    __MsiDmaLimits();
    __CatalogueFailures();
    __SharedCatalogue();
    __DirectSegments();
    __MixedCatalogue();
    __NamedOnTwoUnits();
    __Boundaries();
    __UnsupportedRoutes();
    __Malformed();
    __LimitsAndRevisions();
    __LegacyLayouts();
    __UnstatedRootWidth();
    __LaptopShape();
    __AuxiliaryCoverage();
    __WiredInterruptRange();
    __FailureCleanup();
    __TruncationAndByteMutations();
    __AcpiPaths();
    __NamedPathSpelling();
    assert(g_allocations == 0);
    __FirmwareDmaQueryPaths();
    puts("Arm SMMU discovery: all cases passed");
    return 0;
}
