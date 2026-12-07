// Link the production OSL and architecture policy against a page-map backend.
// The fixture distinguishes cached RAM, DMA RAM, holes and device mappings.
// On ARM64 the real Arm64GetRangeContent (common/device.c) asks this backend
// for each page. The fixture also holds a page of RAM right below the end of
// the identity window. Nothing at or above that end is RAM, and the lookup
// must not ask for it. On ARM64 the fixture also has a loader memory map,
// which the real Arm64BootMemorySaveMap (common/boot-memory.c) saves the way
// the kernel does. ArchFirmwareClassifyMemory reads it for ranges that the
// page tables do not hold as RAM. On x86 the real X86MemoryMapSave copies a
// BIOS-style map, and every range must still be mapped non-cached, whatever
// its class.
#include <acpi.h>
#include <arch/mmu.h>
#include <machine.h>
#include <memoryspace.h>
#include <log.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef TEST_ARM64
#include "../../kernel/arch/aarch64/common/boot-memory.h"
#include "../../kernel/arch/aarch64/common/device.h"
#include "../../kernel/arch/aarch64/common/private.h"
#else
#include <arch/x86/memory-map.h>
#endif

// Physical pages of the fixture: four low pages, and on ARM64 the last page
// below the identity limit.
#define TEST_PAGE_COUNT 4
#define TEST_LOW_BASE   0x10000ULL
#ifdef TEST_ARM64
#define TEST_TOP_PAGE   ((uint64_t)ARM64_BOOT_IDENTITY_LIMIT - 4096)
#endif

// What the lookup should do when g_failLookup is set.
enum TestLookupFailure {
    TestLookupWorks,
    TestLookupError,
    TestLookupNoPages
};

static SystemMachine_t g_machine;
static unsigned int g_pages[TEST_PAGE_COUNT];
static unsigned int g_topPage;
static unsigned int g_maps;
static unsigned int g_unmaps;
static unsigned int g_lookupErrorsLogged;
static unsigned int g_mapWarningsLogged;
static unsigned int g_registerWarningsLogged;
static unsigned int g_registerErrorsLogged;
static int g_failMap;
static enum TestLookupFailure g_failLookup;
static struct MemorySpaceMapOptions g_options;
// The virtual address MemorySpaceMap returns. The register tests point it at
// g_registerPage, so the accesses of AcpiOsReadMemory and AcpiOsWriteMemory
// land in host memory.
static vaddr_t g_mapBase = 0x40000000;
static _Alignas(4096) uint8_t g_registerPage[4096];

SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_machine.SystemSpace; }
size_t GetMemorySpacePageSize(void) { return 4096; }

// Counts the error lines of the range lookup, so a test can check that a
// failed page table lookup is logged. Also counts the warnings of the mapping
// hook, as each refusal that comes from the memory map must log one.
void
LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    if (level == OSSYSLOGLEVEL_ERROR && strstr(format, "Arm64GetRangeContent:") == format) {
        g_lookupErrorsLogged++;
    }
    if (level == OSSYSLOGLEVEL_WARNING && strstr(format, "ArchFirmwareClassifyMemory:") == format) {
        g_mapWarningsLogged++;
    }
    if (level == OSSYSLOGLEVEL_WARNING && strstr(format, "ACPI register:") == format) {
        g_registerWarningsLogged++;
    }
    if (level == OSSYSLOGLEVEL_ERROR && strstr(format, "ACPI register:") == format) {
        g_registerErrorsLogged++;
    }
}

oserr_t
ArchMmuGetPageAttributes(MemorySpace_t* space, vaddr_t address, int count,
                        unsigned int* attributes, int* retrieved)
{
    assert(space == &g_machine.SystemSpace && count == 1);
    assert(!(address & 4095));
    *attributes = 0;
#ifdef TEST_ARM64
    // All RAM is identity mapped below ARM64_BOOT_IDENTITY_LIMIT. An address
    // from there up would be a user address, so a lookup there is a bug in
    // the lookup.
    assert(address < ARM64_BOOT_IDENTITY_LIMIT);
    if (address == TEST_TOP_PAGE) {
        *attributes = g_topPage;
    }
#endif
    if (address >= TEST_LOW_BASE && address < TEST_LOW_BASE + TEST_PAGE_COUNT * 4096) {
        *attributes = g_pages[(address - TEST_LOW_BASE) / 4096];
    }
    if (g_failLookup == TestLookupNoPages) {
        *attributes = 0;
        *retrieved = 0;
        return OS_EOK;
    }
    *retrieved = 1;
    return g_failLookup == TestLookupError ? OS_EUNKNOWN : OS_EOK;
}

