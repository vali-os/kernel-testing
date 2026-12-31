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
 * Host test of the DMA route of an ACPI bus device (stage B3 of
 * docs/acpi-device-bus-design.md): services/deviced/bus/acpi/dma.c and the
 * DescribeDma, PrepareDma and stage requests of bus/acpi/device.c. Every
 * combination of _CCA, _DMA and the kernel's FirmwareDmaQuery answer is
 * checked against the route, and that the kernel is not asked when an AML
 * rule already refuses the device. Built for AArch64 (_CCA required) and
 * x86 by acpi_bus_dma_test.py.
 */

#ifndef DMA_SOURCE
#define DMA_SOURCE "../../services/deviced/bus/acpi/dma.c"
#endif
#ifndef DEVICE_SOURCE
#define DEVICE_SOURCE "../../services/deviced/bus/acpi/device.c"
#endif
#include DMA_SOURCE
#include DEVICE_SOURCE

#include <os/syslog.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

/******************************************************************************
 * Fakes
 *****************************************************************************/

// The connections of a device (connections.c, stage N3) are checked by
// acpi_bus_test.py. The devices here have none.
oserr_t
AcpiConnectionsInitialize(struct AcpiBusDevice* device)
{
    device->RouteCount = 0;
    device->Routes = NULL;
    return OS_EOK;
}

oserr_t
AcpiConnectionsQuery(struct AcpiBusDevice* device, void* buffer, size_t length)
{
    (void)device;
    (void)buffer;
    (void)length;
    return OS_ENOTSUPPORTED;
}

oserr_t
AcpiConnectionsController(struct AcpiBusDevice* device, uuid_t principal, enum OSIOCtlRequest request,
                          void* buffer, size_t length)
{
    (void)device;
    (void)principal;
    (void)request;
    (void)buffer;
    (void)length;
    return OS_ENOTSUPPORTED;
}

// The evaluation of an object of a device (firmware/acpi/evaluate.h) is
// checked by acpi_bus_test.py. No driver here asks for one.
oserr_t
AcpiEvaluateCheckRequest(const char* path, const struct DeviceAcpiEvaluateRequest* request)
{
    (void)path;
    (void)request;
    return OS_ENOTSUPPORTED;
}

oserr_t
AcpiNamespaceEvaluate(void* device, const char* path, struct DeviceAcpiEvaluateRequest* call)
{
    (void)device;
    (void)path;
    (void)call;
    return OS_ENOTSUPPORTED;
}

// The register windows of a driver's manifest (stage N4): the drivers here
// declare none.
oserr_t
DmDeviceGetDriver(uuid_t deviceId, uint64_t principal, uuid_t* driverHandle)
{
    (void)deviceId;
    (void)principal;
    *driverHandle = 1;
    return OS_EOK;
}

oserr_t
DmDriverRegisterWindows(uuid_t driverHandle, struct DriverRegisterWindows* windows)
{
    (void)driverHandle;
    memset(windows, 0, sizeof(*windows));
    return OS_EOK;
}

oserr_t
DmIoDestroy(DeviceIo_t* spaces, size_t count)
{
    (void)spaces;
    (void)count;
    return OS_EOK;
}

static OSFirmwareDmaQuery_t g_lastQuery;
static OSFirmwareDmaRoute_t g_answer;
static oserr_t              g_queryStatus;
static unsigned int         g_queries;
static unsigned int         g_warnings;

oserr_t
FirmwareDmaQuery(const OSFirmwareDmaQuery_t* query, OSFirmwareDmaRoute_t* routeOut)
{
    g_queries++;
    g_lastQuery = *query;
    if (g_queryStatus != OS_EOK) {
        return g_queryStatus;
    }
    *routeOut = g_answer;
    return OS_EOK;
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_WARNING || level == OSSYSLOGLEVEL_ERROR) {
        g_warnings++;
    }
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    putchar('\n');
}

void usched_mtx_init(struct usched_mtx* mutex, int type) { (void)mutex; (void)type; }
void usched_mtx_lock(struct usched_mtx* mutex) { (void)mutex; }
void usched_mtx_unlock(struct usched_mtx* mutex) { (void)mutex; }

oserr_t
DmIoCreateMemory(DeviceIo_t* io, uint64_t base, uint64_t length)
{
    (void)io; (void)base; (void)length;
    return OS_ENOTSUPPORTED;
}

oserr_t
DeviceIoCreatePort(DeviceIo_t* io, uint16_t port, size_t length)
{
    (void)io; (void)port; (void)length;
    return OS_ENOTSUPPORTED;
}

oserr_t
AcpiInterruptQuery(struct AcpiBusDevice* device, void* buffer, size_t length)
{
    (void)device; (void)buffer; (void)length;
    return OS_ENOTSUPPORTED;
}

