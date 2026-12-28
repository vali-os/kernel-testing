// Exercise production root parsing and query validation with bounded ACPICA
// resources, in deviced's services/deviced/firmware/acpi/pci-roots.c, which
// allocates with malloc and asks AcpiPciGetRootDma for the DMA rules.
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
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

// What the firmware says about one device of the namespace. A root answers with
// these values, and a failure in place of a value when its status is set.
struct Firmware {
    ACPI_RESOURCE Resources[8];
    unsigned int  ResourceCount;
    UINT64        Segment;
    UINT64        Bbn;
    UINT64        Sta;
    ACPI_STATUS   InfoStatus;
    ACPI_STATUS   StaStatus;
    ACPI_STATUS   SegmentStatus;
    ACPI_STATUS   CrsStatus;
    ACPI_STATUS   BbnStatus;
    int           NoRoot;
};

#define MAX_ROOTS   3
#define ROOT_HANDLE 0x100

static struct Firmware g_firmware[MAX_ROOTS];
static unsigned int g_firmwareCount;
// The namespace path of a root is PCI0, PCI1 or PCI2.
static const char* g_paths[MAX_ROOTS] = {"\\_SB_.PCI0", "\\_SB_.PCI1", "\\_SB_.PCI2"};

// The allocation that fails, counted from 1, or 0 for none.
static unsigned int g_failAllocation;
static unsigned int g_allocationCalls;
static unsigned int g_allocations;
static unsigned int g_routeCalls;
static unsigned int g_dmaReads;
static oserr_t g_dmaStatus = OS_EOK;
static char g_logs[32][256];
static enum OSSysLogLevel g_levels[32];
static unsigned int g_logCount;

// A device below a root or below another device, for the lookup of the ACPI node of a
// function. AdrStatus and StaStatus fail the method when they are set.
struct Child {
    uintptr_t   Handle;
    uintptr_t   Parent;
    UINT64      Adr;
    ACPI_STATUS AdrStatus;
    UINT64      Sta;
    ACPI_STATUS StaStatus;
    const char* Path;
};

static const struct Child* g_children;
static unsigned int        g_childCount;
static ACPI_STATUS         g_nameStatus = AE_OK;
static ACPI_STATUS         g_nextStatus = AE_OK;

static const struct Child* child(ACPI_HANDLE handle)
{
    for (unsigned int i = 0; i < g_childCount; i++) {
        if (g_children[i].Handle == (uintptr_t)handle) return &g_children[i];
    }
    return NULL;
}

static struct Firmware* firmware(ACPI_HANDLE handle)
{
    uintptr_t index = (uintptr_t)handle - ROOT_HANDLE;

    assert(index < g_firmwareCount);
    return &g_firmware[index];
}

oserr_t AcpiPciGetRootDma(ACPI_HANDLE handle, const struct AcpiPciRoot* root, AcpiPciDma_t* result)
{
    assert(root->Id != 0 && root->Segment == firmware(handle)->Segment);
    g_dmaReads++;
    if (g_dmaStatus != OS_EOK) return g_dmaStatus;
    *result = (AcpiPciDma_t){.AddressLimit = 0xffffffff, .CachePolicy = SHMDeviceCacheCoherent, .Flags = ACPI_PCI_DMA_DIRECT};
    return OS_EOK;
}