oserr_t
MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* output)
{
    assert(space == &g_machine.SystemSpace);
    g_maps++;
    g_options = *options;
    *output = g_mapBase;
    return g_failMap ? OS_EOOM : OS_EOK;
}

oserr_t
MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    assert(space == &g_machine.SystemSpace);
    assert(address == g_mapBase && length == g_options.Length);
    assert(g_options.Flags & MAPPING_PERSISTENT);
    g_unmaps++;
    return OS_EOK;
}

#ifdef TEST_ARM64
// The memory map of the fixture. None of it is RAM in the fake page map. The
// first entry is the Reserved entry of the laptop, where AML read 528 bytes
// at 0x81D20010. Entries next to each other touch.
#define TEST_LAPTOP_BASE   0x81D20000ULL // Reserved, WB, 64 KiB
#define TEST_WB_NEXT       0x81D30000ULL // Reserved, WB, touches the laptop entry
#define TEST_WC            0x81D31000ULL // Reserved, WC, touches the entry above
#define TEST_WT            0x81D40000ULL // Reserved, WT
#define TEST_UC            0x81D50000ULL // Reserved, UC only
#define TEST_NO_CACHE_BITS 0x81D60000ULL // Reserved, no cache bits
#define TEST_RP            0x81D70000ULL // Reserved, WB and RP
#define TEST_NO_MAP        0x81D80000ULL // Reserved, WB and NO_MAP
#define TEST_FIRMWARE      0x81D90000ULL // Firmware, WB and NO_MAP
#define TEST_ACPI          0x81DA0000ULL // ACPI, WB
#define TEST_WB_LAST       0x81DB0000ULL // Reserved, WB, a gap follows
#define TEST_GAP           0x81DB1000ULL // Not listed
#define TEST_WB_BEFORE_UC  0x81DC0000ULL // Reserved, WB, a UC entry follows
#define TEST_UC_AFTER_WB   0x81DC1000ULL // Reserved, UC only, touches the entry above

// The flags a Device mapping reaches MemorySpaceMap with, from both the ACPICA
// mapping and Arm64MapDevice.
#define TEST_DEVICE_FLAGS  (MAPPING_DEVICE | MAPPING_NOCACHE)

static struct VBootMemoryEntry g_mapEntries[] = {
    { VBootMemoryType_Reserved, TEST_LAPTOP_BASE, 0, 0x10000, VBOOT_MEMORY_WB | VBOOT_MEMORY_RUNTIME },
    { VBootMemoryType_Reserved, TEST_WB_NEXT, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_Reserved, TEST_WC, 0, 0x1000, VBOOT_MEMORY_WC },
    { VBootMemoryType_Reserved, TEST_WT, 0, 0x1000, VBOOT_MEMORY_WT },
    { VBootMemoryType_Reserved, TEST_UC, 0, 0x1000, VBOOT_MEMORY_UC },
    { VBootMemoryType_Reserved, TEST_NO_CACHE_BITS, 0, 0x1000, VBOOT_MEMORY_RUNTIME },
    { VBootMemoryType_Reserved, TEST_RP, 0, 0x1000, VBOOT_MEMORY_WB | VBOOT_MEMORY_RP },
    { VBootMemoryType_Reserved, TEST_NO_MAP, 0, 0x1000, VBOOT_MEMORY_WB | VBOOT_MEMORY_NO_MAP },
    { VBootMemoryType_Firmware, TEST_FIRMWARE, 0, 0x1000, VBOOT_MEMORY_WB | VBOOT_MEMORY_NO_MAP },
    { VBootMemoryType_ACPI, TEST_ACPI, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_Reserved, TEST_WB_LAST, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_Reserved, TEST_WB_BEFORE_UC, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_Reserved, TEST_UC_AFTER_WB, 0, 0x1000, VBOOT_MEMORY_UC },
};

// Maps a range that the memory map allows, and checks that no warning was
// logged. The flags that reach MemorySpaceMap must be the cache flags plus
// the two the OSL always adds.
static void
__CheckMapped(uint64_t address, size_t length, unsigned int cacheFlags)
{
    unsigned int warnings = g_mapWarningsLogged;
    void*        view;

    view = AcpiOsMapMemory(address, length);
    assert(view == (void*)(uintptr_t)(0x40000000 + (address & 4095)));
    assert(g_options.PhysicalStart == (address & ~4095ULL));
    assert(g_options.Flags == (MAPPING_COMMIT | MAPPING_PERSISTENT | cacheFlags));
    assert(g_mapWarningsLogged == warnings);
    AcpiOsUnmapMemory(view, length);
}

