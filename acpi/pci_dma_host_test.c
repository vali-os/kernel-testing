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
 *
 */

// Verify root-policy loading and the common ACPI ECAM DMA callback.
// Any configuration-space access during a DMA query is a test failure.
#ifndef PCI_DMA_HOST_SOURCE
#define PCI_DMA_HOST_SOURCE "../../services/deviced/bus/pci/dma.c"
#endif
#include PCI_DMA_HOST_SOURCE
#include "../../services/deviced/bus/pci/hosts/ecam.c"
// legacy.c locks its configuration ports with a statically initialized
// mutex. The host's threads.h has no MUTEX_INIT. A zeroed mutex is an
// unlocked plain one there, and this test never takes it.
#include <threads.h>
#ifndef MUTEX_INIT
#define MUTEX_INIT(type) { 0 }
#endif
#ifndef PCI_LEGACY_DMA_SOURCE
#define PCI_LEGACY_DMA_SOURCE "../../services/deviced/bus/pci/hosts/legacy.c"
#endif
#include PCI_LEGACY_DMA_SOURCE
#ifndef PCI_ROOT_LOAD_SOURCE
#define PCI_ROOT_LOAD_SOURCE "../../services/deviced/bus/pci/host-windows.c"
#endif
#include PCI_ROOT_LOAD_SOURCE
// The PCI code asks the PciAcpiQuery fake below (bus/pci/acpi-query.h).
#include <startup.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>

static oserr_t g_status;
static struct PciAddressWindow g_window = {.Space = PciAddressMemory32, .Length = 4096};
// The windows that the query answers after the first one.
static struct PciAddressWindow g_moreWindows[3];
static unsigned g_queries;
static char g_lastLog[512];

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    (void)level;
    va_start(arguments, format);
    vsnprintf(g_lastLog, sizeof(g_lastLog), format, arguments);
    va_end(arguments);
}

const struct PciHostIdentification*
PciHostGetIdentification(const PciHost_t* host)
{
    return &host->Identification;
}

oserr_t
PciAcpiQuery(const struct AcpiPciQuery* query, union AcpiPciResult* result)
{
    assert(query->Type == AcpiPciQueryWindow && query->RootId == 7 && query->Index < SIZEOF_ARRAY(g_moreWindows) + 1);
    g_queries++;
    if (g_status != OS_EOK) return g_status;
    result->Window = query->Index == 0 ? g_window : g_moreWindows[query->Index - 1];
    return OS_EOK;
}

size_t
DeviceIoRead(DeviceIo_t* io, size_t offset, size_t width)
{
    assert(false && "DMA policy query read a device register");
    return 0;
}

oserr_t
DeviceIoWrite(DeviceIo_t* io, size_t offset, size_t value, size_t width)
{
    assert(false && "DMA policy query wrote a device register");
    return OS_EUNKNOWN;
}

oserr_t
FdtResolvePciInterrupt(const struct FdtPciHost* host, unsigned int bus, unsigned int slot,
                       unsigned int function, unsigned int pin, int* line, unsigned int* flags)
{
    assert(false && "DMA policy query resolved an interrupt");
    return OS_EUNKNOWN;
}

static void
__Failure(PciHost_t* host, oserr_t expected)
{
    struct PciDmaDescription result, before;

    memset(&result, 0xa5, sizeof(result));
    before = result;
    assert(PciHostGetAcpiDma(host, &result) == expected);
    assert(!memcmp(&result, &before, sizeof(result)));
}