oserr_t
AcpiInterruptControl(struct AcpiBusDevice* device, uuid_t principal, void* buffer, size_t length)
{
    (void)device; (void)principal; (void)buffer; (void)length;
    return OS_ENOTSUPPORTED;
}

// The cleanup after a lost driver (__AcpiDriverLost) is checked by
// acpi_bus_test.py. No case here runs it.
void
AcpiInterruptsRelease(struct AcpiBusDevice* device)
{
    (void)device;
    CHECK(0);
}

// A stop takes the dependency lock for the controller field of its device.
static int g_dependencyLocked;
void DmDependencyLock(void) { CHECK(!g_dependencyLocked); g_dependencyLocked = 1; }
void DmDependencyUnlock(void) { CHECK(g_dependencyLocked); g_dependencyLocked = 0; }
void DmControllerEnd(struct DmDependencyConsumer* consumer) { (void)consumer; CHECK(0); }

/******************************************************************************
 * Cases
 *****************************************************************************/

#define LIMIT_40_BITS 0xFFFFFFFFFFULL

static struct AcpiNode
__Node(const char* path, enum AcpiNodeCoherency coherency)
{
    struct AcpiNode node;

    memset(&node, 0, sizeof(node));
    node.Role = AcpiNodePublished;
    node.Coherency = coherency;
    snprintf(node.Description.Path, sizeof(node.Description.Path), "%s", path);
    return node;
}

static void
__Answer(uint32_t status, uint32_t flags, uint32_t coherent, uint64_t limit)
{
    g_queryStatus = OS_EOK;
    g_answer = (OSFirmwareDmaRoute_t) { .Status = status, .Flags = flags, .TableCoherent = coherent,
                                        .AddressLimit = limit };
}

// Resolves a node and checks the route and whether the kernel was asked.
static struct AcpiBusDma
__Resolve(const struct AcpiNode* node, enum AcpiBusDmaRoute expected, int asked)
{
    struct AcpiBusDma dma;
    unsigned int      before = g_queries;

    memset(&dma, 0xa5, sizeof(dma));
    AcpiBusDmaResolve(node, &dma);
    if (dma.Route != expected || g_queries != before + (asked ? 1U : 0U)) {
        printf("%s: route %s (%u), expected %s, queries %u\n", node->Description.Path,
               AcpiBusDmaRouteName(dma.Route), dma.Route, AcpiBusDmaRouteName(expected), g_queries - before);
    }
    CHECK(dma.Route == expected);
    CHECK(g_queries == before + (asked ? 1U : 0U));
    return dma;
}

// The AML rules refuse before the kernel is asked.
static void
__TestAmlRules(void)
{
    struct AcpiNode   node = __Node("\\_SB_.USB3", AcpiCoherencyNonCoherent);
    struct AcpiBusDma dma;
    char              path[200];

    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 0, LIMIT_40_BITS);
    node.Role = AcpiNodeKernelManaged;
    __Resolve(&node, AcpiBusDmaKernelManaged, 0);
    node.Role = AcpiNodePublished;

    node.Coherency = AcpiCoherencyInvalid;
    __Resolve(&node, AcpiBusDmaBadCoherency, 0);

    node.Coherency = AcpiCoherencyNonCoherent;
    node.HasDmaObject = 1;
    __Resolve(&node, AcpiBusDmaRangesObject, 0);
    node.HasDmaObject = 0;

    // A path that does not fit the 128 bytes of the query.
    memset(path, 'A', sizeof(path));
    memcpy(path, "\\_SB_.", 6);
    path[sizeof(path) - 1] = '\0';
    node = __Node(path, AcpiCoherencyNonCoherent);
    __Resolve(&node, AcpiBusDmaPathTooLong, 0);
    // 128 characters leave no room for the NUL, 127 fit.
    path[OSFIRMWAREDMA_PATH_LENGTH] = '\0';
    node = __Node(path, AcpiCoherencyNonCoherent);
    __Resolve(&node, AcpiBusDmaPathTooLong, 0);
    path[OSFIRMWAREDMA_PATH_LENGTH - 1] = '\0';
    node = __Node(path, AcpiCoherencyNonCoherent);
    dma = __Resolve(&node, AcpiBusDmaDirect, 1);
    CHECK(!strcmp(g_lastQuery.Path, path));

    // A missing _CCA: no DMA on AArch64, the tables decide on x86.
    node = __Node("\\_SB_.COM0", AcpiCoherencyMissing);
#if defined(__aarch64__)
    __Resolve(&node, AcpiBusDmaNoCoherency, 0);
#else
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 1, UINT64_MAX);
    dma = __Resolve(&node, AcpiBusDmaDirect, 1);
    CHECK(dma.CachePolicy == DmDmaCacheCoherent && dma.AddressLimit == UINT64_MAX);