// Checks that a range is refused with one warning and nothing mapped.
static void
__CheckRefused(uint64_t address, size_t length)
{
    unsigned int warnings = g_mapWarningsLogged;
    unsigned int maps = g_maps;

    assert(!AcpiOsMapMemory(address, length));
    assert(g_mapWarningsLogged == warnings + 1);
    assert(g_maps == maps);
}

// Firmware memory that the page tables do not hold as RAM. Before the map is
// saved, it is refused, as before the hook read the map. The kernel then
// saves the map during boot and MachineMemoryInitialize clears the map fields
// of the boot information. The hook must still read the saved map.
static void
__TestMemoryMap(void)
{
    struct VBoot* boot = &g_machine.BootInformation;

    __CheckRefused(TEST_LAPTOP_BASE + 0x10, 528);

    *boot = (struct VBoot){ .Magic = VBOOT_MAGIC, .Version = VBOOT_VERSION,
        .Memory = { sizeof(g_mapEntries) / sizeof(g_mapEntries[0]), sizeof(g_mapEntries[0]),
                    (uintptr_t)g_mapEntries } };
    // The host addresses of the entries lie above the real identity window,
    // so the map is checked against the whole address space.
    assert(Arm64ValidateBootMemory(boot, UINT64_MAX) == OS_EOK);
    assert(Arm64BootMemorySaveMap(boot) == OS_EOK);
    boot->Memory.NumberOfEntries = 0;
    boot->Memory.Entries = 0;

    // The laptop access, cached as the map gives write-back.
    __CheckMapped(TEST_LAPTOP_BASE + 0x10, 528, 0);
    assert(g_options.Length == 4096);

    // Write-combining and write-through memory is mapped non-cached.
    __CheckMapped(TEST_WC + 0x20, 8, MAPPING_NOCACHE);
    __CheckMapped(TEST_WT, 4096, MAPPING_NOCACHE);

    // Device registers: Reserved with only UC, Reserved without cache bits,
    // and a gap in the map.
    __CheckMapped(TEST_UC, 4, TEST_DEVICE_FLAGS);
    __CheckMapped(TEST_NO_CACHE_BITS, 4, TEST_DEVICE_FLAGS);
    __CheckMapped(TEST_GAP, 4, TEST_DEVICE_FLAGS);

    // Read-protected, NO_MAP and types other than Reserved.
    __CheckRefused(TEST_RP, 4);
    __CheckRefused(TEST_NO_MAP, 4);
    __CheckRefused(TEST_FIRMWARE, 4);
    __CheckRefused(TEST_ACPI, 4);

    // Ranges across touching entries. Two write-back entries share one
    // mapping, and so do a gap and a UC entry, from either side.
    __CheckMapped(TEST_WB_NEXT - 8, 16, 0);
    assert(g_options.Length == 8192);
    __CheckMapped(TEST_UC - 8, 16, TEST_DEVICE_FLAGS);
    assert(g_options.Length == 8192);
    __CheckMapped(TEST_UC + 0xff8, 16, TEST_DEVICE_FLAGS);
    assert(g_options.Length == 8192);

    // Write-back next to write-combining, a gap or a UC entry is refused.
    __CheckRefused(TEST_WC - 8, 16);
    __CheckRefused(TEST_GAP - 8, 16);
    __CheckRefused(TEST_UC_AFTER_WB - 8, 16);
}

// Device registers that the memory map does not list, such as the PL011 UART
// of QEMU virt at 0x9000000, are mapped as Device memory. The flags must be
// the ones Arm64MapDevice uses for the same registers.
static void
__TestDeviceRegisters(void)
{
    assert(Arm64MapDevice(0x9000000, 4) == 0x40000000);
    assert(g_options.Flags == (MAPPING_COMMIT | MAPPING_PERSISTENT | TEST_DEVICE_FLAGS));

    __CheckMapped(0x9000000, 4, TEST_DEVICE_FLAGS);
    __CheckMapped(0x8000000000ULL, 4, TEST_DEVICE_FLAGS); // A hole in the fake page map.
    __CheckMapped(0x7fffffffffULL, 2, TEST_DEVICE_FLAGS); // Two pages of the hole.
    assert(g_options.Length == 8192);
}