void* TestMalloc(size_t size)
{
    if (++g_allocationCalls == g_failAllocation) return NULL;
    g_allocations++;
    return calloc(1, size);
}
void TestFree(void* p) { if (p) { assert(g_allocations); g_allocations--; free(p); } }
void AcpiOsFree(void* p) { free(p); }
void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    assert(g_logCount < SIZEOF_ARRAY(g_logs));
    va_start(arguments, format);
    vsnprintf(g_logs[g_logCount], sizeof(g_logs[0]), format, arguments);
    va_end(arguments);
    g_levels[g_logCount++] = level;
}
const char* AcpiFormatException(ACPI_STATUS status) { (void)status; return "error"; }
ACPI_STATUS AcpiGetName(ACPI_HANDLE handle, UINT32 type, ACPI_BUFFER* out)
{
    assert(type == ACPI_FULL_PATHNAME && out->Length >= 12);
    if (child(handle)) {
        if (ACPI_FAILURE(g_nameStatus)) return g_nameStatus;
        assert(strlen(child(handle)->Path) < out->Length);
        strcpy(out->Pointer, child(handle)->Path);
        return AE_OK;
    }
    strcpy(out->Pointer, g_paths[firmware(handle) - g_firmware]);
    return AE_OK;
}
ACPI_STATUS AcpiGetObjectInfo(ACPI_HANDLE h, ACPI_DEVICE_INFO** out)
{
    if (firmware(h)->InfoStatus != AE_OK) return firmware(h)->InfoStatus;
    *out = calloc(1, sizeof(**out)); (*out)->Flags = firmware(h)->NoRoot ? 0 : ACPI_PCI_ROOT_BRIDGE; return AE_OK;
}
ACPI_STATUS AcpiEvaluateObject(ACPI_HANDLE handle, ACPI_STRING name, ACPI_OBJECT_LIST* args, ACPI_BUFFER* out)
{
    ACPI_OBJECT* object = out->Pointer;
    object->Type = ACPI_TYPE_INTEGER;
    if (child(handle)) {
        const struct Child* node = child(handle);
        int                 isAdr = !strcmp(name, "_ADR");

        assert(isAdr || !strcmp(name, "_STA"));
        object->Integer.Value = isAdr ? node->Adr : node->Sta;
        return isAdr ? node->AdrStatus : node->StaStatus;
    }
    if (!strcmp(name, "_ADR")) { object->Integer.Value = (UINT64)(uintptr_t)handle << 16; return AE_OK; }
    if (!strcmp(name, "_STA")) { object->Integer.Value = firmware(handle)->Sta; return firmware(handle)->StaStatus; }
    if (!strcmp(name, "_SEG")) { object->Integer.Value = firmware(handle)->Segment; return firmware(handle)->SegmentStatus; }
    if (!strcmp(name, "_BBN")) { object->Integer.Value = firmware(handle)->Bbn; return firmware(handle)->BbnStatus; }
    return AE_NOT_FOUND;
}
ACPI_STATUS AcpiGetCurrentResources(ACPI_HANDLE h, ACPI_BUFFER* b)
{
    if (firmware(h)->CrsStatus != AE_OK) return firmware(h)->CrsStatus;
    b->Pointer = malloc(sizeof(ACPI_HANDLE)); *(ACPI_HANDLE*)b->Pointer = h; return AE_OK;
}
ACPI_STATUS AcpiWalkResourceBuffer(ACPI_BUFFER* b, ACPI_WALK_RESOURCE_CALLBACK callback, void* context)
{
    struct Firmware* root = firmware(*(ACPI_HANDLE*)b->Pointer);

    for (unsigned int i = 0; i < root->ResourceCount; i++) {
        ACPI_STATUS status = callback(&root->Resources[i], context);
        if (ACPI_FAILURE(status)) return status;
    }
    return AE_OK;
}
// An ADDRESS32 descriptor stands for one that ACPICA can't convert.
ACPI_STATUS AcpiResourceToAddress64(ACPI_RESOURCE* r, ACPI_RESOURCE_ADDRESS64* out)
{
    if (r->Type == ACPI_RESOURCE_TYPE_ADDRESS32) return AE_BAD_PARAMETER;
    assert(r->Type == ACPI_RESOURCE_TYPE_ADDRESS64); *out = r->Data.Address64; return AE_OK;
}
ACPI_STATUS AcpiGetDevices(char* hid, ACPI_WALK_CALLBACK cb, void* context, void** ret)
{
    for (unsigned int i = 0; i < g_firmwareCount; i++) {
        ACPI_STATUS status = cb((void*)(uintptr_t)(ROOT_HANDLE + i), 0, context, ret);
        if (ACPI_FAILURE(status)) return status;
    }
    return AE_OK;
}
ACPI_STATUS AcpiGetNextObject(ACPI_OBJECT_TYPE type, ACPI_HANDLE parent, ACPI_HANDLE previous, ACPI_HANDLE* next)
{
    if (g_children) {
        unsigned int i = previous ? (unsigned int)(child(previous) - g_children) + 1 : 0;

        assert(type == ACPI_TYPE_DEVICE);
        if (ACPI_FAILURE(g_nextStatus)) return g_nextStatus;
        for (; i < g_childCount; i++) {
            if (g_children[i].Parent == (uintptr_t)parent) { *next = (void*)g_children[i].Handle; return AE_OK; }
        }
        return AE_NOT_FOUND;
    }
    if (previous) return AE_NOT_FOUND;
    *next = (void*)2; return AE_OK;
}
oserr_t AcpiPciRoute(ACPI_HANDLE bus, const struct AcpiPciQuery* query, struct AcpiPciInterrupt* result)
{
    assert(bus == (void*)2); g_routeCalls++; result->Line = 300; return OS_EOK;
}
// The motherboard ranges have a test of their own (pci_motherboard_test.c).
// Only the way to them is tested here.
static unsigned int g_motherboardReads;
static oserr_t g_motherboardStatus = OS_EOK;
void AcpiPciReadMotherboard(void) { g_motherboardReads++; }
oserr_t AcpiPciMotherboardRange(uint32_t index, struct PciAddressWindow* range)
{
    if (g_motherboardStatus != OS_EOK) return g_motherboardStatus;
    if (index > 1) return OS_ENOENT;
    *range = (struct PciAddressWindow){.Space = PciAddressIo, .BusBase = index, .PhysicalBase = index, .Length = 1};
    return OS_EOK;
}
static void clear(void)
{
    while (g_pciRoots) { struct __PciRoot* root = g_pciRoots; g_pciRoots = root->Next; __FreeRoot(root); }
    g_pciRootCount = 0; assert(!g_allocations);
}