#endif
    (void)dma;
    puts("ACPI DMA: AML rules refuse before the kernel is asked passed");
}

// Every answer of the kernel.
static void
__TestKernelAnswers(void)
{
    struct AcpiNode   node = __Node("\\_SB_.USB3", AcpiCoherencyNonCoherent);
    struct AcpiBusDma dma;

    // The query names the device by its path.
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 0, LIMIT_40_BITS);
    dma = __Resolve(&node, AcpiBusDmaDirect, 1);
    CHECK(g_lastQuery.Kind == OSFIRMWAREDMA_ACPI_PATH && g_lastQuery.Segment == 0);
    CHECK(!strcmp(g_lastQuery.Path, "\\_SB_.USB3"));
    CHECK(dma.AddressLimit == LIMIT_40_BITS && dma.CachePolicy == DmDmaCacheNonCoherent && dma.Status == OS_EOK);

    g_queryStatus = OS_EPERMISSIONS;
    dma = __Resolve(&node, AcpiBusDmaQueryFailed, 1);
    CHECK(dma.Status == OS_EPERMISSIONS);

    __Answer(OS_ENOENT, 0, 0, 0);
    __Resolve(&node, AcpiBusDmaNotNamed, 1);

    __Answer(OS_ENOTSUPPORTED, 0, 0, 0);
    dma = __Resolve(&node, AcpiBusDmaRefused, 1);
    CHECK(dma.Status == OS_ENOTSUPPORTED);
    __Answer(9999, ACPI_PCI_DMA_DIRECT, 0, LIMIT_40_BITS);
    dma = __Resolve(&node, AcpiBusDmaRefused, 1);
    CHECK(dma.Status == OS_EUNKNOWN);

    __Answer(OS_EOK, ACPI_PCI_DMA_TRANSLATED, 0, LIMIT_40_BITS);
    dma = __Resolve(&node, AcpiBusDmaTranslated, 1);
    CHECK(dma.AddressLimit == LIMIT_40_BITS && dma.CachePolicy == DmDmaCacheNonCoherent && dma.Status == OS_EOK);
    __Answer(OS_EOK, ACPI_PCI_DMA_TRANSLATED, 1, LIMIT_40_BITS);
    dma = __Resolve(&node, AcpiBusDmaCoherencyConflict, 1);
    CHECK(dma.AddressLimit == 0);
    __Answer(OS_EOK, ACPI_PCI_DMA_TRANSLATED, 0, 0);
    __Resolve(&node, AcpiBusDmaBadAnswer, 1);
    __Answer(OS_EOK, ACPI_PCI_DMA_TRANSLATED, 2, LIMIT_40_BITS);
    __Resolve(&node, AcpiBusDmaBadAnswer, 1);

    // Answers that make no sense.
    __Answer(OS_EOK, 0, 0, LIMIT_40_BITS);
    __Resolve(&node, AcpiBusDmaBadAnswer, 1);
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT | ACPI_PCI_DMA_TRANSLATED, 0, LIMIT_40_BITS);
    __Resolve(&node, AcpiBusDmaBadAnswer, 1);
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT | 0x100, 0, LIMIT_40_BITS);
    __Resolve(&node, AcpiBusDmaBadAnswer, 1);
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 0, 0);
    __Resolve(&node, AcpiBusDmaBadAnswer, 1);
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 2, LIMIT_40_BITS);
    __Resolve(&node, AcpiBusDmaBadAnswer, 1);

    // _CCA and the tables must agree, both ways.
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 1, LIMIT_40_BITS);
    dma = __Resolve(&node, AcpiBusDmaCoherencyConflict, 1);
    CHECK(dma.AddressLimit == 0);
    node.Coherency = AcpiCoherencyCoherent;
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 0, LIMIT_40_BITS);
    __Resolve(&node, AcpiBusDmaCoherencyConflict, 1);
    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 1, UINT64_MAX);
    dma = __Resolve(&node, AcpiBusDmaDirect, 1);
    CHECK(dma.CachePolicy == DmDmaCacheCoherent && dma.AddressLimit == UINT64_MAX);
    puts("ACPI DMA: every answer of the kernel passed");
}

