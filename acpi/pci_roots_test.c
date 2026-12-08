// Exercise production root parsing and query validation with bounded ACPICA resources.
// With TEST_DEVICED the same cases run against deviced's copy
// (services/deviced/firmware/acpi/pci-roots.c), which allocates with malloc
// and asks AcpiPciGetRootDma for the DMA rules. The memory window lookup for
// translated DMA domains only exists in the kernel.
#ifdef TEST_DEVICED
#ifndef ACPI_PCI_ROOTS_SOURCE
#define ACPI_PCI_ROOTS_SOURCE "../../services/deviced/firmware/acpi/pci-roots.c"
#endif
// The allocations of the source are counted, so malloc and free are renamed
// while it is included, and declared again afterwards.
#include <stddef.h>
#define malloc TestMalloc
#define free TestFree
#include <stdlib.h>
#include ACPI_PCI_ROOTS_SOURCE
#undef malloc
#undef free
void* malloc(size_t size);
void* calloc(size_t count, size_t size);
void free(void* pointer);
#define ArchAcpiGetPciDma AcpiPciGetRootDma
#define kmalloc TestMalloc
#define kfree TestFree
#else
#ifndef ACPI_PCI_ROOTS_SOURCE
#define ACPI_PCI_ROOTS_SOURCE "../../kernel/acpi/pci-roots.c"
#endif
#include ACPI_PCI_ROOTS_SOURCE
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

static ACPI_RESOURCE g_resources[4];
static unsigned int g_resourceCount;
static UINT64 g_segment;
static UINT64 g_bbn;
static UINT64 g_sta = 15;
static int g_bbnMissing;
static int g_failAllocation;
static unsigned int g_allocations;
static unsigned int g_routeCalls;
static unsigned int g_dmaReads;
static oserr_t g_dmaStatus = OS_EOK;

oserr_t ArchAcpiGetPciDma(ACPI_HANDLE handle, const struct AcpiPciRoot* root, AcpiPciDma_t* result)
{
    assert(handle == (void*)1 && root->Id == 1 && root->Segment == 7);
    g_dmaReads++;
    if (g_dmaStatus != OS_EOK) return g_dmaStatus;
    *result = (AcpiPciDma_t){.AddressLimit = 0xffffffff, .CachePolicy = SHMDeviceCacheCoherent, .Flags = ACPI_PCI_DMA_DIRECT};
    return OS_EOK;
}

