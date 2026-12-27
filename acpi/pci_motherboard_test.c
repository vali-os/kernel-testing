// Exercise the list of motherboard ranges (services/deviced/firmware/acpi/
// pci-motherboard.c) with made up devices: every kind of descriptor, lengths
// that do not match, ranges at the end of the address space, devices that fail
// and a lack of memory. namespace_test.py runs the same source with real AML.
#ifndef ACPI_PCI_MOTHERBOARD_SOURCE
#define ACPI_PCI_MOTHERBOARD_SOURCE "../../services/deviced/firmware/acpi/pci-motherboard.c"
#endif
#include <stddef.h>
#define realloc TestRealloc
#include <stdlib.h>
#include ACPI_PCI_MOTHERBOARD_SOURCE
#undef realloc
void* realloc(void* pointer, size_t size);
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>

struct Device {
    const char*   Id;
    int           NoCrs;
    ACPI_STATUS   CrsStatus;
    ACPI_STATUS   WalkStatus;
    ACPI_RESOURCE Resources[40];
    unsigned int  Count;
};

static struct Device g_devices[4];
static unsigned int  g_deviceCount;
static unsigned int  g_failRealloc;
static unsigned int  g_reallocs;
static char          g_log[256];
static unsigned int  g_warnings;
static unsigned int  g_errors;

void* TestRealloc(void* pointer, size_t size)
{
    return ++g_reallocs == g_failRealloc ? NULL : realloc(pointer, size);
}
void AcpiOsFree(void* pointer) { free(pointer); }
const char* AcpiFormatException(ACPI_STATUS status) { (void)status; return "error"; }
void OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(g_log, sizeof(g_log), format, arguments);
    va_end(arguments);
    g_warnings += level == OSSYSLOGLEVEL_WARNING;
    g_errors += level == OSSYSLOGLEVEL_ERROR;
}
static struct Device* device(ACPI_HANDLE handle)
{
    uintptr_t index = (uintptr_t)handle - 1;

    assert(index < g_deviceCount);
    return &g_devices[index];
}
ACPI_STATUS AcpiGetDevices(char* id, ACPI_WALK_CALLBACK callback, void* context, void** result)
{
    for (unsigned int i = 0; i < g_deviceCount; i++) {
        ACPI_STATUS status;

        if (strcmp(g_devices[i].Id, id)) continue;
        status = callback((ACPI_HANDLE)(uintptr_t)(i + 1), 0, context, result);
        if (ACPI_FAILURE(status)) return status;
    }
    return AE_OK;
}
ACPI_STATUS AcpiGetHandle(ACPI_HANDLE parent, const char* name, ACPI_HANDLE* out)
{
    assert(!strcmp(name, "_CRS"));
    *out = parent;
    return device(parent)->NoCrs ? AE_NOT_FOUND : AE_OK;
}
ACPI_STATUS AcpiGetName(ACPI_HANDLE handle, UINT32 type, ACPI_BUFFER* out)
{
    assert(type == ACPI_FULL_PATHNAME);
    snprintf(out->Pointer, out->Length, "\\_SB_.MB0%u", (unsigned)(device(handle) - g_devices));
    return AE_OK;
}
ACPI_STATUS AcpiGetCurrentResources(ACPI_HANDLE handle, ACPI_BUFFER* out)
{
    if (device(handle)->NoCrs) return AE_NOT_FOUND;
    if (device(handle)->CrsStatus != AE_OK) return device(handle)->CrsStatus;
    out->Pointer = malloc(sizeof(ACPI_HANDLE));
    *(ACPI_HANDLE*)out->Pointer = handle;
    return AE_OK;
}
ACPI_STATUS AcpiWalkResourceBuffer(ACPI_BUFFER* buffer, ACPI_WALK_RESOURCE_CALLBACK callback, void* context)
{
    struct Device* found = device(*(ACPI_HANDLE*)buffer->Pointer);

    for (unsigned int i = 0; i < found->Count; i++) {
        ACPI_STATUS status = callback(&found->Resources[i], context);
        if (ACPI_FAILURE(status)) return status;
    }
    return found->WalkStatus;
}
// A 16-bit descriptor stands for one that ACPICA can't convert.
ACPI_STATUS AcpiResourceToAddress64(ACPI_RESOURCE* resource, ACPI_RESOURCE_ADDRESS64* out)
{
    if (resource->Type == ACPI_RESOURCE_TYPE_ADDRESS16) return AE_BAD_PARAMETER;
    *out = resource->Data.Address64;
    return AE_OK;
}

