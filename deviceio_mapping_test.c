#include <arch/cpu.h>
#include <arch/firmware.h>
#include <os/osdefs.h>
#include <ds/list.h>
// The host-only libds initializer includes a trailing semicolon; use its value
// here so the real kernel file's static list initializer is valid C.
#undef SYNC_INIT
#define SYNC_INIT { 0 }
#include "../kernel/deviceio.c"
#ifdef TEST_X86_CLASSIFIER
// The real x86 classifier under another name. The fake classifier below
// passes its calls on to it while g_realClassifier is set.
#define ArchFirmwareClassifyMemory __X86ClassifyMemory
#include "../kernel/arch/x86/memory/memory-map.c"
#undef ArchFirmwareClassifyMemory
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static DeviceIOEntry_t g_entry;
static struct MemorySpaceMapOptions g_options;
static unsigned int g_maps;
static int g_mapFailure;
static int g_allocationFailure;
static int g_unmapFailure;
static unsigned int g_allocations;
static uintptr_t g_nextMapping = 0x8000;
static uintptr_t g_unmapped;

// The answer of the fake classifier, and what it was asked. A registration
// test sets the answer, registers a range and checks the warning count.
static FirmwareMemoryClassification_t g_classification;
static oserr_t      g_classifyResult;
static unsigned int g_classifyCalls;
static uint64_t     g_classifyPhysical;
static size_t       g_classifyLength;
static unsigned int g_refusalWarnings;
static unsigned int g_registered;
static uuid_t       g_nextHandle = 300;

int
list_cmp_default(
    _In_ void* elementKey,
    _In_ void* key)
{
    (void)elementKey;
    (void)key;
    // The mapping fixture resolves entries through list_find_value below.
    abort();
}

void*
kmalloc(size_t length)
{
    if (g_allocationFailure) {
        return NULL;
    }
    g_allocations++;
    return malloc(length);
}

void
kfree(void* allocation)
{
    CHECK(g_allocations != 0);
    g_allocations--;
    free(allocation);
}

oserr_t
MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    CHECK(space == NULL && length == 0x2008);
    if (g_unmapFailure) {
        return OS_EUNKNOWN;
    }
    g_unmapped = address;
    return OS_EOK;
}

void*
list_find_value(list_t* list, void* key)
{
    CHECK(list == &g_ioSpaces);
    return (uintptr_t)key == 77 ? &g_entry : NULL;
}

MemorySpace_t*
GetCurrentMemorySpace(void)
{
    return NULL;
}

uuid_t
GetCurrentMemorySpaceHandle(void)
{
    // The owner AcquireSystemDeviceIo records for the calling process.
    return 5;
}

uuid_t
ArchProcessorCoreId(void)
{
    return 0;
}

oserr_t
ArchIoSetAccess(uuid_t coreId, MemorySpace_t* memorySpace, uint16_t port, int enable)
{
    // Only port windows use this, and the cases acquire memory windows.
    (void)coreId;
    (void)memorySpace;
    (void)port;
    (void)enable;
    abort();
}

// The last warning of RegisterSystemDeviceIo, as the log would show it.
static char g_lastWarning[512];

// Counts the warnings of RegisterSystemDeviceIo, as each refusal must log one,
// and keeps the text of the last one.
void
LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_WARNING && strstr(format, "RegisterSystemDeviceIo:") == format) {
        g_refusalWarnings++;
        va_start(arguments, format);
        vsnprintf(g_lastWarning, sizeof(g_lastWarning), format, arguments);
        va_end(arguments);
    }
}

#ifdef TEST_X86_CLASSIFIER
static int g_realClassifier;
#endif

oserr_t
ArchFirmwareClassifyMemory(uint64_t physical, size_t length, FirmwareMemoryClassification_t* classificationOut)
{
    g_classifyCalls++;
    g_classifyPhysical = physical;
    g_classifyLength = length;
#ifdef TEST_X86_CLASSIFIER
    if (g_realClassifier) {
        return __X86ClassifyMemory(physical, length, classificationOut);
    }
#endif
    *classificationOut = g_classification;
    return g_classifyResult;
}

Thread_t*
ThreadCurrentForCore(uuid_t coreId)
{
    (void)coreId;
    return NULL;
}

const char*
ThreadName(Thread_t* thread)
{
    (void)thread;
    return "deviced";
}

uuid_t
ThreadHandle(Thread_t* thread)
{
    (void)thread;
    return 9;
}