static void
__LoadRoot(void)
{
    struct AcpiPciRoot root = {.Id = 7, .WindowCount = 1, .DmaStatus = OS_ENOTSUPPORTED};
    PciHost_t host = {.AcpiRootId = 99, .AcpiDmaStatus = OS_EUNKNOWN};
    PciHost_t before = host;

    g_status = OS_EOOM;
    assert(PciHostLoadAcpiRoot(&host, &root) == OS_EOOM);
    assert(!memcmp(&host, &before, sizeof(host)));
    g_status = OS_EOK;
    g_window.Length = 0;
    assert(PciHostLoadAcpiRoot(&host, &root) == OS_EINVALPARAMS);
    assert(!memcmp(&host, &before, sizeof(host)));
    g_window.Length = 4096;
    assert(PciHostLoadAcpiRoot(&host, &root) == OS_EOK);
    assert(host.AcpiRootId == 7 && host.AcpiDmaStatus == OS_ENOTSUPPORTED);
    assert(host.Resources.Count == 1 && host.Resources.Windows[0].Length == 4096);
    // Nothing was left out, so missing BARs may get new addresses.
    assert(host.Resources.Policy == PciHostWindowsKeepAndFill && host.Resources.LeftOutCount == 0);
    __Failure(&host, OS_ENOTSUPPORTED);
    free(host.Resources.Windows);
}

// The query answers windows and then the ranges that were left out. The host
// keeps them apart, and the DMA description gets both without deviced's marks,
// which the kernel refuses.
static void
__LeftOutRanges(void)
{
    struct AcpiPciRoot root = {.Id = 7, .WindowCount = 4, .DmaStatus = OS_EOK,
        .Dma = {.AddressLimit = 0xffffffffffULL, .CachePolicy = SHMDeviceCacheCoherent, .Flags = ACPI_PCI_DMA_TRANSLATED}};
    PciHost_t                host = {.Identification = {.HostId = 42}};
    PciHost_t                before;
    struct PciDmaDescription result;

    g_window = (struct PciAddressWindow) {.Space = PciAddressMemory32,
        .Attributes = PCI_WINDOW_KEEP_ONLY | PCI_WINDOW_PREFETCHABLE, .BusBase = 0x80000000, .PhysicalBase = 0x80000000,
        .Length = 0x100000};
    g_moreWindows[0] = (struct PciAddressWindow) {.Space = PciAddressMemory32, .Attributes = PCI_WINDOW_LEFT_OUT,
        .BusBase = 0x90000000, .PhysicalBase = 0x90000000, .Length = 0x200000};
    g_moreWindows[1] = (struct PciAddressWindow) {.Space = PciAddressIo,
        .Attributes = PCI_WINDOW_LEFT_OUT | PCI_WINDOW_RANGE_UNKNOWN, .Length = UINT64_MAX};
    g_moreWindows[2] = (struct PciAddressWindow) {.Space = PciAddressMemory64, .Attributes = PCI_WINDOW_LEFT_OUT,
        .BusBase = 0x4000000000ULL, .PhysicalBase = 0x4000000000ULL, .Length = 0x1000};
    assert(PciHostLoadAcpiRoot(&host, &root) == OS_EOK);
    assert(host.Resources.Policy == PciHostWindowsFixed);
    assert(host.Resources.Count == 1 && host.Resources.Windows[0].BusBase == 0x80000000);
    assert(host.Resources.LeftOutCount == 3 && host.Resources.LeftOut[0].BusBase == 0x90000000);

    assert(PciHostGetAcpiDma(&host, &result) == OS_EOK && result.RootWindowCount == 3);
    assert(result.RootWindows[0].BusBase == 0x80000000 && result.RootWindows[0].Attributes == PCI_WINDOW_PREFETCHABLE);
    assert(result.RootWindows[1].BusBase == 0x90000000 && result.RootWindows[1].Length == 0x200000);
    assert(result.RootWindows[1].Attributes == 0 && result.RootWindows[2].BusBase == 0x4000000000ULL);

    // An unknown memory range refuses translated DMA. The root still counts as
    // translated, so the scan prepares its functions. Direct DMA goes on.
    host.Resources.LeftOut[2].Attributes |= PCI_WINDOW_RANGE_UNKNOWN;
    __Failure(&host, OS_ENOTSUPPORTED);
    assert(strstr(g_lastLog, "unknown range, translated DMA is refused") != NULL);
    assert(PciHostIsTranslated(&host));
    host.AcpiDma.Flags = ACPI_PCI_DMA_DIRECT;
    assert(PciHostGetAcpiDma(&host, &result) == OS_EOK && result.RootWindowCount == 0);
    free(host.Resources.Windows);

    // A window after a left out range is not what the query promises.
    memset(&host, 0, sizeof(host));
    before = host;
    g_moreWindows[1].Attributes = 0;
    g_moreWindows[1].Length = 0x1000;
    assert(PciHostLoadAcpiRoot(&host, &root) == OS_EINVALPARAMS);
    assert(!memcmp(&host, &before, sizeof(host)));
    g_window = (struct PciAddressWindow) {.Space = PciAddressMemory32, .Length = 4096};
}