static void reset(unsigned int count)
{
    free(g_ranges);
    g_ranges = NULL;
    g_rangeCount = g_rangeCapacity = 0;
    g_rangeStatus = OS_ENOENT;
    memset(g_devices, 0, sizeof(g_devices));
    g_deviceCount = count;
    for (unsigned int i = 0; i < count; i++) g_devices[i].Id = "PNP0C02";
    g_failRealloc = g_reallocs = g_warnings = g_errors = 0;
}
static ACPI_RESOURCE* add(unsigned int index, UINT32 type)
{
    ACPI_RESOURCE* resource = &g_devices[index].Resources[g_devices[index].Count++];

    assert(g_devices[index].Count <= SIZEOF_ARRAY(g_devices[index].Resources));
    resource->Type = type;
    return resource;
}
static void fixed(unsigned int index, uint32_t base, uint32_t length)
{
    ACPI_RESOURCE* resource = add(index, ACPI_RESOURCE_TYPE_FIXED_MEMORY32);

    resource->Data.FixedMemory32.Address = base;
    resource->Data.FixedMemory32.AddressLength = length;
}
static ACPI_RESOURCE* address(unsigned int index, UINT8 kind, uint64_t minimum, uint64_t maximum, uint64_t length)
{
    ACPI_RESOURCE* resource = add(index, ACPI_RESOURCE_TYPE_ADDRESS64);

    resource->Data.Address64.ResourceType = kind;
    resource->Data.Address64.Address = (ACPI_ADDRESS64_ATTRIBUTE) {
        .Minimum = minimum, .Maximum = maximum, .AddressLength = length };
    return resource;
}
static void expect(uint32_t index, uint32_t space, uint64_t base, uint64_t length)
{
    struct PciAddressWindow range;

    assert(AcpiPciMotherboardRange(index, &range) == OS_EOK);
    assert(range.Space == space && range.Attributes == 0 && range.Length == length);
    assert(range.BusBase == base && range.PhysicalBase == base);
}
static void end(uint32_t count, oserr_t status)
{
    struct PciAddressWindow range, before;

    memset(&range, 0xa5, sizeof(range)); before = range;
    assert(AcpiPciMotherboardRange(count, &range) == status);
    assert(AcpiPciMotherboardRange(UINT32_MAX, &range) == status);
    assert(!memcmp(&range, &before, sizeof(range)));
}