// Only the handle destructor removes entries, and the tests never run it.
int
list_remove(list_t* list, element_t* element)
{
    (void)list;
    (void)element;
    abort();
}

// The registry of the registration tests starts empty, so no overlap is found.
void
list_enumerate(list_t* list, int (*callback)(int, element_t*, void*), void* context)
{
    CHECK(list == &g_ioSpaces);
    (void)callback;
    (void)context;
}

int
list_append(list_t* list, element_t* element)
{
    DeviceIOEntry_t* entry = element->value;

    // The entry holds the checked range under the handle the caller got.
    CHECK(list == &g_ioSpaces);
    CHECK(entry->Io.Id == g_nextHandle - 1 && entry->Owner == UUID_INVALID);
    CHECK(entry->Io.Type != DeviceIoMemoryBased || entry->Io.Access.Memory.PhysicalBase == g_classifyPhysical +
          entry->Io.Access.Memory.PhysicalBase % 4096);
    g_registered++;
    kfree(element->value);
    return OS_EOK;
}

uuid_t
CreateHandle(HandleType_t type, HandleDestructorFn grantCleanup, HandleDestructorFn globalCleanup, void* resource)
{
    (void)type;
    (void)grantCleanup;
    (void)globalCleanup;
    (void)resource;
    return g_nextHandle++;
}

// Registers one memory range with the classifier set to answer memoryClass,
// and checks the result, the pages the classifier was asked about and the
// number of warnings. A refused range must log exactly one warning and must
// not be registered.
static void
__CheckRegistration(uintptr_t physical, size_t length, oserr_t classifyResult,
                    enum FirmwareMemoryClass memoryClass, oserr_t expected,
                    uint64_t askedPhysical, size_t askedLength)
{
    DeviceIo_t   io = { 0 };
    unsigned int warnings = g_refusalWarnings;
    unsigned int registered = g_registered;
    unsigned int calls = g_classifyCalls;

    io.Type = DeviceIoMemoryBased;
    io.Access.Memory.PhysicalBase = physical;
    io.Access.Memory.Length = length;
    g_classifyResult = classifyResult;
    g_classification.Class = memoryClass;
    CHECK(RegisterSystemDeviceIo(&io) == expected);
    CHECK(g_classifyCalls == calls + 1);
    CHECK(g_classifyPhysical == askedPhysical && g_classifyLength == askedLength);
    if (expected == OS_EOK) {
        CHECK(g_refusalWarnings == warnings && g_registered == registered + 1);
        CHECK(io.Id != UUID_INVALID);
    } else {
        CHECK(g_refusalWarnings == warnings + 1 && g_registered == registered);
    }
}

// The RAM check of RegisterSystemDeviceIo. Only a range the classifier calls
// device registers is registered. RAM of either kind, a range the classifier
// refuses (for example a mix of RAM and registers) and a broken range are
// refused with one warning. Port ranges are never classified.
static void
__TestRegistrationRamCheck(void)
{
    DeviceIo_t   io = { 0 };
    unsigned int calls;
    unsigned int warnings;

    // Device registers, a window inside a page: the whole page is asked about.
    __CheckRegistration(0xfe00b880, 0x40, OS_EOK, FirmwareMemoryClassDevice, OS_EOK, 0xfe00b000, 0x1000);
    // A range that ends in the next page asks about both pages.
    __CheckRegistration(0x40000ff8, 0x10, OS_EOK, FirmwareMemoryClassDevice, OS_EOK, 0x40000000, 0x2000);

    // RAM of the kernel and firmware RAM are refused.
    __CheckRegistration(0x80000000, 0x1000, OS_EOK, FirmwareMemoryClassKernelRam, OS_EPERMISSIONS,
                        0x80000000, 0x1000);
    __CheckRegistration(0x81d20000, 0x210, OS_EOK, FirmwareMemoryClassFirmwareRam, OS_EPERMISSIONS,
                        0x81d20000, 0x1000);
    // The listed entry is printed for a listed answer.
    g_classification.Listing = FirmwareMemoryVisibilityMemoryMap;
    g_classification.EntryAddress = 0x81d20000;
    g_classification.EntryType = 0;
    g_classification.EntryAttributes = 0x8;
    __CheckRegistration(0x81d20000, 0x210, OS_EOK, FirmwareMemoryClassFirmwareRam, OS_EPERMISSIONS,
                        0x81d20000, 0x1000);
    g_classification.Listing = FirmwareMemoryVisibilityNone;

    // A range the classifier refuses, such as RAM next to registers.
    __CheckRegistration(0x40000000, 0x2000, OS_ENOTSUPPORTED, FirmwareMemoryClassDevice, OS_EPERMISSIONS,
                        0x40000000, 0x2000);

    // Empty and wrapping ranges are refused before the classifier is asked.
    calls = g_classifyCalls;
    warnings = g_refusalWarnings;
    io.Type = DeviceIoMemoryBased;
    io.Access.Memory.PhysicalBase = 0;
    io.Access.Memory.Length = 0;
    CHECK(RegisterSystemDeviceIo(&io) == OS_EINVALPARAMS);
    io.Access.Memory.PhysicalBase = UINTPTR_MAX - 7;
    io.Access.Memory.Length = 9;
    CHECK(RegisterSystemDeviceIo(&io) == OS_EINVALPARAMS);
    // The range fits, but its length in whole pages does not fit a size_t.
    io.Access.Memory.PhysicalBase = 0;
    io.Access.Memory.Length = SIZE_MAX;
    CHECK(RegisterSystemDeviceIo(&io) == OS_EINVALPARAMS);
    CHECK(g_classifyCalls == calls && g_refusalWarnings == warnings + 3);
    CHECK(g_registered == 2);

    // Port ranges are not memory and are never classified.
    calls = g_classifyCalls;
    io.Type = DeviceIoPortBased;
    io.Access.Port.Base = 0x60;
    io.Access.Port.Length = 1;
    CHECK(RegisterSystemDeviceIo(&io) == OS_EOK && g_classifyCalls == calls);
    CHECK(RegisterSystemDeviceIo(NULL) == OS_EINVALPARAMS);
    CHECK(g_allocations == 0);
}