// Nothing at or above the identity limit is RAM. The last page below it is
// mapped like any other RAM, and a range that runs from it past the limit is
// refused. Above the limit, a range that the memory map does not list is
// device registers and is mapped as Device memory.
static void
__TestTopOfWindow(void)
{
    unsigned int before;

    g_topPage = MAPPING_COMMIT;
    assert(AcpiOsMapMemory(TEST_TOP_PAGE + 0x10, 8) == (void*)0x40000010);
    assert(g_options.PhysicalStart == TEST_TOP_PAGE && g_options.Length == 4096);
    assert(!(g_options.Flags & (MAPPING_NOCACHE | MAPPING_DEVICE)));
    AcpiOsUnmapMemory((void*)0x40000010, 8);

    before = g_maps;
    assert(!AcpiOsMapMemory(TEST_TOP_PAGE + 0xff8, 16)); // RAM, then the limit.
    assert(g_maps == before);
    g_topPage = 0;

    __CheckMapped(ARM64_BOOT_IDENTITY_LIMIT, 4, TEST_DEVICE_FLAGS);
    __CheckMapped(ARM64_BOOT_IDENTITY_LIMIT + 0x10000, 4, TEST_DEVICE_FLAGS);
}
#endif

// Fills the register page with a byte pattern, so a test can tell which bytes
// an access touched.
static void
__FillRegisterPage(void)
{
    for (size_t i = 0; i < sizeof(g_registerPage); i++) {
        g_registerPage[i] = (uint8_t)(0xA0 + (i & 0x1F));
    }
}

// Reads and writes one register of each width in the page at physical. Each
// access must map the page once with the flags the mapping hook gives for it,
// touch exactly width / 8 bytes and unmap the page once.
static void
__TestRegisterWidths(uint64_t physical, unsigned int cacheFlags)
{
    static const UINT32 widths[] = { 8, 16, 32, 64 };
    unsigned int        maps;
    unsigned int        unmaps;
    UINT64              value;
    UINT64              mask;
    UINT64              expected;
    size_t              offset;
    size_t              bytes;

    g_mapBase = (vaddr_t)(uintptr_t)g_registerPage;
    for (size_t i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        bytes = widths[i] / 8;
        offset = 0x40 + bytes * 3;
        mask = widths[i] == 64 ? UINT64_MAX : ((1ULL << widths[i]) - 1);

        // A read returns exactly the bytes of the register.
        __FillRegisterPage();
        expected = 0;
        memcpy(&expected, &g_registerPage[offset], bytes);
        maps = g_maps;
        unmaps = g_unmaps;
        value = UINT64_MAX;
        assert(AcpiOsReadMemory(physical + offset, &value, widths[i]) == AE_OK);
        assert(value == expected);
        assert(g_maps == maps + 1 && g_unmaps == unmaps + 1);
        assert(g_options.PhysicalStart == physical && g_options.Length == 4096);
        assert(g_options.Flags == (MAPPING_COMMIT | MAPPING_PERSISTENT | cacheFlags));

        // A write changes only the bytes of the register, and reads back.
        __FillRegisterPage();
        assert(AcpiOsWriteMemory(physical + offset, 0x0123456789ABCDEFULL, widths[i]) == AE_OK);
        assert(g_maps == maps + 2 && g_unmaps == unmaps + 2);
        assert(g_options.Flags == (MAPPING_COMMIT | MAPPING_PERSISTENT | cacheFlags));
        assert(g_registerPage[offset - 1] == (uint8_t)(0xA0 + ((offset - 1) & 0x1F)));
        assert(g_registerPage[offset + bytes] == (uint8_t)(0xA0 + ((offset + bytes) & 0x1F)));
        assert(AcpiOsReadMemory(physical + offset, &value, widths[i]) == AE_OK);
        assert(value == (0x0123456789ABCDEFULL & mask));
    }
    g_mapBase = 0x40000000;
}

