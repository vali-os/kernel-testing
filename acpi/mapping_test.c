// Run the AArch64 mapping hook (ArchFirmwareClassifyMemory,
// acpi/memory.c) and the range lookup against a page-map backend.
// The fixture distinguishes cached RAM, DMA RAM, holes and device mappings.
// The real Arm64GetRangeContent (common/device.c) asks this backend for each
// page. The fixture also holds a page of RAM right below the end of the
// identity window. Nothing at or above that end is RAM, and the lookup must
// not ask for it. The fixture also has a loader memory map, which the real
// Arm64BootMemorySaveMap (common/boot-memory.c) saves the way the kernel
// does. ArchFirmwareClassifyMemory reads it for ranges that the page tables
// do not hold as RAM.
#include <acpi.h>
#include <arch/mmu.h>
#include <machine.h>
#include <memoryspace.h>
#include <log.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../kernel/arch/aarch64/common/boot-memory.h"
#include "../../kernel/arch/aarch64/common/device.h"
#include "../../kernel/arch/aarch64/common/private.h"

// Physical pages of the fixture: four low pages, and the last page below the
// identity limit.
#define TEST_PAGE_COUNT 4
#define TEST_LOW_BASE   0x10000ULL
#define TEST_TOP_PAGE   ((uint64_t)ARM64_BOOT_IDENTITY_LIMIT - 4096)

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
static unsigned int g_lookupErrorsLogged;
static unsigned int g_mapWarningsLogged;
static int g_failMap;
static enum TestLookupFailure g_failLookup;
static struct MemorySpaceMapOptions g_options;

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
}

oserr_t
ArchMmuGetPageAttributes(MemorySpace_t* space, vaddr_t address, int count,
                        unsigned int* attributes, int* retrieved)
{
    assert(space == &g_machine.SystemSpace && count == 1);
    assert(!(address & 4095));
    *attributes = 0;
    // All RAM is identity mapped below ARM64_BOOT_IDENTITY_LIMIT. An address
    // from there up would be a user address, so a lookup there is a bug in
    // the lookup.
    assert(address < ARM64_BOOT_IDENTITY_LIMIT);
    if (address == TEST_TOP_PAGE) {
        *attributes = g_topPage;
    }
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

// Arm64MapDevice maps through here. device_test.c makes it fail with g_failMap.
oserr_t
MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* output)
{
    assert(space == &g_machine.SystemSpace);
    g_maps++;
    g_options = *options;
    *output = 0x40000000;
    return g_failMap ? OS_EOOM : OS_EOK;
}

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

// Asks the hook about the pages of a range, as FirmwareMemoryMap does: the
// range is widened to whole pages first.
static oserr_t
__Classify(uint64_t address, size_t length, struct FirmwareMemoryClassification* classificationOut)
{
    uint64_t first = address & ~4095ULL;
    uint64_t end = (address + length + 4095) & ~4095ULL;

    memset(classificationOut, 0xA5, sizeof(*classificationOut));
    return ArchFirmwareClassifyMemory(first, (size_t)(end - first), classificationOut);
}

// Asks the hook about a range that it allows, and checks that no warning was
// logged. The mapping flags must be cacheFlags.
static void
__CheckMapped(uint64_t address, size_t length, unsigned int cacheFlags)
{
    struct FirmwareMemoryClassification classification;
    unsigned int                        warnings = g_mapWarningsLogged;

    assert(__Classify(address, length, &classification) == OS_EOK);
    assert(classification.MappingFlags == cacheFlags);
    assert(g_mapWarningsLogged == warnings);
}

// Checks that the hook refuses a range. warnings is the number of warning
// lines the refusal must log.
static void
__CheckRefused(uint64_t address, size_t length, unsigned int warnings)
{
    struct FirmwareMemoryClassification classification;
    unsigned int                        before = g_mapWarningsLogged;

    assert(__Classify(address, length, &classification) != OS_EOK);
    assert(g_mapWarningsLogged == before + warnings);
}