void* kmalloc(size_t size) { if (g_failAllocation) return NULL; g_allocations++; return calloc(1, size); }
void kfree(void* p) { if (p) { assert(g_allocations); g_allocations--; free(p); } }
void AcpiOsFree(void* p) { free(p); }
#ifdef TEST_DEVICED
void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }
const char* AcpiFormatException(ACPI_STATUS status) { (void)status; return "error"; }
ACPI_STATUS AcpiGetName(ACPI_HANDLE handle, UINT32 type, ACPI_BUFFER* out)
{
    assert(type == ACPI_FULL_PATHNAME && out->Length >= 12); strcpy(out->Pointer, "\\_SB_.PCI0"); return AE_OK;
}
#else
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }
#endif
ACPI_STATUS AcpiGetObjectInfo(ACPI_HANDLE h, ACPI_DEVICE_INFO** out)
{
    *out = calloc(1, sizeof(**out)); (*out)->Flags = ACPI_PCI_ROOT_BRIDGE; return AE_OK;
}
ACPI_STATUS AcpiEvaluateObject(ACPI_HANDLE handle, ACPI_STRING name, ACPI_OBJECT_LIST* args, ACPI_BUFFER* out)
{
    ACPI_OBJECT* object = out->Pointer;
    object->Type = ACPI_TYPE_INTEGER;
    if (!strcmp(name, "_STA")) object->Integer.Value = g_sta;
    else if (!strcmp(name, "_SEG")) object->Integer.Value = g_segment;
    else if (!strcmp(name, "_BBN")) { if (g_bbnMissing) return AE_NOT_FOUND; object->Integer.Value = g_bbn; }
    else if (!strcmp(name, "_ADR")) object->Integer.Value = (UINT64)(uintptr_t)handle << 16;
    else return AE_NOT_FOUND;
    return AE_OK;
}
ACPI_STATUS AcpiGetCurrentResources(ACPI_HANDLE h, ACPI_BUFFER* b) { b->Pointer = malloc(1); return AE_OK; }
ACPI_STATUS AcpiWalkResourceBuffer(ACPI_BUFFER* b, ACPI_WALK_RESOURCE_CALLBACK callback, void* context)
{
    for (unsigned int i = 0; i < g_resourceCount; i++) {
        ACPI_STATUS status = callback(&g_resources[i], context);
        if (ACPI_FAILURE(status)) return status;
    }
    return AE_OK;
}
ACPI_STATUS AcpiResourceToAddress64(ACPI_RESOURCE* r, ACPI_RESOURCE_ADDRESS64* out)
{
    assert(r->Type == ACPI_RESOURCE_TYPE_ADDRESS64); *out = r->Data.Address64; return AE_OK;
}
ACPI_STATUS AcpiGetDevices(char* hid, ACPI_WALK_CALLBACK cb, void* context, void** ret)
{
    return cb((void*)1, 0, context, ret);
}
ACPI_STATUS AcpiGetNextObject(ACPI_OBJECT_TYPE type, ACPI_HANDLE parent, ACPI_HANDLE previous, ACPI_HANDLE* next)
{
    if (previous) return AE_NOT_FOUND;
    *next = (void*)2; return AE_OK;
}
oserr_t AcpiPciRoute(ACPI_HANDLE bus, const struct AcpiPciQuery* query, struct AcpiPciInterrupt* result)
{
    assert(bus == (void*)2); g_routeCalls++; result->Line = 300; return OS_EOK;
}
static void clear(void)
{
    while (g_pciRoots) { struct __PciRoot* root = g_pciRoots; g_pciRoots = root->Next; __FreeRoot(root); }
    g_pciRootCount = 0; assert(!g_allocations);
}
static void reset(void)
{
    clear(); memset(g_resources, 0, sizeof(g_resources)); g_resourceCount = 2;
    g_segment = 7; g_bbn = 32; g_sta = 15; g_bbnMissing = g_failAllocation = 0;
    g_dmaStatus = OS_EOK; g_dmaReads = 0;
    for (unsigned int i = 0; i < 2; i++) {
        g_resources[i].Type = ACPI_RESOURCE_TYPE_ADDRESS64;
        g_resources[i].Data.Address64.MinAddressFixed = 1;
        g_resources[i].Data.Address64.MaxAddressFixed = 1;
    }
    g_resources[0].Data.Address64.ResourceType = ACPI_BUS_NUMBER_RANGE;
    g_resources[0].Data.Address64.Address = (ACPI_ADDRESS64_ATTRIBUTE) { .Minimum = 32, .Maximum = 63, .AddressLength = 32 };
    g_resources[1].Data.Address64.ResourceType = ACPI_MEMORY_RANGE;
    g_resources[1].Data.Address64.Info.Mem.Caching = ACPI_PREFETCHABLE_MEMORY;
    g_resources[1].Data.Address64.Address = (ACPI_ADDRESS64_ATTRIBUTE) { .Minimum = 0x80000000, .Maximum = 0x800fffff,
        .AddressLength = 0x100000, .TranslationOffset = 0x100000000ULL };
}
static void rejected(void) { AcpiPciScan(); assert(g_pciRootStatus != OS_EOK); assert(!g_pciRoots); assert(!g_allocations); }