// Adds an address descriptor to a root, by default a correct one.
static ACPI_RESOURCE_ADDRESS64* add(unsigned int root, UINT8 type, uint64_t minimum, uint64_t maximum)
{
    ACPI_RESOURCE* resource = &g_firmware[root].Resources[g_firmware[root].ResourceCount++];

    assert(g_firmware[root].ResourceCount <= SIZEOF_ARRAY(g_firmware[root].Resources));
    memset(resource, 0, sizeof(*resource));
    resource->Type = ACPI_RESOURCE_TYPE_ADDRESS64;
    resource->Data.Address64.ResourceType = type;
    resource->Data.Address64.MinAddressFixed = 1;
    resource->Data.Address64.MaxAddressFixed = 1;
    resource->Data.Address64.Address = (ACPI_ADDRESS64_ATTRIBUTE) {
        .Minimum = minimum, .Maximum = maximum, .AddressLength = maximum - minimum + 1 };
    return &resource->Data.Address64;
}
static ACPI_RESOURCE_ADDRESS64* memory(unsigned int root, uint64_t minimum, uint64_t maximum)
{
    return add(root, ACPI_MEMORY_RANGE, minimum, maximum);
}
static ACPI_RESOURCE_ADDRESS64* io(unsigned int root, uint64_t minimum, uint64_t maximum)
{
    return add(root, ACPI_IO_RANGE, minimum, maximum);
}
// Starts a namespace with count roots. Root 0 has buses 32 to 63 of segment 7,
// the next one buses 64 to 95 and so on. None has a window yet.
static void roots(unsigned int count)
{
    clear(); memset(g_firmware, 0, sizeof(g_firmware)); g_firmwareCount = count;
    g_failAllocation = g_allocationCalls = 0; g_dmaStatus = OS_EOK; g_dmaReads = 0; g_logCount = 0;
    for (unsigned int i = 0; i < count; i++) {
        g_firmware[i].Segment = 7; g_firmware[i].Sta = 15; g_firmware[i].Bbn = 32 * (i + 1);
        add(i, ACPI_BUS_NUMBER_RANGE, 32 * (i + 1), 32 * (i + 1) + 31);
    }
}
// One root with one prefetchable window that has a translation.
static void reset(void)
{
    ACPI_RESOURCE_ADDRESS64* window;

    roots(1);
    window = memory(0, 0x80000000, 0x800fffff);
    window->Info.Mem.Caching = ACPI_PREFETCHABLE_MEMORY;
    window->Address.TranslationOffset = 0x100000000ULL;
}
static unsigned int logs(enum OSSysLogLevel level, const char* text)
{
    unsigned int count = 0;

    for (unsigned int i = 0; i < g_logCount; i++) {
        count += g_levels[i] == level && strstr(g_logs[i], text) != NULL;
    }
    return count;
}
// The scan went through and logged this many lines about faults. Every one of
// them names a root.
static void scan(unsigned int warnings, unsigned int errors)
{
    AcpiPciScan();
    assert(g_pciRootStatus == OS_EOK);
    assert(logs(OSSYSLOGLEVEL_WARNING, "") == warnings && logs(OSSYSLOGLEVEL_ERROR, "") == errors);
    assert(logs(OSSYSLOGLEVEL_WARNING, "root \\_SB_.PCI") == warnings);
    assert(logs(OSSYSLOGLEVEL_ERROR, "root \\_SB_.PCI") == errors);
}
static struct AcpiPciRoot root(unsigned int index)
{
    struct AcpiPciQuery query = {.Type = AcpiPciQueryRoot, .Index = index};
    union AcpiPciResult result;

    assert(AcpiPciQuery(&query, &result) == OS_EOK);
    return result.Root;
}
static unsigned int rootCount(void)
{
    struct AcpiPciQuery query = {.Type = AcpiPciQueryRoot};
    union AcpiPciResult result;

    while (AcpiPciQuery(&query, &result) == OS_EOK) query.Index++;
    return query.Index;
}
static struct PciAddressWindow window(uint32_t id, unsigned int index)
{
    struct AcpiPciQuery query = {.Type = AcpiPciQueryWindow, .RootId = id, .Index = index};
    union AcpiPciResult result;

    assert(AcpiPciQuery(&query, &result) == OS_EOK && __PciWindowValid(&result.Window));
    return result.Window;
}
static void expect(uint32_t id, unsigned int index, uint32_t space, uint32_t attributes, uint64_t base, uint64_t limit)
{
    struct PciAddressWindow found = window(id, index);

    assert(found.Space == space && found.Attributes == attributes);
    assert(found.BusBase == base && found.BusBase + found.Length - 1 == limit);
}
static void expectCount(uint32_t id, unsigned int count)
{
    struct AcpiPciQuery query = {.Type = AcpiPciQueryWindow, .RootId = id, .Index = count};
    union AcpiPciResult result;

    assert(root(id - 1).Id == id && root(id - 1).WindowCount == count);
    assert(AcpiPciQuery(&query, &result) == OS_ENOENT);
}
// Only root 0 has the fault. It is left out, and the good root after it stays.
static void left_out(const char* reason)
{
    memory(1, 0x90000000, 0x900fffff);
    scan(0, 1);
    assert(logs(OSSYSLOGLEVEL_ERROR, "root \\_SB_.PCI0 is left out: ") == 1 && logs(OSSYSLOGLEVEL_ERROR, reason) == 1);
    assert(rootCount() == 1 && root(0).BusStart == 64 && root(0).Id == 1);
    expectCount(1, 1);
    expect(1, 0, PciAddressMemory32, 0, 0x90000000, 0x900fffff);
}