// Each kind of descriptor gives one range. The others are passed over.
static void descriptors(void)
{
    ACPI_RESOURCE* resource;

    reset(1);
    resource = add(0, ACPI_RESOURCE_TYPE_IO);
    resource->Data.Io.Minimum = 0x400; resource->Data.Io.Maximum = 0x800; resource->Data.Io.AddressLength = 0x80;
    resource = add(0, ACPI_RESOURCE_TYPE_FIXED_IO);
    resource->Data.FixedIo.Address = 0x92; resource->Data.FixedIo.AddressLength = 1;
    add(0, ACPI_RESOURCE_TYPE_IRQ);
    resource = add(0, ACPI_RESOURCE_TYPE_MEMORY24);
    resource->Data.Memory24.Minimum = 0xfed4; resource->Data.Memory24.AddressLength = 0x50;
    resource = add(0, ACPI_RESOURCE_TYPE_MEMORY32);
    resource->Data.Memory32.Minimum = 0xfed10000; resource->Data.Memory32.AddressLength = 0x8000;
    fixed(0, 0xfed90000, 0x4000);
    // Consumer or producer makes no difference.
    address(0, ACPI_MEMORY_RANGE, 0xe0000000, 0xefffffff, 0x10000000)->Data.Address64.ProducerConsumer = ACPI_PRODUCER;
    address(0, ACPI_IO_RANGE, 0x1800, 0x18ff, 0x100)->Data.Address64.ProducerConsumer = ACPI_CONSUMER;
    address(0, ACPI_BUS_NUMBER_RANGE, 0, 0xff, 0x100);
    resource = add(0, ACPI_RESOURCE_TYPE_EXTENDED_ADDRESS64);
    resource->Data.ExtAddress64.ResourceType = ACPI_MEMORY_RANGE;
    resource->Data.ExtAddress64.Address = (ACPI_ADDRESS64_ATTRIBUTE) {
        .Minimum = 0x4000000000ULL, .Maximum = 0x400000ffffULL, .AddressLength = 0x10000 };
    address(0, ACPI_MEMORY_RANGE, 0x1000, 0x1fff, 0x1000)->Data.Address64.Address.TranslationOffset = 0x80000000;
    AcpiPciReadMotherboard();
    expect(0, PciAddressIo, 0x400, 0x80);
    expect(1, PciAddressIo, 0x92, 1);
    expect(2, PciAddressMemory32, 0xfed400, 0x5000);
    expect(3, PciAddressMemory32, 0xfed10000, 0x8000);
    expect(4, PciAddressMemory32, 0xfed90000, 0x4000);
    expect(5, PciAddressMemory32, 0xe0000000, 0x10000000);
    expect(6, PciAddressIo, 0x1800, 0x100);
    expect(7, PciAddressMemory64, 0x4000000000ULL, 0x10000);
    expect(8, PciAddressMemory32, 0x80001000, 0x1000);
    end(9, OS_ENOENT);
    assert(g_warnings == 0 && g_errors == 0);
}

// Lengths that do not match, and ranges at the edges.
static void lengths(void)
{
    reset(1);
    address(0, ACPI_MEMORY_RANGE, 0x10000000, 0x1000ffff, 0x1000);   // The maximum is larger.
    address(0, ACPI_MEMORY_RANGE, 0x20000000, 0x20000fff, 0x10000);  // The length is larger.
    address(0, ACPI_MEMORY_RANGE, 0x30000000, 0, 0x1000);            // No maximum.
    address(0, ACPI_MEMORY_RANGE, 0x40000000, 0x4fffffff, 0);        // Not used.
    fixed(0, 0x50000000, 0);                                         // Not used.
    address(0, ACPI_MEMORY_RANGE, 0xfffffffffffff000ULL, UINT64_MAX, 0x1000);
    address(0, ACPI_MEMORY_RANGE, 0xfffffffffffff000ULL, UINT64_MAX, 0x2000);
    address(0, ACPI_MEMORY_RANGE, 0, UINT64_MAX, 1);
    address(0, ACPI_MEMORY_RANGE, 0xfffff000, 0xffffffff, 0x1000);
    address(0, ACPI_MEMORY_RANGE, 0xfffff000, 0x100000000ULL, 0x1001);
    AcpiPciReadMotherboard();
    expect(0, PciAddressMemory32, 0x10000000, 0x10000);
    expect(1, PciAddressMemory32, 0x20000000, 0x10000);
    expect(2, PciAddressMemory32, 0x30000000, 0x1000);
    expect(3, PciAddressMemory64, 0xfffffffffffff000ULL, 0x1000);
    expect(4, PciAddressMemory64, 0xfffffffffffff000ULL, 0x1000);
    expect(5, PciAddressMemory64, 0, UINT64_MAX);
    expect(6, PciAddressMemory32, 0xfffff000, 0x1000);
    expect(7, PciAddressMemory64, 0xfffff000, 0x1001);
    end(8, OS_ENOENT);
}