static void direct_dma(void)
{
    struct AcpiPciQuery query = {.Type = AcpiPciQueryRoot};
    union AcpiPciResult result, before;
    const oserr_t failures[] = {OS_ENOTSUPPORTED, OS_EINVALPARAMS, OS_EOOM, OS_EUNKNOWN};
    const AcpiPciDma_t empty = {0};

    reset(); AcpiPciScan();
    assert(g_dmaReads == 1);
    assert(AcpiPciQuery(&query, &result) == OS_EOK);
    assert(result.Root.DmaStatus == OS_EOK);
    assert(result.Root.Dma.AddressLimit == 0xffffffff);
    assert(result.Root.Dma.CachePolicy == SHMDeviceCacheCoherent);
    assert(result.Root.Dma.Flags == ACPI_PCI_DMA_DIRECT);
    g_dmaStatus = OS_EUNKNOWN;
    assert(AcpiPciQuery(&query, &result) == OS_EOK && g_dmaReads == 1);
    assert(result.Root.DmaStatus == OS_EOK && result.Root.Dma.Flags == ACPI_PCI_DMA_DIRECT);

    memset(&result, 0xa5, sizeof(result)); before = result;
    query.Type = AcpiPciQueryInterrupt + 1;
    assert(AcpiPciQuery(&query, &result) == OS_EINVALPARAMS);
    assert(!memcmp(&result, &before, sizeof(result)));
    query.Type = AcpiPciQueryRoot;
    query.Index = 1;
    assert(AcpiPciQuery(&query, &result) == OS_ENOENT);
    assert(!memcmp(&result, &before, sizeof(result)));
    query.Index = 0;
    for (size_t i = 0; i < SIZEOF_ARRAY(failures); i++) {
        reset(); g_dmaStatus = failures[i]; AcpiPciScan();
        assert(g_pciRootStatus == OS_EOK && g_pciRoots != NULL);
        assert(AcpiPciQuery(&query, &result) == OS_EOK);
        assert(result.Root.DmaStatus == failures[i]);
        assert(!memcmp(&result.Root.Dma, &empty, sizeof(empty)));
        query = (struct AcpiPciQuery){.Type = AcpiPciQueryWindow, .RootId = 1};
        assert(AcpiPciQuery(&query, &result) == OS_EOK);
        query = (struct AcpiPciQuery){.Type = AcpiPciQueryInterrupt, .RootId = 1,
            .BridgeCount = 1, .Bridges = {{2,0}}, .Address = {3,1}, .Pin = 4};
        assert(AcpiPciQuery(&query, &result) == OS_EOK && result.Interrupt.Line == 300);
        query = (struct AcpiPciQuery){.Type = AcpiPciQueryRoot};
    }
    g_routeCalls = 0;
    clear();
}

#ifndef TEST_DEVICED
// Memory windows of the root that covers a bus, for translated DMA domains.
static void memory_windows(void)
{
    struct PciAddressWindow windows[4];
    uint32_t count = 99;

    reset();
    g_resourceCount = 4;
    g_resources[2] = g_resources[1];
    g_resources[2].Data.Address64.ResourceType = ACPI_IO_RANGE;
    g_resources[2].Data.Address64.Address = (ACPI_ADDRESS64_ATTRIBUTE) { .Minimum = 0x1000, .Maximum = 0x1fff,
        .AddressLength = 0x1000 };
    g_resources[3] = g_resources[1];
    g_resources[3].Data.Address64.Info.Mem.Caching = 0;
    g_resources[3].Data.Address64.Address = (ACPI_ADDRESS64_ATTRIBUTE) { .Minimum = 0x400000000ULL,
        .Maximum = 0x4000fffffULL, .AddressLength = 0x100000 };
    AcpiPciScan();
    assert(g_pciRootStatus == OS_EOK);

    // Both memory windows of the root, in bus addresses, without the port I/O window.
    assert(AcpiPciGetMemoryWindows(7, 32, windows, 4, &count) == OS_EOK && count == 2);
    assert(windows[0].BusBase == 0x80000000 && windows[0].Length == 0x100000);
    assert(windows[1].BusBase == 0x400000000ULL && windows[1].Space == PciAddressMemory64);
    count = 99;
    assert(AcpiPciGetMemoryWindows(7, 63, windows, 4, &count) == OS_EOK && count == 2);

    // Buses and segments that no root covers.
    count = 99;
    assert(AcpiPciGetMemoryWindows(7, 31, windows, 4, &count) == OS_ENOENT && count == 99);
    assert(AcpiPciGetMemoryWindows(7, 64, windows, 4, &count) == OS_ENOENT && count == 99);
    assert(AcpiPciGetMemoryWindows(8, 32, windows, 4, &count) == OS_ENOENT && count == 99);

    // A partial list is refused, and nothing is written.
    memset(windows, 0, sizeof(windows));
    assert(AcpiPciGetMemoryWindows(7, 32, windows, 1, &count) == OS_ENOTSUPPORTED && count == 99);
    assert(windows[0].BusBase == 0);

    assert(AcpiPciGetMemoryWindows(7, 32, NULL, 4, &count) == OS_EINVALPARAMS);
    assert(AcpiPciGetMemoryWindows(7, 32, windows, 4, NULL) == OS_EINVALPARAMS);

    // After a failed scan the scan error is returned.
    reset(); g_segment = 65536; rejected();
    assert(g_pciRootStatus != OS_ENOENT);
    assert(AcpiPciGetMemoryWindows(7, 32, windows, 4, &count) == g_pciRootStatus && count == 99);
    clear();
}
#endif