// A window with a fault that keeps its range out of the windows, next to a good
// one. The query answers it last, with the CPU address that other roots must keep
// out of.
static void window_left_out(ACPI_RESOURCE_ADDRESS64* bad, uint32_t space, const char* reason, uint64_t physical)
{
    char text[128];

    memory(0, 0x90000000, 0x900fffff);
    snprintf(text, sizeof(text), "%s window 0x%llx-0x%llx is left out: %s", space == PciAddressIo ? "I/O" : "memory",
             (unsigned long long)bad->Address.Minimum, (unsigned long long)bad->Address.Maximum, reason);
    scan(1, 0);
    assert(logs(OSSYSLOGLEVEL_WARNING, text) == 1);
    expectCount(1, 2);
    expect(1, 0, PciAddressMemory32, 0, 0x90000000, 0x900fffff);
    expect(1, 1, space, PCI_WINDOW_LEFT_OUT, bad->Address.Minimum, bad->Address.Maximum);
    assert(window(1, 1).PhysicalBase == physical);
    // The host refuses a window that is not valid on both sides, and the query has no
    // other check.
    assert(window(1, 1).Length - 1 <= UINT64_MAX - window(1, 1).PhysicalBase);
    // Only the good window counts in the line of the root.
    assert(logs(OSSYSLOGLEVEL_DEBUG, "buses 20-3f, 1 windows, DMA direct (0)") == 1);
}
static void window_unknown(uint32_t space, const char* reason)
{
    memory(0, 0x90000000, 0x900fffff);
    scan(1, 0);
    assert(logs(OSSYSLOGLEVEL_WARNING, "a window of unknown range is left out: ") == 1);
    assert(logs(OSSYSLOGLEVEL_WARNING, reason) == 1);
    expectCount(1, 2);
    expect(1, 0, PciAddressMemory32, 0, 0x90000000, 0x900fffff);
    expect(1, 1, space, PCI_WINDOW_LEFT_OUT | PCI_WINDOW_RANGE_UNKNOWN, 0, UINT64_MAX - 1);
}

static void bad_windows(void)
{
    ACPI_RESOURCE_ADDRESS64* bad;

    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->Decode = ACPI_SUB_DECODE;
    window_left_out(bad, PciAddressMemory32, "subtractive decode", 0x80000000);
    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->Decode = ACPI_SUB_DECODE;
    bad->Address.TranslationOffset = 0x100000000ULL;
    window_left_out(bad, PciAddressMemory32, "subtractive decode", 0x180000000ULL);
    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->MinAddressFixed = 0;
    window_left_out(bad, PciAddressMemory32, "its range is not fixed", 0x80000000);
    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->MaxAddressFixed = 0;
    window_left_out(bad, PciAddressMemory32, "its range is not fixed", 0x80000000);
    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->ResourceSource.StringLength = 5;
    window_left_out(bad, PciAddressMemory32, "it belongs to another device", 0x80000000);
    roots(1); bad = io(0, 0x1000, 0xffff); bad->Info.Io.TranslationType = ACPI_SPARSE_TRANSLATION;
    window_left_out(bad, PciAddressIo, "sparse I/O", 0x1000);
    // The registers of sparse I/O are spread over more CPU addresses than the length
    // says, so the CPU address means nothing.
    roots(1); bad = io(0, 0x1000, 0xffff); bad->Info.Io.TranslationType = ACPI_SPARSE_TRANSLATION;
    bad->Address.TranslationOffset = 0x40000000;
    window_left_out(bad, PciAddressIo, "sparse I/O", 0x1000);
    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->Address.TranslationOffset = UINT64_MAX;
    window_left_out(bad, PciAddressMemory32, "its CPU addresses pass the end", 0x7fffffff);
    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->Address.TranslationOffset = UINT64_MAX - 0x800f0000ULL;
    window_left_out(bad, PciAddressMemory32, "its CPU addresses pass the end", 0x80000000);
    roots(1); bad = memory(0, 0x100000000ULL, 0x1ffffffffULL); bad->Decode = ACPI_SUB_DECODE;
    bad->Info.Mem.Caching = ACPI_PREFETCHABLE_MEMORY;
    window_left_out(bad, PciAddressMemory64, "subtractive decode", 0x100000000ULL);

    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->Address.Maximum = 0x7fffffff;
    window_unknown(PciAddressMemory32, "its maximum is below its minimum");
    roots(1); bad = io(0, 0x1000, 0x1fff); bad->Address.Maximum = 0xfff;
    window_unknown(PciAddressIo, "its maximum is below its minimum");
    roots(1); add(0, 5, 0x80000000, 0x800fffff);
    window_unknown(PciAddressMemory64, "its resource type is unknown");
    roots(1); memory(0, 0x80000000, 0x800fffff); g_firmware[0].Resources[1].Type = ACPI_RESOURCE_TYPE_ADDRESS32;
    window_unknown(PciAddressMemory64, "its descriptor could not be read");

    // A wrong length leaves the range as it is, whether it is too short or too
    // long. A length of 0 means that the descriptor is not used.
    for (unsigned int i = 0; i < 2; i++) {
        roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->Address.AddressLength = i ? 0x200000 : 0x1000;
        bad->Info.Mem.Caching = ACPI_PREFETCHABLE_MEMORY;
        scan(1, 0);
        assert(logs(OSSYSLOGLEVEL_WARNING, "memory window 0x80000000-0x800fffff has the wrong length") == 1);
        expectCount(1, 1);
        expect(1, 0, PciAddressMemory32, PCI_WINDOW_PREFETCHABLE | PCI_WINDOW_KEEP_ONLY, 0x80000000, 0x800fffff);
        assert(logs(OSSYSLOGLEVEL_DEBUG, "1 windows") == 1);
    }
    roots(1); bad = memory(0, 0x80000000, 0x800fffff); bad->Address.AddressLength = 0; bad->Decode = ACPI_SUB_DECODE;
    scan(0, 0); expectCount(1, 0);

    // All 64-bit addresses. Their number, 2^64, does not fit in the length of a
    // descriptor. Firmware that writes the largest length instead gets a
    // usable window of that length, without a mark, which leaves out the last
    // byte. Firmware that lets the length wrap to 0 says that the descriptor is
    // not used.
    roots(1); memory(0, 0, UINT64_MAX)->Address.AddressLength = UINT64_MAX;
    scan(0, 0); expectCount(1, 1);
    expect(1, 0, PciAddressMemory64, 0, 0, UINT64_MAX - 1); assert(window(1, 0).Length == UINT64_MAX);
    roots(1); memory(0, 0, UINT64_MAX)->Address.AddressLength = 0;
    scan(0, 0); expectCount(1, 0);

    // Registers of the root itself are no windows.
    roots(1); memory(0, 0x80000000, 0x800fffff); g_firmware[0].Resources[1].Type = ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64;
    g_firmware[0].Resources[1].Data.ExtAddress64.ProducerConsumer = ACPI_CONSUMER;
    scan(0, 0); expectCount(1, 0);
}