// Firmware memory that the page tables do not hold as RAM. Before the map is
// saved, it is refused, as before the hook read the map. The kernel then
// saves the map during boot and MachineMemoryInitialize clears the map fields
// of the boot information. The hook must still read the saved map.
static void
__TestMemoryMap(void)
{
    struct VBoot* boot = &g_machine.BootInformation;

    __CheckRefused(TEST_LAPTOP_BASE + 0x10, 528, 1);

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

    // Write-combining and write-through memory is mapped non-cached.
    __CheckMapped(TEST_WC + 0x20, 8, MAPPING_NOCACHE);
    __CheckMapped(TEST_WT, 4096, MAPPING_NOCACHE);

    // Device registers: Reserved with only UC, Reserved without cache bits,
    // and a gap in the map.
    __CheckMapped(TEST_UC, 4, TEST_DEVICE_FLAGS);
    __CheckMapped(TEST_NO_CACHE_BITS, 4, TEST_DEVICE_FLAGS);
    __CheckMapped(TEST_GAP, 4, TEST_DEVICE_FLAGS);

    // Read-protected, NO_MAP and types other than Reserved.
    __CheckRefused(TEST_RP, 4, 1);
    __CheckRefused(TEST_NO_MAP, 4, 1);
    __CheckRefused(TEST_FIRMWARE, 4, 1);
    __CheckRefused(TEST_ACPI, 4, 1);

    // Ranges across touching entries. Two write-back entries share one
    // mapping, and so do a gap and a UC entry, from either side.
    __CheckMapped(TEST_WB_NEXT - 8, 16, 0);
    __CheckMapped(TEST_UC - 8, 16, TEST_DEVICE_FLAGS);
    __CheckMapped(TEST_UC + 0xff8, 16, TEST_DEVICE_FLAGS);

    // Write-back next to write-combining, a gap or a UC entry is refused.
    __CheckRefused(TEST_WC - 8, 16, 1);
    __CheckRefused(TEST_GAP - 8, 16, 1);
    __CheckRefused(TEST_UC_AFTER_WB - 8, 16, 1);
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
}

// Nothing at or above the identity limit is RAM. The last page below it is
// answered like any other RAM, and a range that runs from it past the limit is
// refused. Above the limit, a range that the memory map does not list is
// device registers and is mapped as Device memory.
static void
__TestTopOfWindow(void)
{
    g_topPage = MAPPING_COMMIT;
    __CheckMapped(TEST_TOP_PAGE + 0x10, 8, 0);
    __CheckRefused(TEST_TOP_PAGE + 0xff8, 16, 0); // RAM, then the limit.
    g_topPage = 0;

    __CheckMapped(ARM64_BOOT_IDENTITY_LIMIT, 4, TEST_DEVICE_FLAGS);
    __CheckMapped(ARM64_BOOT_IDENTITY_LIMIT + 0x10000, 4, TEST_DEVICE_FLAGS);
}

int
main(void)
{
    unsigned int before;

    g_pages[0] = g_pages[1] = MAPPING_COMMIT;
    g_pages[2] = MAPPING_COMMIT | MAPPING_NOCACHE;
    g_pages[3] = 0;
    __CheckMapped(0x10ff8, 36, 0);
    __CheckMapped(0x12008, 8, MAPPING_NOCACHE);
    __TestMemoryMap();

    before = g_maps;
    __CheckRefused(0x11ff8, 16, 0); // Cached/uncached boundary.
    __CheckRefused(0x12ff8, 16, 0); // RAM/hole boundary.
    g_pages[3] = MAPPING_COMMIT | MAPPING_DEVICE;
    __CheckRefused(0x13000, 4, 0);
    g_pages[3] = 0;

    // A failed lookup refuses the range and is logged, whether the page
    // table call fails or answers for no page.
    g_failLookup = TestLookupError;
    __CheckRefused(0x10000, 4, 0);
    assert(g_lookupErrorsLogged == 1);
    g_failLookup = TestLookupNoPages;
    __CheckRefused(0x10000, 4, 0);
    assert(g_lookupErrorsLogged == 2);
    g_failLookup = TestLookupWorks;
    assert(g_maps == before);
    __TestDeviceRegisters();
    __TestTopOfWindow();
    puts("AArch64 mapping hook: PASS");
    return 0;
}