// The memory windows of a translated root, as the namespace reported them,
// reach the description in order. Port I/O windows are left out. A root with
// more memory windows than a description holds gets no translated DMA.
static void
__RootWindows(PciHost_t* host)
{
    struct PciAddressWindow  windows[DM_DMA_MAX_ROOT_WINDOWS + 2];
    struct PciAddressWindow* saved = host->Resources.Windows;
    size_t                   savedCount = host->Resources.Count;
    struct PciDmaDescription result;

    windows[0] = (struct PciAddressWindow) {.Space = PciAddressIo, .PhysicalBase = 0x3eff0000, .Length = 0x10000};
    windows[1] = (struct PciAddressWindow) {.Space = PciAddressMemory32, .BusBase = 0x10000000,
        .PhysicalBase = 0x10000000, .Length = 0x2eff0000};
    windows[2] = (struct PciAddressWindow) {.Space = PciAddressMemory64, .Attributes = PCI_WINDOW_PREFETCHABLE,
        .BusBase = 0x8000000000ULL, .PhysicalBase = 0x8000000000ULL, .Length = 0x8000000000ULL};
    host->Resources.Windows = windows;
    host->Resources.Count = 3;
    memset(&result, 0xa5, sizeof(result));
    assert(PciHostGetAcpiDma(host, &result) == OS_EOK);
    assert(result.RootWindowCount == 2);
    assert(!memcmp(&result.RootWindows[0], &windows[1], 2 * sizeof(struct PciAddressWindow)));

    // A root without memory windows passes an empty list.
    host->Resources.Count = 1;
    assert(PciHostGetAcpiDma(host, &result) == OS_EOK && result.RootWindowCount == 0);

    // DM_DMA_MAX_ROOT_WINDOWS memory windows fit. One more is refused, and the
    // port I/O window does not count.
    for (unsigned int i = 1; i < DM_DMA_MAX_ROOT_WINDOWS + 2; i++) {
        windows[i] = windows[1];
        windows[i].BusBase += i * 0x100000ULL;
    }
    host->Resources.Count = DM_DMA_MAX_ROOT_WINDOWS + 1;
    assert(PciHostGetAcpiDma(host, &result) == OS_EOK && result.RootWindowCount == DM_DMA_MAX_ROOT_WINDOWS);
    assert(!memcmp(&result.RootWindows[0], &windows[1], DM_DMA_MAX_ROOT_WINDOWS * sizeof(struct PciAddressWindow)));
    host->Resources.Count = DM_DMA_MAX_ROOT_WINDOWS + 2;
    __Failure(host, OS_ENOTSUPPORTED);
    assert(strstr(g_lastLog, "memory windows, translated DMA is refused") != NULL);

    // A direct root carries no windows.
    host->Resources.Count = 3;
    host->AcpiDma.Flags = ACPI_PCI_DMA_DIRECT;
    assert(PciHostGetAcpiDma(host, &result) == OS_EOK && result.RootWindowCount == 0);
    host->AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED;
    host->Resources.Windows = saved;
    host->Resources.Count = savedCount;
}