size_t
GetMemorySpacePageSize(void)
{
    return 4096;
}

oserr_t
MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* mapping)
{
    CHECK(space == NULL);
    g_maps++;
    g_options = *options;
    if (g_mapFailure) {
        return OS_EOOM;
    }
    *mapping = g_nextMapping;
    return OS_EOK;
}

#ifdef TEST_X86_CLASSIFIER
#define TEST_RAM_ATTRIBUTES  (VBOOT_MEMORY_UC | VBOOT_MEMORY_WC | VBOOT_MEMORY_WT | VBOOT_MEMORY_WB)
#define TEST_MMIO_ATTRIBUTES (VBOOT_MEMORY_UC | VBOOT_MEMORY_RUNTIME)

// The memory map the UEFI loader gives on QEMU q35 with OVMF and 1 GiB of RAM,
// shortened. OVMF lists the PCI configuration window (MCFG) and the flash as
// MMIO, which the loader passes on as Reserved.
static struct VBootMemoryEntry g_q35Uefi[] = {
    { VBootMemoryType_Available, 0x0, 0, 0xA0000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Available, 0x100000, 0, 0x700000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_NVS, 0x800000, 0, 0x8000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Firmware, 0x900000, 0, 0x100000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Available, 0x1000000, 0, 0x3E000000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_ACPI, 0x3F000000, 0, 0x10000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_NVS, 0x3FF00000, 0, 0x100000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Reserved, 0xB0000000, 0, 0x10000000, TEST_MMIO_ATTRIBUTES },
    { VBootMemoryType_Reserved, 0xFFC00000, 0, 0x400000, TEST_MMIO_ATTRIBUTES },
};

// The memory map the BIOS loader gives on QEMU q35 with SeaBIOS and 1 GiB of
// RAM. SeaBIOS lists the PCI configuration window and the chipset registers
// at 0xFED1C000 as E820 reserved. The entry size is left at 0.
static struct VBootMemoryEntry g_q35Bios[] = {
    { VBootMemoryType_Available, 0x0, 0, 0x9000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Reclaim, 0x9000, 0, 0x1000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Available, 0xA000, 0, 0x95C00, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Reserved, 0x9FC00, 0, 0x400, 0 },
    { VBootMemoryType_Reserved, 0xF0000, 0, 0x10000, 0 },
    { VBootMemoryType_Firmware, 0x100000, 0, 0x100000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Available, 0x200000, 0, 0x3FDE0000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Reserved, 0x3FFE0000, 0, 0x20000, 0 },
    { VBootMemoryType_Reserved, 0xB0000000, 0, 0x10000000, 0 },
    { VBootMemoryType_Reserved, 0xFED1C000, 0, 0x4000, 0 },
    { VBootMemoryType_Reserved, 0xFEFFC000, 0, 0x4000, 0 },
    { VBootMemoryType_Reserved, 0xFFFC0000, 0, 0x40000, 0 },
};