// The description the device manager registers, through the bus operations.
static void
__TestDescription(void)
{
    struct AcpiNode      node = __Node("\\_SB_.USB3", AcpiCoherencyNonCoherent);
    struct AcpiBusDevice device;
    uuid_t               deviceId = 41;
    DmDmaDescription_t   description;
    enum DeviceStage     stage;

    memset(&device, 0, sizeof(device));
    CHECK(AcpiBusDeviceInitialize(&device, &node, &deviceId) == OS_EOK);

    // A context that bus.c has not filled in has no DMA.
    CHECK(g_acpiDeviceOperations.DescribeDma(&device, &description) == OS_ENOTSUPPORTED);
    CHECK(g_acpiDeviceOperations.PrepareDma(&device, 500, &description) == OS_ENOTSUPPORTED);

    __Answer(OS_EOK, ACPI_PCI_DMA_DIRECT, 0, LIMIT_40_BITS);
    AcpiBusDmaResolve(&node, &device.Dma);
    memset(&description, 0xa5, sizeof(description));
    CHECK(g_acpiDeviceOperations.DescribeDma(&device, &description) == OS_EOK);
    // The device names itself as its DMA host, so it is a recovery group of
    // its own.
    CHECK(description.HostId == deviceId && description.RouteKind == DmDmaRouteKindDirect);
    CHECK(description.AddressLimit == LIMIT_40_BITS && description.CachePolicy == DmDmaCacheNonCoherent);
    CHECK(description.Map.Count == 1 && description.Map.Ranges[0].DeviceBase == 0);
    CHECK(description.Map.Ranges[0].PhysicalBase == 0 && description.Map.Ranges[0].Length == LIMIT_40_BITS + 1);
    CHECK(description.Segment == 0 && description.RequesterId == 0 && description.RootWindowCount == 0);
    memset(&description, 0xa5, sizeof(description));
    CHECK(g_acpiDeviceOperations.PrepareDma(&device, 500, &description) == OS_EOK);
    CHECK(description.Map.Ranges[0].Length == LIMIT_40_BITS + 1 && description.HostId == deviceId);

    // The whole 64-bit range leaves out the last byte.
    device.Dma.AddressLimit = UINT64_MAX;
    CHECK(g_acpiDeviceOperations.DescribeDma(&device, &description) == OS_EOK);
    CHECK(description.Map.Ranges[0].Length == UINT64_MAX);

    // Translated route: DmDmaRouteKindTranslated / DmDmaRequesterAcpi, no ranges.
    __Answer(OS_EOK, ACPI_PCI_DMA_TRANSLATED, 0, LIMIT_40_BITS);
    AcpiBusDmaResolve(&node, &device.Dma);
    memset(&description, 0xa5, sizeof(description));
    CHECK(g_acpiDeviceOperations.DescribeDma(&device, &description) == OS_EOK);
    CHECK(description.HostId == deviceId && description.RouteKind == DmDmaRouteKindTranslated);
    CHECK(description.RequesterKind == DmDmaRequesterAcpi);
    CHECK(description.AddressLimit == LIMIT_40_BITS && description.CachePolicy == DmDmaCacheNonCoherent);
    CHECK(description.Map.Count == 0 && description.Segment == 0 && description.RequesterId == 0);
    CHECK(description.RootWindowCount == 0 && description.OtherMemberCount == 0);
    CHECK(!strcmp(description.AcpiPath, "\\_SB_.USB3"));
    CHECK(AcpiBusDmaDescribe(&device.Dma, deviceId, "NO_ROOT", &description) == OS_EINVALPARAMS);
    CHECK(AcpiBusDmaDescribe(&device.Dma, deviceId, NULL, &description) == OS_EINVALPARAMS);

    // No route: nothing is described.
    device.Dma.Route = AcpiBusDmaNotNamed;
    CHECK(g_acpiDeviceOperations.DescribeDma(&device, &description) == OS_ENOTSUPPORTED);

    // The stage requests are checked and answered without hardware work.
    for (stage = DevicePrepare; stage <= DeviceStop; stage++) {
        CHECK(g_acpiDeviceOperations.Control(&device, 500, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage,
                                             sizeof(stage)) == OS_EOK);
    }
    stage = (enum DeviceStage)42;
    CHECK(g_acpiDeviceOperations.Control(&device, 500, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage,
                                         sizeof(stage)) == OS_EINVALPARAMS);
    CHECK(g_acpiDeviceOperations.Control(&device, 500, OSIOCTLREQUEST_DEVICE_SET_STAGE, &stage, 1) ==
          OS_EINVALPARAMS);
    CHECK(g_acpiDeviceOperations.Control(&device, 500, OSIOCTLREQUEST_DEVICE_SET_STAGE, NULL,
                                         sizeof(stage)) == OS_EINVALPARAMS);
    CHECK(g_acpiDeviceOperations.Control(&device, 500, OSIOCTLREQUEST_CLOCK_RATE, &stage, sizeof(stage)) ==
          OS_ENOTSUPPORTED);
    puts("ACPI DMA: description and stage requests passed");
}

int
main(void)
{
    __TestAmlRules();
    __TestKernelAnswers();
    __TestDescription();
    return 0;
}