// The DMA rules of a root are read once at boot. A stored failure can never
// turn into another answer, so none of them may reach a caller as an error that
// asks for a retry. The warning still names the stored status.
static void
__StoredFailureIsFinal(PciHost_t* host)
{
    const oserr_t retried[] = {OS_EOOM, OS_EBUSY, OS_EUNKNOWN};
    const oserr_t permanent[] = {OS_ENOENT, OS_ENOTSUPPORTED, OS_EINVALPARAMS};
    DmStartupResult_t startup;
    char text[64];

    for (size_t i = 0; i < SIZEOF_ARRAY(retried); i++) {
        // Startup would try again for each of these.
        __DmStartupFromStatus(retried[i], &startup);
        assert(startup.Outcome == DmStartupRetry);

        host->AcpiDmaStatus = retried[i];
        __Failure(host, OS_ENOTSUPPORTED);
        snprintf(text, sizeof(text), "DMA policy unavailable (%u)", retried[i]);
        assert(strstr(g_lastLog, text) != NULL);
    }
    for (size_t i = 0; i < SIZEOF_ARRAY(permanent); i++) {
        host->AcpiDmaStatus = permanent[i];
        __Failure(host, OS_ENOTSUPPORTED);
        snprintf(text, sizeof(text), "DMA policy unavailable (%u)", permanent[i]);
        assert(strstr(g_lastLog, text) != NULL);
    }
    __DmStartupFromStatus(OS_ENOTSUPPORTED, &startup);
    assert(startup.Outcome == DmStartupFailed);
}