static void overlapping_windows(void)
{
    ACPI_RESOURCE_ADDRESS64* later;

    // The same translation: joined. Windows that only touch stay apart.
    roots(1); memory(0, 0x80000000, 0x800fffff); memory(0, 0x80080000, 0x801fffff); memory(0, 0x80200000, 0x802fffff);
    scan(1, 0); expectCount(1, 2);
    assert(logs(OSSYSLOGLEVEL_WARNING, "memory windows 0x80000000-0x800fffff and 0x80080000-0x801fffff overlap") == 1);
    expect(1, 0, PciAddressMemory32, PCI_WINDOW_KEEP_ONLY, 0x80000000, 0x801fffff);
    expect(1, 1, PciAddressMemory32, 0, 0x80200000, 0x802fffff);

    // A later window joins two earlier ones that had nothing to do with each
    // other, and the result ends above 4 GiB. The translation is kept.
    roots(1); memory(0, 0x80000000, 0x800fffff); memory(0, 0xf0000000, 0xffffffff); memory(0, 0x800f0000, 0x1000fffffULL);
    for (unsigned int i = 1; i < 4; i++) g_firmware[0].Resources[i].Data.Address64.Address.TranslationOffset = 0x1000;
    scan(2, 0); expectCount(1, 1);
    expect(1, 0, PciAddressMemory64, PCI_WINDOW_KEEP_ONLY, 0x80000000, 0x1000fffffULL);
    assert(window(1, 0).PhysicalBase == 0x80001000);

    // Reads ahead are only allowed when both windows allow them.
    for (unsigned int i = 0; i < 4; i++) {
        roots(1);
        memory(0, 0x80000000, 0x800fffff)->Info.Mem.Caching = i & 1 ? ACPI_PREFETCHABLE_MEMORY : ACPI_NON_CACHEABLE_MEMORY;
        memory(0, 0x80000000, 0x800fffff)->Info.Mem.Caching = i & 2 ? ACPI_PREFETCHABLE_MEMORY : ACPI_NON_CACHEABLE_MEMORY;
        scan(1, 0); expectCount(1, 1);
        expect(1, 0, PciAddressMemory32, PCI_WINDOW_KEEP_ONLY | (i == 3 ? PCI_WINDOW_PREFETCHABLE : 0),
               0x80000000, 0x800fffff);
    }

    // Another translation: the later one is left out, and the earlier one only
    // keeps its BARs. The overlap can be on the bus or on the CPU side.
    roots(1); memory(0, 0x80000000, 0x800fffff); later = memory(0, 0x80080000, 0x801fffff);
    later->Address.TranslationOffset = 0x100000000ULL;
    scan(1, 0); expectCount(1, 2);
    assert(logs(OSSYSLOGLEVEL_WARNING, "0x80080000-0x801fffff is left out: it overlaps an earlier window") == 1);
    expect(1, 0, PciAddressMemory32, PCI_WINDOW_KEEP_ONLY, 0x80000000, 0x800fffff);
    expect(1, 1, PciAddressMemory32, PCI_WINDOW_LEFT_OUT, 0x80080000, 0x801fffff);
    assert(window(1, 1).PhysicalBase == 0x180080000ULL);
    roots(1); memory(0, 0x80000000, 0x800fffff); later = memory(0, 0x10000000, 0x100fffff);
    later->Address.TranslationOffset = 0x70000000;
    scan(1, 0); expectCount(1, 2);
    expect(1, 1, PciAddressMemory32, PCI_WINDOW_LEFT_OUT, 0x10000000, 0x100fffff);

    // I/O and memory are two address spaces.
    roots(1); memory(0, 0x1000, 0xffff); io(0, 0x1000, 0xffff); io(0, 0x8000, 0xffff);
    scan(1, 0); expectCount(1, 2);
    assert(logs(OSSYSLOGLEVEL_WARNING, "I/O windows 0x1000-0xffff and 0x8000-0xffff overlap") == 1);
    expect(1, 0, PciAddressMemory32, 0, 0x1000, 0xffff);
    expect(1, 1, PciAddressIo, PCI_WINDOW_KEEP_ONLY, 0x1000, 0xffff);
}

