// Link the production OSL and architecture policy against a page-map backend.
// The fixture distinguishes cached RAM, DMA RAM, holes and device mappings.
// On ARM64 the real Arm64GetRangeContent (common/device.c) asks this backend
// for each page. The fixture also holds a page of RAM right below the end of
// the identity window. Nothing at or above that end is RAM, and the lookup
// must not ask for it. On ARM64 the fixture also has a loader memory map,
// which the real Arm64BootMemorySaveMap (common/boot-memory.c) saves the way
// the kernel does. ArchAcpiGetMappingFlags reads it for ranges that the page
// tables do not hold as RAM.
#include <acpi.h>
#include <arch/acpi.h>
#include <arch/mmu.h>
#include <machine.h>
#include <memoryspace.h>
#include <log.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef TEST_ARM64
#include "../../kernel/arch/aarch64/common/boot-memory.h"
#include "../../kernel/arch/aarch64/common/private.h"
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
    if (level == OSSYSLOGLEVEL_WARNING && strstr(format, "ArchAcpiGetMappingFlags:") == format) {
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
    *output = 0x40000000;
    return g_failMap ? OS_EOOM : OS_EOK;
}

oserr_t
MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    assert(space == &g_machine.SystemSpace);
    assert(address == 0x40000000 && length == g_options.Length);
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
};

// Maps a range that the memory map allows, and checks the cache flags and
// that no warning was logged.
static void
__CheckMapped(uint64_t address, size_t length, unsigned int cacheFlags)
{
    unsigned int warnings = g_mapWarningsLogged;
    void*        view;

    view = AcpiOsMapMemory(address, length);
    assert(view == (void*)(uintptr_t)(0x40000000 + (address & 4095)));
    assert(g_options.PhysicalStart == (address & ~4095ULL));
    assert((g_options.Flags & (MAPPING_NOCACHE | MAPPING_DEVICE)) == cacheFlags);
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

    // Likely device registers, read-protected, NO_MAP and other types.
    __CheckRefused(TEST_UC, 4);
    __CheckRefused(TEST_NO_CACHE_BITS, 4);
    __CheckRefused(TEST_RP, 4);
    __CheckRefused(TEST_NO_MAP, 4);
    __CheckRefused(TEST_FIRMWARE, 4);
    __CheckRefused(TEST_ACPI, 4);
    __CheckRefused(TEST_GAP, 4);

    // Ranges across touching entries: two write-back entries share one
    // mapping, write-back next to write-combining or a gap does not.
    __CheckMapped(TEST_WB_NEXT - 8, 16, 0);
    assert(g_options.Length == 8192);
    __CheckRefused(TEST_WC - 8, 16);
    __CheckRefused(TEST_GAP - 8, 16);
}

// Nothing at or above the identity limit is RAM. The last page below it is
// mapped like any other RAM, and a range that runs past the limit is refused.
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
    assert(!AcpiOsMapMemory(ARM64_BOOT_IDENTITY_LIMIT, 4));
    assert(!AcpiOsMapMemory(ARM64_BOOT_IDENTITY_LIMIT + 0x10000, 4));
    assert(g_maps == before);
    g_topPage = 0;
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
    assert(!AcpiOsMapMemory(0x9000000, 4)); // MMIO is not table RAM.
    assert(!AcpiOsMapMemory(0x8000000000ULL, 4)); // A hole in the fake page map.
    assert(!AcpiOsMapMemory(0x7fffffffffULL, 2));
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
    __TestTopOfWindow();
#else
    // Preserve the PC BIOS search range and x86 MMIO behavior.
    assert(AcpiOsMapMemory(0xe0000, 20));
#endif
    g_failMap = 1;
    assert(!AcpiOsMapMemory(0x10000, 8));
    puts("ACPICA mapping: PASS");
    return 0;
}