int
main(void)
{
    PciHost_t host = {.Identification = {.HostId = 42, .Segment = 3}};
    struct AcpiPciRoot root = {.Id = 7, .DmaStatus = OS_EOK,
        .Dma = {.AddressLimit = 0xffffffff, .CachePolicy = SHMDeviceCacheCoherent,
                .Flags = ACPI_PCI_DMA_DIRECT}};
    struct PciDmaDescription result;
    const uint64_t limits[] = {0, 0xffffffff, 0xffffffffffULL, UINT64_MAX - 1, UINT64_MAX};

    __LoadRoot();
    __LeftOutRanges();
    g_queries = 0;
    assert(PciHostLoadAcpiRoot(&host, &root) == OS_EOK);
    assert(host.AcpiRootId == 7 && host.AcpiDmaStatus == OS_EOK);
    assert(!memcmp(&host.AcpiDma, &root.Dma, sizeof(root.Dma)));
    memset(&root, 0, sizeof(root));
    // The source snapshot may go away after loading. DMA must use the host copy.
    assert(PciHostGetAcpiDma(&host, &result) == OS_EOK);
    assert(result.Map.Ranges[0].Length == 0x100000000ULL);
    for (size_t i = 0; i < SIZEOF_ARRAY(limits); i++) {
        host.AcpiDma.AddressLimit = limits[i];
        memset(&result, 0xa5, sizeof(result));
        assert(PciHostGetAcpiDma(&host, &result) == OS_EOK);
        assert(result.Map.Count == 1 && result.CachePolicy == DmDmaCacheCoherent);
        assert(result.RouteKind == DmDmaRouteKindDirect && result.AddressLimit == 0);
        assert(result.Host.HostId == 0);
        assert(result.Map.Ranges[0].DeviceBase == 0 && result.Map.Ranges[0].PhysicalBase == 0);
        assert(result.Map.Ranges[0].Length == (limits[i] == UINT64_MAX ? UINT64_MAX : limits[i] + 1));
    }
    host.Operations = &g_pciAcpiEcamOperations;
    assert(host.Operations->GetDmaDescription == PciHostGetAcpiDma);
    assert(PciHostGetDmaDescription(&host, &result) == OS_EOK);
    assert(result.Host.HostId == 42 && result.Host.Segment == 3);
    host.Operations = &g_pciDtEcamOperations;
    assert(PciHostGetDmaDescription(&host, &result) == OS_ENOTSUPPORTED);

    __StoredFailureIsFinal(&host);
    host.AcpiDmaStatus = UINT32_MAX;
    __Failure(&host, OS_EINVALPARAMS);
    host.AcpiDmaStatus = OS_EOK;
    host.AcpiDma.Flags = ACPI_PCI_DMA_DIRECT | 4;
    __Failure(&host, OS_EINVALPARAMS);
    host.AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED | 4;
    __Failure(&host, OS_EINVALPARAMS);
    host.AcpiDma.Flags = ACPI_PCI_DMA_DIRECT | ACPI_PCI_DMA_TRANSLATED;
    __Failure(&host, OS_EINVALPARAMS);
    assert(strstr(g_lastLog, "unknown DMA flags") != NULL);
    // A translated root has no ranges. The kernel picks the device addresses
    // inside each domain, so only the root's address limit is reported.
    host.AcpiDma.Flags = ACPI_PCI_DMA_TRANSLATED;
    for (size_t i = 0; i < SIZEOF_ARRAY(limits); i++) {
        host.AcpiDma.AddressLimit = limits[i];
        memset(&result, 0xa5, sizeof(result));
        assert(PciHostGetAcpiDma(&host, &result) == OS_EOK);
        assert(result.RouteKind == DmDmaRouteKindTranslated && result.AddressLimit == limits[i]);
        assert(result.Map.Count == 0 && result.CachePolicy == DmDmaCacheCoherent);
        assert(result.Host.HostId == 0);
        // This root reported no windows, so none come along.
        assert(host.Resources.Count == 0 && result.RootWindowCount == 0);
    }
    __RootWindows(&host);
    // The kernel builds every domain coherent, so a non-coherent translated
    // root gives no DMA.
    host.AcpiDma.CachePolicy = SHMDeviceCacheNonCoherent;
    __Failure(&host, OS_ENOTSUPPORTED);
    assert(strstr(g_lastLog, "unsupported cache policy") != NULL);
    host.AcpiDma.CachePolicy = SHMDeviceCacheCoherent;
    host.AcpiDma.AddressLimit = 0xffffffff;
    host.AcpiDma.Flags = 0;
    __Failure(&host, OS_ENOTSUPPORTED);
    assert(strstr(g_lastLog, "has no DMA policy") != NULL);
    host.AcpiDma.Flags = ACPI_PCI_DMA_DIRECT;
    host.AcpiDma.CachePolicy = SHMDeviceCacheNonCoherent;
    __Failure(&host, OS_ENOTSUPPORTED);
    host.AcpiDma.CachePolicy = UINT32_MAX;
    __Failure(&host, OS_ENOTSUPPORTED);
    // Older kernels return only the identity prefix and zero the rest of the union.
    memset(&host.AcpiDma, 0, sizeof(host.AcpiDma));
    __Failure(&host, OS_ENOTSUPPORTED);
    host.AcpiRootId = 0;
    __Failure(&host, OS_ENOTSUPPORTED);
    __Failure(NULL, OS_EINVALPARAMS);
    assert(PciHostGetAcpiDma(&host, NULL) == OS_EINVALPARAMS);
    assert(g_queries == 0);
#ifdef __OSCONFIG_HAS_LEGACY_PCI
    host.Operations = &g_pciLegacyOperations;
    // Rootless legacy discovery retains its x86 identity policy.
    assert(PciHostGetDmaDescription(&host, &result) == OS_EOK);
    assert(result.Map.Ranges[0].Length == UINT64_MAX);
    host.AcpiRootId = 7;
    assert(PciHostGetDmaDescription(&host, &result) == OS_ENOTSUPPORTED);
    host.AcpiDma.Flags = ACPI_PCI_DMA_DIRECT;
    host.AcpiDma.AddressLimit = 0xffffffff;
    host.AcpiDma.CachePolicy = SHMDeviceCacheCoherent;
    assert(PciHostGetDmaDescription(&host, &result) == OS_EOK);
    assert(result.Map.Ranges[0].Length == 0x100000000ULL);
    host.AcpiDmaStatus = OS_EOOM;
    assert(PciHostGetDmaDescription(&host, &result) == OS_ENOTSUPPORTED);
#endif
    puts("ACPI PCI DMA host: PASS");
    return 0;
}