static void shared_windows(void)
{
    // Root 1 names a window of root 0, and one of its own.
    roots(2); memory(0, 0x80000000, 0x800fffff); io(0, 0x1000, 0xffff);
    memory(1, 0x800f0000, 0x801fffff); memory(1, 0x90000000, 0x900fffff); memory(1, 0x2000, 0x2fff);
    scan(1, 0); assert(rootCount() == 2);
    assert(logs(OSSYSLOGLEVEL_WARNING, "root \\_SB_.PCI1: memory window 0x800f0000-0x801fffff is left out: "
                "an earlier root uses the same CPU addresses") == 1);
    expectCount(1, 2); expect(1, 0, PciAddressMemory32, 0, 0x80000000, 0x800fffff);
    expectCount(2, 3);
    expect(2, 0, PciAddressMemory32, 0, 0x90000000, 0x900fffff);
    expect(2, 1, PciAddressMemory32, 0, 0x2000, 0x2fff);
    expect(2, 2, PciAddressMemory32, PCI_WINDOW_LEFT_OUT, 0x800f0000, 0x801fffff);

    // Two roots may use the same bus addresses at two CPU addresses.
    roots(2); memory(0, 0x80000000, 0x800fffff); memory(1, 0x80000000, 0x800fffff)->Address.TranslationOffset = 0x100000000ULL;
    scan(0, 0); expectCount(1, 1); expectCount(2, 1); expect(2, 0, PciAddressMemory32, 0, 0x80000000, 0x800fffff);

    // The same CPU address behind two bus addresses is shared.
    roots(2); memory(0, 0x80000000, 0x800fffff); memory(1, 0x10000000, 0x100fffff)->Address.TranslationOffset = 0x70000000;
    scan(1, 0); expectCount(2, 1); expect(2, 0, PciAddressMemory32, PCI_WINDOW_LEFT_OUT, 0x10000000, 0x100fffff);
    assert(window(2, 0).PhysicalBase == 0x80000000);
}

static void bad_roots(void)
{
    roots(2); g_firmware[0].SegmentStatus = AE_ERROR; left_out("_SEG failed");
    roots(2); g_firmware[0].Segment = 65536; left_out("segment 0x10000 is too large");
    roots(2); g_firmware[0].StaStatus = AE_ERROR; left_out("_STA failed");
    roots(2); g_firmware[0].CrsStatus = AE_ERROR; left_out("_CRS failed");
    roots(2); g_firmware[0].BbnStatus = AE_ERROR; left_out("_BBN failed");
    roots(2); g_firmware[0].Bbn = 31; left_out("_BBN is 0x1f but the bus range in _CRS starts at 0x20");
    roots(2); g_firmware[0].ResourceCount = 0; left_out("_CRS has no bus range");
    roots(2); g_firmware[0].Resources[0].Data.Address64.Address.Maximum = 256;
    g_firmware[0].Resources[0].Data.Address64.Address.AddressLength = 225; left_out("it ends above bus 255");
    // The line names the minimum, the maximum and the length.
    roots(2); g_firmware[0].Resources[0].Data.Address64.Address.AddressLength = 64;
    left_out("bus range 0x20-0x3f length 0x40 is wrong, its length does not match");
    roots(2); g_firmware[0].Resources[0].Data.Address64.Address.Maximum = 16; left_out("its length does not match");
    roots(2); g_firmware[0].Resources[0].Data.Address64.Address.TranslationOffset = 1; left_out("it has a translation");
    roots(2); g_firmware[0].Resources[0].Data.Address64.Decode = ACPI_SUB_DECODE; left_out("it is not a fixed range");
    roots(2); add(0, ACPI_BUS_NUMBER_RANGE, 200, 210); left_out("it is the second one");
    // A good descriptor after a wrong one does not repair the root.
    roots(2); g_firmware[0].Resources[0].Data.Address64.Address.AddressLength = 64;
    add(0, ACPI_BUS_NUMBER_RANGE, 32, 63); left_out("its length does not match");

    // A fault in the second of three roots leaves the first and the third.
    roots(3); g_firmware[1].Bbn = 0; scan(0, 1);
    assert(rootCount() == 2 && root(0).BusStart == 32 && root(1).BusStart == 96 && root(1).Id == 2);

    // Of two roots with a bus in common the earlier one stays. In another
    // segment the same buses are fine.
    roots(2); g_firmware[1] = g_firmware[0]; scan(0, 1); assert(rootCount() == 1);
    assert(logs(OSSYSLOGLEVEL_ERROR, "root \\_SB_.PCI1 is left out: its buses 20-3f of segment 7 overlap those of root "
                "\\_SB_.PCI0") == 1);
    roots(2); g_firmware[1] = g_firmware[0]; g_firmware[1].Segment = 8; scan(0, 0); assert(rootCount() == 2);

    // A device whose information can't be read is skipped, and a device that
    // is no root is not looked at.
    roots(3); g_firmware[0].InfoStatus = AE_ERROR; g_firmware[1].NoRoot = 1; g_firmware[1].StaStatus = AE_ERROR;
    AcpiPciScan(); assert(g_pciRootStatus == OS_EOK && rootCount() == 1 && root(0).BusStart == 96);
    assert(logs(OSSYSLOGLEVEL_WARNING, "a device is skipped") == 1 && logs(OSSYSLOGLEVEL_ERROR, "") == 0);
}

// Out of memory says nothing about one root, so the list is rejected.
static void no_memory(void)
{
    unsigned int calls;

    roots(2); memory(0, 0x80000000, 0x800fffff); memory(1, 0x90000000, 0x900fffff)->Decode = ACPI_SUB_DECODE;
    scan(1, 0); calls = g_allocationCalls; assert(calls == 4);
    for (unsigned int i = 1; i <= calls; i++) {
        clear(); g_logCount = 0; g_allocationCalls = 0; g_failAllocation = i;
        AcpiPciScan();
        assert(g_pciRootStatus == OS_EOOM && !g_pciRoots && !g_allocations);
        assert(logs(OSSYSLOGLEVEL_ERROR, "the PCI root list is rejected") == 1);
    }
    roots(1); g_firmware[0].CrsStatus = AE_NO_MEMORY; AcpiPciScan(); assert(g_pciRootStatus == OS_EOOM && !g_pciRoots);
    roots(1); g_firmware[0].InfoStatus = AE_NO_MEMORY; AcpiPciScan(); assert(g_pciRootStatus == OS_EOOM && !g_pciRoots);
}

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
    query.Type = AcpiPciQueryNode + 1;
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