// Registers one memory range through the real x86 classifier. A refusal must
// log one warning that holds each text in the NULL-terminated list.
static void
__CheckX86Registration(uintptr_t physical, size_t length, oserr_t expected, const char* const* texts)
{
    DeviceIo_t   io = { 0 };
    unsigned int warnings = g_refusalWarnings;
    unsigned int registered = g_registered;

    io.Type = DeviceIoMemoryBased;
    io.Access.Memory.PhysicalBase = physical;
    io.Access.Memory.Length = length;
    CHECK(RegisterSystemDeviceIo(&io) == expected);
    if (expected == OS_EOK) {
        CHECK(g_refusalWarnings == warnings && g_registered == registered + 1);
        return;
    }
    CHECK(g_refusalWarnings == warnings + 1 && g_registered == registered);
    for (; texts != NULL && *texts != NULL; texts++) {
        if (strstr(g_lastWarning, *texts) == NULL) {
            printf("missing \"%s\" in: %s\n", *texts, g_lastWarning);
            exit(1);
        }
    }
}

// The ranges deviced registers on q35, through the real x86 classifier with
// the UEFI and the BIOS map: the PCI configuration window from MCFG, PCI BARs
// in the 32-bit and the 64-bit window, and the legacy VGA window. All are
// device registers. RAM of either kind is refused, and the warning names the
// class and the memory map entry.
static void
__TestX86Registrations(void)
{
    struct VBoot boot = { 0 };
    // Page 0 is never handed out (X86_FIRMWARE_PAGE_END), so it is firmware
    // RAM, and page 1 of the same entry is kernel RAM.
    static const char* const firmwareRamAtZero[] = {
        "refused 0x0 (0x1000 bytes)", "the range is firmware RAM (0)", "memory map entry at 0x0 type 4 attributes 0xf",
        NULL
    };
    static const char* const kernelRamAtPageOne[] = {
        "refused 0x1000 (0x1000 bytes)", "the range is kernel RAM (0)",
        "memory map entry at 0x1000 type 4 attributes 0xf", NULL
    };
    static const char* const tables[] = {
        "the range is firmware RAM (0)", "memory map entry at 0x3f000000 type 2", NULL
    };
    static const char* const romArea[] = {
        "refused 0xc0000 (0x8000 bytes)", "the range is firmware RAM (0), not in the memory map", NULL
    };
    static const char* const kernelImage[] = {
        "the range is kernel RAM (0)", "memory map entry at 0x100000 type 1 attributes 0xf", NULL
    };
    static const char* const nvsAfterGap[] = {
        "the range is firmware RAM (0)", "memory map entry at 0x3ff00000 type 3", NULL
    };
    static const char* const ebdaPage[] = {
        "refused 0x9fc00 (0x400 bytes)", "the range is kernel RAM (0)", "memory map entry at 0x9f000 type 4", NULL
    };

    g_realClassifier = 1;
    boot.Memory.NumberOfEntries = sizeof(g_q35Uefi) / sizeof(g_q35Uefi[0]);
    boot.Memory.EntrySize = sizeof(struct VBootMemoryEntry);
    boot.Memory.Entries = (uintptr_t)g_q35Uefi;
    CHECK(X86MemoryMapSave(&boot) == OS_EOK);
    __CheckX86Registration(0xB0000000, 0x10000000, OS_EOK, NULL);  // PCI configuration (MCFG)
    __CheckX86Registration(0x80000000, 0x1000000, OS_EOK, NULL);   // VGA framebuffer BAR
    __CheckX86Registration(0x81000000, 0x1000, OS_EOK, NULL);      // a register BAR
    __CheckX86Registration(0x800000000ULL, 0x4000, OS_EOK, NULL);  // a 64-bit BAR
    __CheckX86Registration(0xFEBD1000, 0x1000, OS_EOK, NULL);      // a BAR below the I/O APIC
    __CheckX86Registration(0xA0000, 0x20000, OS_EOK, NULL);        // legacy VGA window
    __CheckX86Registration(0x0, 0x1000, OS_EPERMISSIONS, firmwareRamAtZero);
    __CheckX86Registration(0x1000, 0x1000, OS_EPERMISSIONS, kernelRamAtPageOne);
    __CheckX86Registration(0x3F000000, 0x1000, OS_EPERMISSIONS, tables);
    __CheckX86Registration(0xC0000, 0x8000, OS_EPERMISSIONS, romArea);
    // Registers followed by NVS: the later, more protected piece decides.
    __CheckX86Registration(0x3FEFF000, 0x2000, OS_EPERMISSIONS, nvsAfterGap);

    boot.Memory.NumberOfEntries = sizeof(g_q35Bios) / sizeof(g_q35Bios[0]);
    boot.Memory.EntrySize = 0;
    boot.Memory.Entries = (uintptr_t)g_q35Bios;
    CHECK(X86MemoryMapSave(&boot) == OS_EOK);
    __CheckX86Registration(0xB0000000, 0x10000000, OS_EOK, NULL);
    __CheckX86Registration(0xC0000000, 0x1000000, OS_EOK, NULL);
    __CheckX86Registration(0xFEBF0000, 0x1000, OS_EOK, NULL);
    __CheckX86Registration(0xFED1C000, 0x4000, OS_EOK, NULL);      // chipset registers, E820 reserved
    __CheckX86Registration(0x100000, 0x1000, OS_EPERMISSIONS, kernelImage);
    __CheckX86Registration(0x9FC00, 0x400, OS_EPERMISSIONS, ebdaPage);
    g_realClassifier = 0;
    CHECK(g_allocations == 0);
}
#endif