int main(void)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryRoot };
    union AcpiPciResult result;
    direct_dma();
#ifndef TEST_DEVICED
    memory_windows();
#endif
    reset(); AcpiPciScan(); assert(g_pciRootStatus == OS_EOK);
    assert(AcpiPciQuery(&query, &result) == OS_EOK);
    assert(result.Root.Id == 1 && result.Root.Segment == 7 && result.Root.BusStart == 32 && result.Root.BusEnd == 63);
    query.Index = 1; assert(AcpiPciQuery(&query, &result) == OS_ENOENT);
    query = (struct AcpiPciQuery) { .Type = AcpiPciQueryWindow, .RootId = 1 };
    assert(AcpiPciQuery(&query, &result) == OS_EOK);
    assert(result.Window.BusBase == 0x80000000 && result.Window.PhysicalBase == 0x180000000ULL);
    assert(result.Window.Attributes == PCI_WINDOW_PREFETCHABLE);
    query = (struct AcpiPciQuery) { .Type = AcpiPciQueryInterrupt, .RootId = 1,
        .BridgeCount = 1, .Bridges = {{2,0}}, .Address = {3,1}, .Pin = 4 };
    assert(AcpiPciQuery(&query, &result) == OS_EOK && result.Interrupt.Line == 300 && g_routeCalls == 1);
    query.Bridges[0].Function = 8; assert(AcpiPciQuery(&query, &result) == OS_EINVALPARAMS);
    query.BridgeCount = 256; assert(AcpiPciQuery(&query, &result) == OS_EINVALPARAMS);
    query.BridgeCount = 0; query.Pin = 0; assert(AcpiPciQuery(&query, &result) == OS_EINVALPARAMS);
    reset(); g_segment = 65536; rejected();
    reset(); g_bbn = 31; rejected();
    reset(); g_resources[0].Data.Address64.Address.Maximum = 256; rejected();
    reset(); g_resources[0].Data.Address64.Address.TranslationOffset = 1; rejected();
    reset(); g_resources[1].Data.Address64.Address.AddressLength++; rejected();
    reset(); g_resources[1].Data.Address64.Address.TranslationOffset = UINT64_MAX; rejected();
    reset(); g_resources[1].Data.Address64.Decode = ACPI_SUB_DECODE; rejected();
    reset(); g_resources[2] = g_resources[1]; g_resourceCount = 3; rejected();
    reset(); g_failAllocation = 1; rejected();
    reset(); g_resources[1].Data.Address64.ResourceType = ACPI_IO_RANGE;
    g_resources[1].Data.Address64.Info.Io.TranslationType = ACPI_SPARSE_TRANSLATION; rejected();
    reset(); g_bbnMissing = 1; AcpiPciScan(); assert(g_pciRootStatus == OS_EOK);
    reset(); g_sta = 0; AcpiPciScan(); assert(g_pciRootStatus == OS_EOK && !g_pciRoots);
    clear(); puts("ACPI PCI roots: PASS"); return 0;
}