// The query of the motherboard ranges needs no root, and changes none.
static void motherboard(void)
{
    struct AcpiPciQuery query = {.Type = AcpiPciQueryMotherboard};
    union AcpiPciResult result, before;

    roots(0); g_motherboardReads = 0; scan(0, 0); assert(rootCount() == 0 && g_motherboardReads == 1);
    assert(AcpiPciQuery(&query, &result) == OS_EOK && result.Window.BusBase == 0);
    query.Index = 1;
    assert(AcpiPciQuery(&query, &result) == OS_EOK && result.Window.BusBase == 1);
    query.Index = 2;
    assert(AcpiPciQuery(&query, &result) == OS_ENOENT);

    reset(); scan(0, 0); query = (struct AcpiPciQuery){.Type = AcpiPciQueryMotherboard, .RootId = 1};
    memset(&result, 0xa5, sizeof(result)); before = result;
    assert(AcpiPciQuery(&query, &result) == OS_EINVALPARAMS && !memcmp(&result, &before, sizeof(result)));
    query.RootId = 0; query.Reserved = 1;
    assert(AcpiPciQuery(&query, &result) == OS_EINVALPARAMS);
    query.Reserved = 0; g_motherboardStatus = OS_EOOM;
    assert(AcpiPciQuery(&query, &result) == OS_EOOM && rootCount() == 1);
    g_motherboardStatus = OS_EOK;

    // A rejected root list is not followed by the ranges.
    reset(); g_motherboardReads = 0; g_firmware[0].CrsStatus = AE_NO_MEMORY; AcpiPciScan();
    assert(g_motherboardReads == 0 && AcpiPciQuery(&query, &result) == OS_EOOM);
}

// Asks for the node of a function behind bridges and expects status. On success the
// path must be the expected one, and on failure the result must be unchanged.
static union AcpiPciResult node_query(struct AcpiPciQuery query, oserr_t expected, const char* path)
{
    union AcpiPciResult result, before;

    query.Type = AcpiPciQueryNode;
    query.RootId = 1;
    memset(&result, 0xa5, sizeof(result)); before = result;
    assert(AcpiPciQuery(&query, &result) == expected);
    if (expected != OS_EOK) assert(!memcmp(&result, &before, sizeof(result)));
    else assert(!strcmp(result.Node.Path, path));
    return result;
}