int
main(void)
{
    uintptr_t mapping = 0;
    unsigned int maps;
    DeviceIo_t* first;
    DeviceIo_t* second;

    g_entry.Io.Type = DeviceIoMemoryBased;
    g_entry.Io.Access.Memory.PhysicalBase = 0x40000008;
    g_entry.Io.Access.Memory.Length = 0x2000;
    g_entry.Owner = 123;
    g_entry.MappedAddress = 0x9000;
    CHECK(MapSystemDeviceIo(77, 0x120, 64, &mapping) == OS_EOK);
    CHECK(mapping == 0x8128 && g_options.PhysicalStart == 0x40000000);
    CHECK(g_options.Length == 0x168);
    CHECK(g_options.Flags == (MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_NOCACHE |
        MAPPING_DEVICE | MAPPING_PERSISTENT));
    CHECK(g_options.PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_PROCESS));
    CHECK(g_entry.Owner == 123 && g_entry.MappedAddress == 0x9000);
    CHECK(MapSystemDeviceIo(77, 0x1fff, 1, &mapping) == OS_EOK);
    CHECK(g_options.PhysicalStart == 0x40002000 && g_options.Length == 8);
    CHECK(mapping == 0x8007);

    maps = g_maps;
    CHECK(MapSystemDeviceIo(78, 0, 1, &mapping) == OS_ENOENT);
    CHECK(MapSystemDeviceIo(77, 0, 0, &mapping) == OS_EINVALPARAMS);
    CHECK(MapSystemDeviceIo(77, 0x2000, 1, &mapping) == OS_EINVALPARAMS);
    CHECK(MapSystemDeviceIo(77, 0x1fff, 2, &mapping) == OS_EINVALPARAMS);
    CHECK(MapSystemDeviceIo(77, 1, SIZE_MAX, &mapping) == OS_EINVALPARAMS);
    g_entry.Io.Type = DeviceIoPortBased;
    CHECK(MapSystemDeviceIo(77, 0, 1, &mapping) == OS_ENOTSUPPORTED);
    g_entry.Io.Type = DeviceIoMemoryBased;
    g_entry.Io.Access.Memory.PhysicalBase = UINTPTR_MAX - 7;
    CHECK(MapSystemDeviceIo(77, 8, 1, &mapping) == OS_EOVERFLOW);
    CHECK(MapSystemDeviceIo(77, 0, 9, &mapping) == OS_EOVERFLOW);
    g_entry.Io.Access.Memory.PhysicalBase = 0;
    g_entry.Io.Access.Memory.Length = SIZE_MAX;
    CHECK(MapSystemDeviceIo(77, 0, SIZE_MAX, &mapping) == OS_EOVERFLOW);
    if (SIZE_MAX / 4096 > INT_MAX) {
        CHECK(MapSystemDeviceIo(77, 0, (size_t)INT_MAX * 4096 + 1, &mapping) == OS_EOVERFLOW);
    }
    CHECK(g_maps == maps);

    g_mapFailure = 1;
    mapping = 1234;
    CHECK(MapSystemDeviceIo(77, 0, 64, &mapping) == OS_EOOM);
    CHECK(mapping == 1234 && g_entry.Owner == 123 && g_entry.MappedAddress == 0x9000);
    g_mapFailure = 0;
    g_entry.Owner = UUID_INVALID;
    CHECK(MapSystemDeviceIo(77, 0, 64, &mapping) == OS_EOK);
    CHECK(g_entry.Owner == UUID_INVALID && g_entry.MappedAddress == 0x9000);

    g_entry.Io.Id = 77;
    g_entry.Io.Access.Memory.PhysicalBase = 0x40000008;
    g_entry.Io.Access.Memory.Length = 0x2000;
    g_entry.Io.Access.Memory.VirtualBase = 0x123000;
    g_allocationFailure = 1;
    CHECK(CreateKernelSystemDeviceIo(&g_entry.Io, &first) == OS_EOOM && first == NULL);
    g_allocationFailure = 0;
    g_mapFailure = 1;
    CHECK(CreateKernelSystemDeviceIo(&g_entry.Io, &first) == OS_EOOM && first == NULL);
    CHECK(g_allocations == 0);
    g_mapFailure = 0;
    CHECK(CreateKernelSystemDeviceIo(&g_entry.Io, &first) == OS_EOK);
    CHECK(first != &g_entry.Io && first->Access.Memory.VirtualBase == 0x8008);
    CHECK(g_options.PhysicalStart == 0x40000000 && g_options.Length == 0x2008);
    CHECK(g_options.PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL));
    CHECK(g_options.Flags == (MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_DEVICE | MAPPING_PERSISTENT));
    g_nextMapping = 0x10000;
    CHECK(CreateKernelSystemDeviceIo(&g_entry.Io, &second) == OS_EOK);
    CHECK(second != first && second != &g_entry.Io && second->Access.Memory.VirtualBase == 0x10008);
    CHECK(g_entry.Io.Access.Memory.VirtualBase == 0x123000);
    CHECK(ReleaseKernelSystemDeviceIo(first) == OS_EOK && g_unmapped == 0x8000);
    CHECK(second->Access.Memory.VirtualBase == 0x10008 && g_allocations == 1);
    g_unmapFailure = 1;
    CHECK(ReleaseKernelSystemDeviceIo(second) == OS_EUNKNOWN);
    CHECK(second->Access.Memory.VirtualBase == 0x10008 && g_allocations == 1);
    g_unmapFailure = 0;
    CHECK(ReleaseKernelSystemDeviceIo(second) == OS_EOK && g_unmapped == 0x10000);
    CHECK(g_allocations == 0 && g_entry.Io.Access.Memory.VirtualBase == 0x123000);
    g_entry.Io.Type = DeviceIoPortBased;
    CHECK(CreateKernelSystemDeviceIo(&g_entry.Io, &first) == OS_EOK);
    CHECK(first->Type == DeviceIoPortBased && first != &g_entry.Io);
    CHECK(ReleaseKernelSystemDeviceIo(first) == OS_EOK && g_allocations == 0);

    // A driver's exclusive window that does not start on a page, like the
    // Raspberry Pi 4 mailbox at 0xfe00b880. The page start is mapped, and the
    // driver gets the address of its first register inside that page.
    {
        DeviceIo_t window = { 0 };
        g_entry.Io.Type = DeviceIoMemoryBased;
        g_entry.Io.Access.Memory.PhysicalBase = 0xfe00b880;
        g_entry.Io.Access.Memory.Length = 0x40;
        g_entry.Owner = UUID_INVALID;
        g_nextMapping = 0x8100018000;
        window.Id = 77;
        CHECK(AcquireSystemDeviceIo(&window) == OS_EOK);
        CHECK(g_options.PhysicalStart == 0xfe00b000 && g_options.Length == 0x8c0);
        CHECK(g_options.Flags == (MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_NOCACHE |
            MAPPING_DEVICE | MAPPING_PERSISTENT));
        CHECK(window.Access.Memory.VirtualBase == 0x8100018880);
        CHECK(g_entry.MappedAddress == 0x8100018880 && g_entry.Owner == 5);
    }
    __TestRegistrationRamCheck();
#ifdef TEST_X86_CLASSIFIER
    __TestX86Registrations();
    puts("Device IO registration with the x86 classifier: q35 registers accepted, RAM refused and logged passed");
#endif
    puts("MMIO mapping: bounds, overflow, page offset, map failure and exclusive owner preservation passed");
    puts("MMIO acquire: a window inside a page maps from the page start passed");
    puts("Interrupt IO: independent binding mappings, allocation/map failures and retryable unmap passed");
    puts("Device IO registration: RAM, firmware RAM, refused and broken ranges refused, registers accepted passed");
    return 0;
}