// Accesses that must be refused before anything is mapped or touched.
static void
__TestRegisterRefusals(uint64_t physical)
{
    unsigned int maps = g_maps;
    unsigned int unmaps;
    unsigned int warnings = g_registerWarningsLogged;
    unsigned int errors = g_registerErrorsLogged;
    UINT64       value;

    // Point the fake mapper at host memory, so a refusal that goes missing
    // fails an assertion below instead of crashing.
    __FillRegisterPage();
    g_mapBase = (vaddr_t)(uintptr_t)g_registerPage;

    // An address that is not aligned to the width is refused with a warning.
    value = UINT64_MAX;
    assert(AcpiOsReadMemory(physical + 1, &value, 16) == AE_BAD_ADDRESS && value == 0);
    assert(AcpiOsReadMemory(physical + 2, &value, 32) == AE_BAD_ADDRESS);
    assert(AcpiOsWriteMemory(physical + 4, 0, 64) == AE_BAD_ADDRESS);
    assert(g_registerWarningsLogged == warnings + 3);

    // Widths other than 8, 16, 32 and 64 bits are refused.
    assert(AcpiOsReadMemory(physical, &value, 24) == AE_BAD_PARAMETER);
    assert(AcpiOsReadMemory(physical, &value, 0) == AE_BAD_PARAMETER);
    assert(AcpiOsWriteMemory(physical, 0, 128) == AE_BAD_PARAMETER);
    assert(g_registerErrorsLogged == errors + 3);
    assert(g_maps == maps);

    // A failed mapping is logged and nothing is accessed or unmapped.
    g_failMap = 1;
    maps = g_maps;
    unmaps = g_unmaps;
    value = UINT64_MAX;
    assert(AcpiOsReadMemory(physical, &value, 32) == AE_NO_MEMORY && value == 0);
    assert(AcpiOsWriteMemory(physical, 0, 32) == AE_NO_MEMORY);
    assert(g_registerPage[0] == 0xA0);
    assert(g_maps == maps + 2 && g_unmaps == unmaps);
    assert(g_registerErrorsLogged == errors + 5);
    g_failMap = 0;
    g_mapBase = 0x40000000;
}

#ifdef TEST_ARM64
// A register in a read-protected entry. The mapping hook refuses the page, so
// nothing is mapped and the access fails with an error.
static void
__TestRegisterOnRefusedPage(void)
{
    unsigned int maps = g_maps;
    unsigned int errors = g_registerErrorsLogged;
    UINT64       value = UINT64_MAX;

    assert(AcpiOsReadMemory(TEST_RP, &value, 32) == AE_NO_MEMORY && value == 0);
    assert(AcpiOsWriteMemory(TEST_RP, 0, 32) == AE_NO_MEMORY);
    assert(g_maps == maps && g_registerErrorsLogged == errors + 2);
}
#endif

#ifndef TEST_ARM64
// A map like the one the BIOS loader gives on q35 with SeaBIOS, with an ACPI
// and an NVS entry added.
static struct VBootMemoryEntry g_x86Map[] = {
    { VBootMemoryType_Available, 0x0, 0, 0x9000, 0xF },
    { VBootMemoryType_Reclaim, 0x9000, 0, 0x1000, 0xF },
    { VBootMemoryType_Available, 0xA000, 0, 0x95C00, 0xF },
    { VBootMemoryType_Reserved, 0x9FC00, 0, 0x400, 0 },
    { VBootMemoryType_Reserved, 0xF0000, 0, 0x10000, 0 },
    { VBootMemoryType_Firmware, 0x100000, 0, 0x100000, 0xF },
    { VBootMemoryType_Available, 0x200000, 0, 0x3FD00000, 0xF },
    { VBootMemoryType_ACPI, 0x3FF00000, 0, 0x10000, 0xF },
    { VBootMemoryType_NVS, 0x3FF10000, 0, 0x10000, 0xF },
    { VBootMemoryType_Reserved, 0x3FFE0000, 0, 0x20000, 0 },
};

// Maps one range through the OSL and checks that it is mapped non-cached and
// never as Device memory.
static void
__CheckX86Mapped(ACPI_PHYSICAL_ADDRESS physical, ACPI_SIZE length)
{
    void* view = AcpiOsMapMemory(physical, length);

    assert(view != NULL);
    assert(g_options.Flags == (MAPPING_COMMIT | MAPPING_PERSISTENT | MAPPING_NOCACHE));
    AcpiOsUnmapMemory(view, length);
}