// The ACPI node of a function: the device below the node of its bus with the _ADR of
// the function.
static void function_nodes(void)
{
    static const struct Child children[] = {
        {.Handle = 0x10, .Parent = ROOT_HANDLE, .AdrStatus = AE_NOT_FOUND, .Path = "\\_SB_.PCI0.FWCF"},
        {.Handle = 0x11, .Parent = ROOT_HANDLE, .Adr = 0x00150000, .StaStatus = AE_NOT_FOUND, .Path = "\\_SB_.PCI0.I2C0"},
        {.Handle = 0x12, .Parent = ROOT_HANDLE, .Adr = 0x00150001, .StaStatus = AE_NOT_FOUND, .Path = "\\_SB_.PCI0.I2C1"},
        // A root port that _STA hides, with a device behind it.
        {.Handle = 0x13, .Parent = ROOT_HANDLE, .Adr = 0x001C0000, .Sta = 0, .Path = "\\_SB_.PCI0.RP01"},
        {.Handle = 0x14, .Parent = 0x13, .Adr = 0, .Sta = 0x0f, .Path = "\\_SB_.PCI0.RP01.PXSX"},
        // Two devices with one _ADR. Firmware hides the first one.
        {.Handle = 0x15, .Parent = ROOT_HANDLE, .Adr = 0x00190000, .Sta = 0, .Path = "\\_SB_.PCI0.UA0A"},
        {.Handle = 0x16, .Parent = ROOT_HANDLE, .Adr = 0x00190000, .Sta = 3, .Path = "\\_SB_.PCI0.UA0B"},
        // Two usable devices with one _ADR.
        {.Handle = 0x17, .Parent = ROOT_HANDLE, .Adr = 0x001A0000, .Sta = 0x0f, .Path = "\\_SB_.PCI0.TWOA"},
        {.Handle = 0x18, .Parent = ROOT_HANDLE, .Adr = 0x001A0000, .Sta = 0x0f, .Path = "\\_SB_.PCI0.TWOB"},
        // Present but not enabled, enabled but not present, and a _STA that fails.
        {.Handle = 0x19, .Parent = ROOT_HANDLE, .Adr = 0x001B0000, .Sta = 1, .Path = "\\_SB_.PCI0.OFF0"},
        {.Handle = 0x1A, .Parent = ROOT_HANDLE, .Adr = 0x001B0001, .Sta = 2, .Path = "\\_SB_.PCI0.OFF1"},
        {.Handle = 0x1B, .Parent = ROOT_HANDLE, .Adr = 0x001B0002, .Sta = 0x0f, .StaStatus = AE_ERROR,
         .Path = "\\_SB_.PCI0.BAD0"},
    };
    static const struct Child broken[] = {
        {.Handle = 0x10, .Parent = ROOT_HANDLE, .AdrStatus = AE_ERROR, .Path = "\\_SB_.PCI0.BAD1"},
        {.Handle = 0x11, .Parent = ROOT_HANDLE, .Adr = 0x00150000, .StaStatus = AE_NOT_FOUND, .Path = "\\_SB_.PCI0.I2C0"},
    };
    static struct Child changed[] = {
        {.Handle = 0x12, .Parent = ROOT_HANDLE, .Adr = 0x00150001, .StaStatus = AE_NOT_FOUND, .Path = "\\_SB_.PCI0.NEW1"},
    };
    union AcpiPciResult first, second;
    unsigned int        allocations;

    reset(); scan(0, 0); g_logCount = 0; g_routeCalls = 0;
    allocations = g_allocations;
    g_children = children; g_childCount = SIZEOF_ARRAY(children);
    first = node_query((struct AcpiPciQuery){.Address = {0x15, 1}}, OS_EOK, "\\_SB_.PCI0.I2C1");
    assert(first.Node.Handle == (void*)0x12 && g_allocations == allocations + 1);

    // The same node gives the same entry, so its path stays where it is.
    second = node_query((struct AcpiPciQuery){.Address = {0x15, 1}}, OS_EOK, "\\_SB_.PCI0.I2C1");
    assert(second.Node.Path == first.Node.Path && g_allocations == allocations + 1);
    second = node_query((struct AcpiPciQuery){.Address = {0x15, 0}}, OS_EOK, "\\_SB_.PCI0.I2C0");
    assert(second.Node.Handle == (void*)0x11 && second.Node.Path != first.Node.Path);

    // A function without a node, a hidden node, and the node behind a bridge. The bridge
    // is found by its _ADR alone, as for the interrupt routes.
    node_query((struct AcpiPciQuery){.Address = {0x16, 0}}, OS_ENOENT, NULL);
    node_query((struct AcpiPciQuery){.Address = {0x1C, 0}}, OS_ENOENT, NULL);
    node_query((struct AcpiPciQuery){.BridgeCount = 1, .Bridges = {{0x1C, 0}}}, OS_EOK, "\\_SB_.PCI0.RP01.PXSX");
    node_query((struct AcpiPciQuery){.BridgeCount = 1, .Bridges = {{0x1D, 0}}}, OS_ENOENT, NULL);
    node_query((struct AcpiPciQuery){.Address = {0x19, 0}}, OS_EOK, "\\_SB_.PCI0.UA0B");
    node_query((struct AcpiPciQuery){.Address = {0x1A, 0}}, OS_EINVALPARAMS, NULL);
    for (uint8_t i = 0; i < 3; i++) {
        node_query((struct AcpiPciQuery){.Address = {0x1B, i}}, OS_ENOENT, NULL);
    }

    // Bad queries. A pin belongs to an interrupt query only.
    node_query((struct AcpiPciQuery){.Address = {0x15, 1}, .Pin = 1}, OS_EINVALPARAMS, NULL);
    node_query((struct AcpiPciQuery){.Address = {32, 0}}, OS_EINVALPARAMS, NULL);
    node_query((struct AcpiPciQuery){.Address = {0x15, 8}}, OS_EINVALPARAMS, NULL);
    assert(g_logCount == 0 && g_routeCalls == 0);

    // No memory, and a path that can't be read. Neither leaves an entry behind.
    allocations = g_allocations;
    g_failAllocation = g_allocationCalls + 1;
    node_query((struct AcpiPciQuery){.Address = {0x15, 1}}, OS_EOOM, NULL);
    g_failAllocation = 0;
    g_nameStatus = AE_BUFFER_OVERFLOW;
    node_query((struct AcpiPciQuery){.Address = {0x15, 1}}, OS_EUNKNOWN, NULL);
    g_nameStatus = AE_OK;
    assert(g_logCount == 2 && g_allocations == allocations);

    // A namespace error is no missing node.
    g_nextStatus = AE_ERROR;
    node_query((struct AcpiPciQuery){.Address = {0x15, 1}}, OS_EUNKNOWN, NULL);
    g_nextStatus = AE_OK;
    g_children = broken; g_childCount = SIZEOF_ARRAY(broken);
    node_query((struct AcpiPciQuery){.Address = {0x15, 0}}, OS_EUNKNOWN, NULL);

    // A handle that ACPICA used again for another device gets an entry of its own, and
    // the first path is still readable.
    g_children = changed; g_childCount = SIZEOF_ARRAY(changed);
    second = node_query((struct AcpiPciQuery){.Address = {0x15, 1}}, OS_EOK, "\\_SB_.PCI0.NEW1");
    assert(second.Node.Handle == first.Node.Handle && !strcmp(first.Node.Path, "\\_SB_.PCI0.I2C1"));

    g_children = NULL; g_childCount = 0;
    while (g_pciNodes) { struct __PciNode* node = g_pciNodes; g_pciNodes = node->Next; TestFree(node); }
}

int main(void)
{
    struct AcpiPciQuery query = { .Type = AcpiPciQueryRoot };
    union AcpiPciResult result;
    direct_dma();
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
    // The scan of a machine without a fault logs one line per root.
    reset(); scan(0, 0); assert(g_logCount == 1);
    bad_windows();
    overlapping_windows();
    shared_windows();
    bad_roots();
    no_memory();
    motherboard();
    function_nodes();
    reset(); g_firmware[0].BbnStatus = AE_NOT_FOUND; g_firmware[0].StaStatus = AE_NOT_FOUND;
    g_firmware[0].SegmentStatus = AE_NOT_FOUND; g_firmware[0].Segment = 0; scan(0, 0); assert(rootCount() == 1);
    reset(); g_firmware[0].Sta = 0; scan(0, 0); assert(!g_pciRoots && g_logCount == 0);
    clear(); puts("ACPI PCI roots: PASS"); return 0;
}