// A device that fails costs its own ranges, whether it comes first or last.
static void failures(void)
{
    // Nothing was scanned yet.
    reset(0); end(0, OS_ENOENT);
    // Neither ID is in the namespace.
    reset(1); g_devices[0].Id = "PNP0C0F"; fixed(0, 0x1000, 0x1000); AcpiPciReadMotherboard(); end(0, OS_ENOENT);

    for (unsigned int bad = 0; bad < 2; bad++) {
        reset(2);
        fixed(0, 0x10000000, 0x1000); fixed(1, 0x20000000, 0x1000);
        g_devices[bad].CrsStatus = AE_NOT_FOUND;
        AcpiPciReadMotherboard();
        expect(0, PciAddressMemory32, bad == 0 ? 0x20000000 : 0x10000000, 0x1000); end(1, OS_ENOENT);
        assert(g_warnings == 1 && g_errors == 0 && strstr(g_log, bad == 0 ? "\\_SB_.MB00" : "\\_SB_.MB01"));

        // A list that breaks off keeps what was read.
        reset(2);
        fixed(0, 0x10000000, 0x1000); fixed(1, 0x20000000, 0x1000);
        g_devices[bad].WalkStatus = AE_BAD_DATA;
        AcpiPciReadMotherboard();
        expect(0, PciAddressMemory32, 0x10000000, 0x1000); expect(1, PciAddressMemory32, 0x20000000, 0x1000);
        end(2, OS_ENOENT); assert(g_warnings == 1);

        // So does one descriptor that can't be read.
        reset(2);
        if (bad == 0) add(0, ACPI_RESOURCE_TYPE_ADDRESS16);
        fixed(0, 0x10000000, 0x1000);
        if (bad == 1) add(0, ACPI_RESOURCE_TYPE_ADDRESS16);
        fixed(1, 0x20000000, 0x1000);
        AcpiPciReadMotherboard();
        expect(0, PciAddressMemory32, 0x10000000, 0x1000); expect(1, PciAddressMemory32, 0x20000000, 0x1000);
        end(2, OS_ENOENT); assert(g_warnings == 1 && strstr(g_log, "\\_SB_.MB00"));
    }

    // A device without _CRS uses no addresses, which is no fault.
    reset(2); g_devices[0].NoCrs = 1; fixed(1, 0x20000000, 0x1000); AcpiPciReadMotherboard();
    expect(0, PciAddressMemory32, 0x20000000, 0x1000); end(1, OS_ENOENT); assert(g_warnings == 0);
    // Both IDs are read, PNP0C01 first.
    reset(2); g_devices[1].Id = "PNP0C01"; fixed(0, 0x10000000, 0x1000); fixed(1, 0x20000000, 0x1000);
    AcpiPciReadMotherboard(); expect(0, PciAddressMemory32, 0x20000000, 0x1000);
    expect(1, PciAddressMemory32, 0x10000000, 0x1000); end(2, OS_ENOENT);
}

// The list grows past its first size, and a lack of memory rejects all of it.
static void memory(void)
{
    for (unsigned int fail = 0; fail < 3; fail++) {
        reset(2);
        for (unsigned int i = 0; i < 40; i++) fixed(0, 0x10000000 + i * 0x10000, 0x1000);
        fixed(1, 0x20000000, 0x1000);
        g_failRealloc = fail;
        AcpiPciReadMotherboard();
        if (fail != 0) {
            assert(g_ranges == NULL && g_errors == 2);
            end(0, OS_EOOM);
            continue;
        }
        assert(g_reallocs == 3);
        for (unsigned int i = 0; i < 40; i++) expect(i, PciAddressMemory32, 0x10000000 + i * 0x10000, 0x1000);
        expect(40, PciAddressMemory32, 0x20000000, 0x1000); end(41, OS_ENOENT);
    }
    reset(2); g_devices[0].CrsStatus = AE_NO_MEMORY; fixed(1, 0x20000000, 0x1000); AcpiPciReadMotherboard();
    end(0, OS_EOOM); assert(g_errors == 1);
}

int main(void)
{
    descriptors();
    lengths();
    failures();
    memory();
    reset(0);
    puts("ACPI motherboard ranges: PASS");
    return 0;
}