static void
__TestX86SavedMap(void)
{
    struct VBoot boot = { .Memory = { sizeof(g_x86Map) / sizeof(g_x86Map[0]), 0, (uintptr_t)g_x86Map } };

    assert(X86MemoryMapSave(&boot) == OS_EOK);
    __CheckX86Mapped(0x40E, 2);           // BIOS data area, kernel RAM
    __CheckX86Mapped(0x9FC00, 0x400);     // extended BIOS data area, a page shared with RAM
    __CheckX86Mapped(0xE0000, 0x20000);   // RSDP search, firmware RAM
    __CheckX86Mapped(0xA0000, 0x10);      // VGA window, registers
    __CheckX86Mapped(0x3FF0FFF0, 0x20);   // ACPI tables next to NVS
    __CheckX86Mapped(0x3FFDFFF0, 0x20);   // NVS next to a gap
    __CheckX86Mapped(0x3FEFFFF0, 0x20);   // RAM next to ACPI tables
    __CheckX86Mapped(0x3FFE0000, 0x100);  // Reserved, registers
    __CheckX86Mapped(0xFED00000, 0x400);  // not listed, registers
    __TestRegisterWidths(0xFED00000ULL, MAPPING_NOCACHE);
    __TestRegisterWidths(0x3FF10000ULL, MAPPING_NOCACHE);
    assert(g_mapWarningsLogged == 0);
}
#endif

int
main(void)
{
    void* view;
    unsigned int before;

    g_pages[0] = g_pages[1] = MAPPING_COMMIT;
    g_pages[2] = MAPPING_COMMIT | MAPPING_NOCACHE;
    g_pages[3] = 0;
    view = AcpiOsMapMemory(0x10ff8, 36);
    assert(view == (void*)0x40000ff8);
    assert(g_options.PhysicalStart == 0x10000 && g_options.Length == 8192);
    assert(g_options.PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_GLOBAL));
#ifdef TEST_ARM64
    assert(!(g_options.Flags & (MAPPING_NOCACHE | MAPPING_DEVICE)));
#else
    assert(g_options.Flags & MAPPING_NOCACHE);
#endif
    AcpiOsUnmapMemory(view, 36);
    assert(g_unmaps == 1);
    assert(AcpiOsMapMemory(0x12008, 8) == (void*)0x40000008);
    assert(g_options.Flags & MAPPING_NOCACHE);
    AcpiOsUnmapMemory((void*)0x40000008, 8);
#ifdef TEST_ARM64
    __TestMemoryMap();
#endif

    before = g_maps;
    assert(!AcpiOsMapMemory(0, 0));
    assert(!AcpiOsMapMemory(UINT64_MAX - 8, 16));
    assert(!AcpiOsMapMemory(1, SIZE_MAX));
    assert(g_maps == before);
#ifdef TEST_ARM64
    assert(!AcpiOsMapMemory(0x11ff8, 16)); // Cached/uncached boundary.
    assert(!AcpiOsMapMemory(0x12ff8, 16)); // RAM/hole boundary.
    g_pages[3] = MAPPING_COMMIT | MAPPING_DEVICE;
    assert(!AcpiOsMapMemory(0x13000, 4));
    g_pages[3] = 0;

    // A failed lookup refuses the mapping and is logged, whether the page
    // table call fails or answers for no page.
    g_failLookup = TestLookupError;
    assert(!AcpiOsMapMemory(0x10000, 4));
    assert(g_lookupErrorsLogged == 1);
    g_failLookup = TestLookupNoPages;
    assert(!AcpiOsMapMemory(0x10000, 4));
    assert(g_lookupErrorsLogged == 2);
    g_failLookup = TestLookupWorks;
    assert(g_maps == before);
    __TestDeviceRegisters();
    __TestTopOfWindow();

    // Registers on Device pages: a Reserved UC entry and a gap in the map.
    __TestRegisterWidths(TEST_UC, TEST_DEVICE_FLAGS);
    __TestRegisterWidths(TEST_GAP, TEST_DEVICE_FLAGS);
    __TestRegisterRefusals(TEST_UC);
    __TestRegisterOnRefusedPage();
#else
    // x86 maps every ACPICA range non-cached.
    __TestRegisterWidths(0xFED00000ULL, MAPPING_NOCACHE);
    __TestRegisterRefusals(0xFED00000ULL);

    // Preserve the PC BIOS search range and x86 MMIO behavior.
    assert(AcpiOsMapMemory(0xe0000, 20));

    // With the memory map saved, the kernel's ACPICA layer still maps every
    // class non-cached: kernel RAM, firmware RAM, registers and mixed pages.
    __TestX86SavedMap();
#endif
    g_failMap = 1;
    assert(!AcpiOsMapMemory(0x10000, 8));
    puts("ACPICA mapping: PASS");
    return 0;
}
