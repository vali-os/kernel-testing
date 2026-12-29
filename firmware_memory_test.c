// Runs the firmware memory system calls (kernel/api/firmware.c) against the
// real classifier of each architecture, with fake page tables, a fake memory
// map, fake user copies and a fake memory space.
//
// TEST_ARM64 links the AArch64 classifier (acpi/memory.c) with the real range
// lookup (common/device.c) and the real saved memory map
// (common/boot-memory.c). The fixture has RAM pages in the page tables, each
// listed with one memory map type, and firmware ranges outside RAM. Without
// TEST_ARM64 the x86 classifier (components/memory-map.c) is linked with the
// saved copy of the memory map. It is fed a UEFI-style map, a BIOS-style map
// and maps with more entries than the kernel keeps. The x86 build also runs
// as a 32-bit program (-m32) for i386.
#include <arch/cpu.h>
#include <arch/firmware.h>
#include <arch/iommu.h>
#include <arch/mmu.h>
#include <capabilities.h>
#include <machine.h>
#include <memoryspace.h>
#include <os/types/firmware.h>
#include <threading.h>
#include <log.h>
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#ifdef TEST_ARM64
#include <arm64/boot-memory.h>
#else
#include <x86/memory-map.h>
#endif

extern oserr_t ScFirmwareMemoryMap(const OSFirmwareMemoryRequest_t*, OSFirmwareMemoryMapping_t*);
extern oserr_t ScFirmwareMemoryUnmap(void*, size_t);
extern oserr_t ScFirmwareMemoryQuery(const OSFirmwareMemoryRange_t*, OSFirmwareMemoryEntry_t*);
extern oserr_t ScFirmwareDmaQuery(const OSFirmwareDmaQuery_t*, OSFirmwareDmaRoute_t*);

// The fake memory space: user addresses are below TEST_USER_END, and every
// mapping is placed at TEST_MAP_BASE. A 32-bit build uses smaller values.
#if defined(__i386__)
#define TEST_MAP_BASE   0x70000000ULL
#define TEST_USER_END   0x80000000ULL
#else
#define TEST_MAP_BASE   0x7000000000ULL
#define TEST_USER_END   0x8000000000ULL
#endif
#define TEST_USER_FLAGS (MAPPING_COMMIT | MAPPING_USERSPACE | MAPPING_PERSISTENT)
#define TEST_DEVICE     (MAPPING_DEVICE | MAPPING_NOCACHE)

static SystemMachine_t g_machine;

// Fake process state.
static int          g_capability = 1;
static int          g_failCopyFrom;
static int          g_failCopyTo;
// Fills the buffer of the caller with ones right after it was copied, as
// another thread of the caller could.
static int          g_changeAfterCopy;
static int          g_failMap;
static int          g_failUnmap;
static unsigned int g_maps;
static unsigned int g_unmaps;
static struct MemorySpaceMapOptions g_options;
static vaddr_t      g_unmapAddress;
static size_t       g_unmapLength;
// Attributes the fake memory space reports for user pages.
static unsigned int g_userPageAttributes = TEST_USER_FLAGS;

// Log lines.
static unsigned int g_callWarnings;
static unsigned int g_hookWarnings;
static unsigned int g_errors;
static unsigned int g_debugLines;
static unsigned int g_saveWarnings;
static unsigned int g_saveDebugLines;

SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_machine.SystemSpace; }
// The memory space of the calling process. Only its address is compared.
static int g_userSpace;
MemorySpace_t* GetCurrentMemorySpace(void) { return (MemorySpace_t*)&g_userSpace; }
size_t GetMemorySpacePageSize(void) { return 4096; }
uuid_t GetCurrentMemorySpaceHandle(void) { return 12; }
uuid_t ArchProcessorCoreId(void) { return 0; }
Thread_t* ThreadCurrentForCore(uuid_t coreId) { (void)coreId; return NULL; }
const char* ThreadName(Thread_t* thread) { (void)thread; return "deviced"; }
uuid_t ThreadHandle(Thread_t* thread) { (void)thread; return 34; }

void
LogAppendMessage(enum OSSysLogLevel level, const char* format, ...)
{
    if (level == OSSYSLOGLEVEL_WARNING && strstr(format, "FirmwareMemoryMap:") == format) {
        g_callWarnings++;
    }
    if (level == OSSYSLOGLEVEL_WARNING && strstr(format, "ArchFirmwareClassifyMemory:") == format) {
        g_hookWarnings++;
    }
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errors++;
    }
    if (level == OSSYSLOGLEVEL_DEBUG && strstr(format, "FirmwareMemoryMap:") == format) {
        g_debugLines++;
    }
    if (strstr(format, "X86MemoryMapSave:") == format) {
        if (level == OSSYSLOGLEVEL_WARNING) {
            g_saveWarnings++;
        }
        if (level == OSSYSLOGLEVEL_DEBUG) {
            g_saveDebugLines++;
        }
    }
}

oserr_t
CapabilityVerify(Capabilities_t capabilities)
{
    assert(capabilities == CAPABILITY_FIRMWARE_ACCESS);
    return g_capability ? OS_EOK : OS_EPERMISSIONS;
}

oserr_t
MemorySpaceCopyFromUser(void* kernelBuffer, const void* userBuffer, size_t length)
{
    if (g_failCopyFrom) {
        return OS_EINVALPARAMS;
    }
    memcpy(kernelBuffer, userBuffer, length);
    if (g_changeAfterCopy) {
        memset((void*)userBuffer, 0xFF, length);
    }
    return OS_EOK;
}

oserr_t
MemorySpaceCopyToUser(void* userBuffer, const void* kernelBuffer, size_t length)
{
    if (g_failCopyTo) {
        return OS_EINVALPARAMS;
    }
    memcpy(userBuffer, kernelBuffer, length);
    return OS_EOK;
}

oserr_t
MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* mapping)
{
    // Arm64MapDevice maps into the kernel. The calls map into the caller.
    assert(space == GetCurrentMemorySpace() || space == GetDomainMemorySpace());
    g_maps++;
    g_options = *options;
    *mapping = TEST_MAP_BASE;
    return g_failMap ? OS_EOOM : OS_EOK;
}

oserr_t
MemorySpaceUnmap(MemorySpace_t* space, vaddr_t address, size_t length)
{
    assert(space == GetCurrentMemorySpace());
    g_unmaps++;
    g_unmapAddress = address;
    g_unmapLength = length;
    return g_failUnmap ? OS_EUNKNOWN : OS_EOK;
}

// Userspace is everything below TEST_USER_END in this fixture.
bool
MemorySpaceIsUserRange(uintptr_t address, size_t length)
{
    return address < TEST_USER_END && length <= TEST_USER_END - address;
}

oserr_t
GetMemorySpaceAttributes(MemorySpace_t* space, vaddr_t address, size_t length, unsigned int* attributes)
{
    assert(space == GetCurrentMemorySpace() && length == 4096 && !(address & 4095));
    // The second page of the fixture's mapping is ordinary heap.
    *attributes = address == TEST_MAP_BASE + 0x1000 ? (MAPPING_COMMIT | MAPPING_USERSPACE) : g_userPageAttributes;
    return OS_EOK;
}

#ifdef TEST_ARM64
// RAM pages of the fixture. The page tables hold them, each with one memory
// map type, except TEST_UNLISTED_RAM which the map does not list.
#define TEST_RAM_BASE       0x10000ULL
#define TEST_ACPI           0x10000ULL // ACPI tables
#define TEST_NVS            0x11000ULL // ACPI NVS
#define TEST_AVAILABLE      0x12000ULL // free RAM
#define TEST_LOADER         0x13000ULL // Firmware: the kernel and loader data
#define TEST_UNLISTED_RAM   0x14000ULL // RAM the map does not list
#define TEST_POOL           0x15000ULL // the device pool, mapped uncached
#define TEST_RAM_PAGES      6
#define TEST_AFTER_RAM      0x16000ULL // not RAM, not listed

// Firmware ranges outside RAM.
#define TEST_RESERVED_WB    0x81D20000ULL
#define TEST_RESERVED_UC    0x81D21000ULL // touches the write-back entry
#define TEST_RESERVED_WC    0x81D30000ULL
#define TEST_RESERVED_RP    0x81D40000ULL
#define TEST_REGISTERS      0x9000000ULL  // not listed

static unsigned int g_pages[TEST_RAM_PAGES] = {
    MAPPING_COMMIT, MAPPING_COMMIT, MAPPING_COMMIT, MAPPING_COMMIT, MAPPING_COMMIT,
    MAPPING_COMMIT | MAPPING_NOCACHE
};

static struct VBootMemoryEntry g_mapEntries[] = {
    { VBootMemoryType_ACPI, TEST_ACPI, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_NVS, TEST_NVS, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_Available, TEST_AVAILABLE, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_Firmware, TEST_LOADER, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_DevicePool, TEST_POOL, 0, 0x1000, VBOOT_MEMORY_WB },
    { VBootMemoryType_Reserved, TEST_RESERVED_WB, 0, 0x1000, VBOOT_MEMORY_WB | VBOOT_MEMORY_RUNTIME },
    { VBootMemoryType_Reserved, TEST_RESERVED_UC, 0, 0x1000, VBOOT_MEMORY_UC },
    { VBootMemoryType_Reserved, TEST_RESERVED_WC, 0, 0x1000, VBOOT_MEMORY_WC },
    { VBootMemoryType_Reserved, TEST_RESERVED_RP, 0, 0x1000, VBOOT_MEMORY_WB | VBOOT_MEMORY_RP },
};

oserr_t
ArchMmuGetPageAttributes(MemorySpace_t* space, vaddr_t address, int count,
                        unsigned int* attributes, int* retrieved)
{
    assert(space == &g_machine.SystemSpace && count == 1 && !(address & 4095));
    *attributes = 0;
    if (address >= TEST_RAM_BASE && address < TEST_RAM_BASE + TEST_RAM_PAGES * 4096) {
        *attributes = g_pages[(address - TEST_RAM_BASE) / 4096];
    }
    *retrieved = 1;
    return OS_EOK;
}
#endif

// Asks the classifier about one page-aligned range and checks every field of
// a successful answer.
static void
__CheckClass(uint64_t physical, size_t length, enum FirmwareMemoryClass memoryClass, unsigned int flags,
             enum FirmwareMemoryVisibility listing, uint64_t entryAddress, unsigned int entryType)
{
    FirmwareMemoryClassification_t classification;

    memset(&classification, 0xA5, sizeof(classification));
    assert(ArchFirmwareClassifyMemory(physical, length, &classification) == OS_EOK);
    assert(classification.Class == memoryClass);
    assert(classification.MappingFlags == flags);
    assert(classification.Listing == listing);
    if (listing == FirmwareMemoryVisibilityMemoryMap) {
        assert(classification.EntryAddress == entryAddress);
        assert(classification.EntryType == entryType);
    }
}

// Checks that the classifier refuses a range and reports the piece that
// caused it.
static void
__CheckRefusedClass(uint64_t physical, size_t length, enum FirmwareMemoryVisibility listing, uint64_t entryAddress)
{
    FirmwareMemoryClassification_t classification;

    memset(&classification, 0xA5, sizeof(classification));
    assert(ArchFirmwareClassifyMemory(physical, length, &classification) != OS_EOK);
    assert(classification.Listing == listing);
    if (listing == FirmwareMemoryVisibilityMemoryMap) {
        assert(classification.EntryAddress == entryAddress);
    }
}

// FirmwareMemoryQuery: a range that must give one entry, cut to the range.
static void
__CheckEntry(uint64_t base, uint64_t length, uint64_t entryBase, uint64_t entryLength, uint32_t type)
{
    OSFirmwareMemoryRange_t range = { base, length };
    OSFirmwareMemoryEntry_t entry;

    memset(&entry, 0xA5, sizeof(entry));
    assert(ScFirmwareMemoryQuery(&range, &entry) == OS_EOK);
    assert(entry.Base == entryBase);
    assert(entry.Length == entryLength);
    assert(entry.Type == type);
    assert(entry.Reserved == 0);
}

// A range without an answer. Nothing is written to the caller.
static void
__CheckNoEntry(uint64_t base, uint64_t length, oserr_t expected)
{
    OSFirmwareMemoryRange_t range = { base, length };
    OSFirmwareMemoryEntry_t entry;
    OSFirmwareMemoryEntry_t untouched;
    unsigned int            errors = g_errors;

    memset(&entry, 0xA5, sizeof(entry));
    memset(&untouched, 0xA5, sizeof(untouched));
    assert(ScFirmwareMemoryQuery(&range, &entry) == expected);
    assert(memcmp(&entry, &untouched, sizeof(entry)) == 0);
    assert(g_errors == errors);
}

// Lists a range as deviced does, from the end of one entry to the next.
static unsigned int
__CountEntries(uint64_t base, uint64_t length)
{
    OSFirmwareMemoryRange_t range = { base, length };
    OSFirmwareMemoryEntry_t entry;
    uint64_t                last = base + length - 1;
    unsigned int            count = 0;
    oserr_t                 status;

    for (;;) {
        status = ScFirmwareMemoryQuery(&range, &entry);
        if (status != OS_EOK) {
            assert(status == OS_ENOENT);
            return count;
        }
        assert(entry.Base >= range.Base && entry.Length - 1 <= last - entry.Base);
        count++;
        if (entry.Base + entry.Length - 1 == last) {
            return count;
        }
        range.Base = entry.Base + entry.Length;
        range.Length = last - range.Base + 1;
    }
}

// The checks before the lookup. base must lie in an entry of the saved map.
static void
__TestQueryArguments(uint64_t base)
{
    OSFirmwareMemoryRange_t range = { base, 0x10 };
    OSFirmwareMemoryEntry_t entry;

    assert(ScFirmwareMemoryQuery(NULL, &entry) == OS_EINVALPARAMS);
    assert(ScFirmwareMemoryQuery(&range, NULL) == OS_EINVALPARAMS);
    g_capability = 0;
    __CheckNoEntry(base, 0x10, OS_EPERMISSIONS);
    g_capability = 1;
    g_failCopyFrom = 1;
    __CheckNoEntry(base, 0x10, OS_EINVALPARAMS);
    g_failCopyFrom = 0;
    // The entry reaches the caller through the checked copy alone, so nothing is
    // written when that copy fails.
    g_failCopyTo = 1;
    __CheckNoEntry(base, 0x10, OS_EINVALPARAMS);
    g_failCopyTo = 0;
    __CheckNoEntry(base, 0, OS_EINVALPARAMS);
    __CheckNoEntry(0, 0, OS_EINVALPARAMS);
    // One byte past the last address, and as far past it as possible.
    __CheckNoEntry(0xFFFFFFFFFFFFF000ULL, 0x1001, OS_EINVALPARAMS);
    __CheckNoEntry(base, UINT64_MAX, OS_EINVALPARAMS);
    assert(ScFirmwareMemoryQuery(&range, &entry) == OS_EOK);

    // The caller changes the range once it was copied. The range that was
    // checked is searched, so the answer is the one of the first range.
    g_changeAfterCopy = 1;
    __CheckEntry(base, 0x10, base, 0x10, entry.Type);
    assert(ScFirmwareMemoryQuery(&range, &entry) == OS_EOK);
    assert(range.Base == UINT64_MAX && range.Length == UINT64_MAX);
    g_changeAfterCopy = 0;
}

#ifdef TEST_ARM64
// The entries of the AArch64 map.
static void
__TestQueryArm64(void)
{
    // Gaps before, between and after the entries are passed over.
    __CheckEntry(0, 0x100000000ULL, TEST_ACPI, 0x1000, OSFIRMWAREMEMORYENTRY_FIRMWARE);
    __CheckEntry(TEST_UNLISTED_RAM, 0x100000000ULL, TEST_POOL, 0x1000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckEntry(TEST_REGISTERS, 0x80000000, TEST_RESERVED_WB, 0x1000, OSFIRMWAREMEMORYENTRY_RESERVED);
    // Both ends are cut to the range.
    __CheckEntry(TEST_NVS + 0x100, 0x10, TEST_NVS + 0x100, 0x10, OSFIRMWAREMEMORYENTRY_FIRMWARE);
    __CheckEntry(TEST_REGISTERS, TEST_RESERVED_WB - TEST_REGISTERS + 1, TEST_RESERVED_WB, 1,
                 OSFIRMWAREMEMORYENTRY_RESERVED);
    __CheckEntry(TEST_LOADER, 0x1000, TEST_LOADER, 0x1000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckEntry(TEST_AVAILABLE, 0x1000, TEST_AVAILABLE, 0x1000, OSFIRMWAREMEMORYENTRY_RAM);
    // Nothing in the range, one byte short of an entry on both sides.
    __CheckNoEntry(TEST_REGISTERS, TEST_RESERVED_WB - TEST_REGISTERS, OS_ENOENT);
    __CheckNoEntry(TEST_AFTER_RAM, 0x1000, OS_ENOENT);
    // Up to the last address, and the largest range there is.
    __CheckNoEntry(TEST_RESERVED_RP + 0x1000, UINT64_MAX - TEST_RESERVED_RP - 0xFFF, OS_ENOENT);
    __CheckNoEntry(UINT64_MAX, 1, OS_ENOENT);
    __CheckEntry(TEST_AFTER_RAM, UINT64_MAX - TEST_AFTER_RAM + 1, TEST_RESERVED_WB, 0x1000,
                 OSFIRMWAREMEMORYENTRY_RESERVED);
    __CheckEntry(0, UINT64_MAX, TEST_ACPI, 0x1000, OSFIRMWAREMEMORYENTRY_FIRMWARE);
    assert(__CountEntries(0, UINT64_MAX) == sizeof(g_mapEntries) / sizeof(g_mapEntries[0]));
    __TestQueryArguments(TEST_ACPI);
}
#endif

#ifdef TEST_ARM64
// The AArch64 classifier. RAM in the page tables is firmware RAM only for
// ACPI and NVS entries, and kernel RAM for every other type, for RAM the map
// does not list and for any range that holds a piece of kernel RAM. Outside
// RAM the rules of the ACPICA mappings apply: write-back and write-combining
// Reserved entries are firmware RAM, UC entries and gaps are registers, and
// read-protected entries and mixed ranges are refused.
static void
__TestClassifier(void)
{
    struct VBoot* boot = &g_machine.BootInformation;

    // Before the map is saved, RAM is kernel RAM and the rest is refused.
    __CheckClass(TEST_ACPI, 0x1000, FirmwareMemoryClassKernelRam, 0, FirmwareMemoryVisibilityNone, 0, 0);
    __CheckRefusedClass(TEST_RESERVED_WB, 0x1000, FirmwareMemoryVisibilityNone, 0);
    // No map is not the same as a range without entries.
    __CheckNoEntry(TEST_ACPI, 0x1000, OS_ENOTSUPPORTED);

    *boot = (struct VBoot){ .Magic = VBOOT_MAGIC, .Version = VBOOT_VERSION,
        .Memory = { sizeof(g_mapEntries) / sizeof(g_mapEntries[0]), sizeof(g_mapEntries[0]),
                    (uintptr_t)g_mapEntries } };
    assert(Arm64ValidateBootMemory(boot, UINT64_MAX) == OS_EOK);
    assert(Arm64BootMemorySaveMap(boot) == OS_EOK);

    // RAM in the page tables.
    __CheckClass(TEST_ACPI, 0x1000, FirmwareMemoryClassFirmwareRam, 0,
                 FirmwareMemoryVisibilityMemoryMap, TEST_ACPI, VBootMemoryType_ACPI);
    __CheckClass(TEST_NVS, 0x1000, FirmwareMemoryClassFirmwareRam, 0,
                 FirmwareMemoryVisibilityMemoryMap, TEST_NVS, VBootMemoryType_NVS);
    __CheckClass(TEST_ACPI, 0x2000, FirmwareMemoryClassFirmwareRam, 0,
                 FirmwareMemoryVisibilityMemoryMap, TEST_ACPI, VBootMemoryType_ACPI);
    __CheckClass(TEST_AVAILABLE, 0x1000, FirmwareMemoryClassKernelRam, 0,
                 FirmwareMemoryVisibilityMemoryMap, TEST_AVAILABLE, VBootMemoryType_Available);
    __CheckClass(TEST_LOADER, 0x1000, FirmwareMemoryClassKernelRam, 0,
                 FirmwareMemoryVisibilityMemoryMap, TEST_LOADER, VBootMemoryType_Firmware);
    __CheckClass(TEST_UNLISTED_RAM, 0x1000, FirmwareMemoryClassKernelRam, 0, FirmwareMemoryVisibilityNone, 0, 0);
    __CheckClass(TEST_POOL, 0x1000, FirmwareMemoryClassKernelRam, MAPPING_NOCACHE,
                 FirmwareMemoryVisibilityMemoryMap, TEST_POOL, VBootMemoryType_DevicePool);
    // A range with a piece of kernel RAM is kernel RAM, and names that piece.
    __CheckClass(TEST_NVS, 0x2000, FirmwareMemoryClassKernelRam, 0,
                 FirmwareMemoryVisibilityMemoryMap, TEST_AVAILABLE, VBootMemoryType_Available);
    __CheckClass(TEST_ACPI, 0x4000, FirmwareMemoryClassKernelRam, 0,
                 FirmwareMemoryVisibilityMemoryMap, TEST_AVAILABLE, VBootMemoryType_Available);

    // Firmware ranges outside RAM.
    __CheckClass(TEST_RESERVED_WB, 0x1000, FirmwareMemoryClassFirmwareRam, 0,
                 FirmwareMemoryVisibilityMemoryMap, TEST_RESERVED_WB, VBootMemoryType_Reserved);
    __CheckClass(TEST_RESERVED_WC, 0x1000, FirmwareMemoryClassFirmwareRam, MAPPING_NOCACHE,
                 FirmwareMemoryVisibilityMemoryMap, TEST_RESERVED_WC, VBootMemoryType_Reserved);
    __CheckClass(TEST_RESERVED_UC, 0x1000, FirmwareMemoryClassDevice, TEST_DEVICE,
                 FirmwareMemoryVisibilityMemoryMap, TEST_RESERVED_UC, VBootMemoryType_Reserved);
    __CheckClass(TEST_REGISTERS, 0x2000, FirmwareMemoryClassDevice, TEST_DEVICE, FirmwareMemoryVisibilityNone, 0, 0);
    __CheckClass(TEST_AFTER_RAM, 0x1000, FirmwareMemoryClassDevice, TEST_DEVICE, FirmwareMemoryVisibilityNone, 0, 0);

    // Mixed ranges and refused entries.
    __CheckRefusedClass(TEST_POOL - 0x1000, 0x2000, FirmwareMemoryVisibilityNone, 0); // cached and uncached RAM
    __CheckRefusedClass(TEST_POOL, 0x2000, FirmwareMemoryVisibilityNone, 0);          // RAM and registers
    __CheckRefusedClass(TEST_RESERVED_WB, 0x2000, FirmwareMemoryVisibilityMemoryMap, TEST_RESERVED_UC);
    __CheckRefusedClass(TEST_RESERVED_RP, 0x1000, FirmwareMemoryVisibilityMemoryMap, TEST_RESERVED_RP);
}
#endif

// Calls FirmwareMemoryMap for one range and checks a successful mapping.
// memoryClass is the class the classifier gives the range. A mapping of
// device registers logs one debug line. A mapping of firmware RAM logs with
// TRACE, which this build compiles out, so it logs no debug line.
static void
__CheckMapped(uint64_t physical, size_t length, enum FirmwareMemoryClass memoryClass, uint32_t kind,
              unsigned int cacheFlags, size_t mappedLength)
{
    OSFirmwareMemoryRequest_t request = { physical, length };
    OSFirmwareMemoryMapping_t mapping = { 0 };
    unsigned int              warnings = g_callWarnings;
    unsigned int              maps = g_maps;
    unsigned int              debugLines = g_debugLines;

    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EOK);
    assert(g_maps == maps + 1 && g_callWarnings == warnings);
    assert(g_debugLines == debugLines + (memoryClass == FirmwareMemoryClassDevice ? 1 : 0));
    assert(g_options.PhysicalStart == (physical & ~4095ULL) && g_options.Length == mappedLength);
    assert(g_options.Flags == (TEST_USER_FLAGS | cacheFlags));
    assert(g_options.PlacementFlags == (MAPPING_PHYSICAL_CONTIGUOUS | MAPPING_VIRTUAL_PROCESS));
    assert(mapping.Address == (void*)(uintptr_t)(TEST_MAP_BASE + (physical & 4095)));
    assert(mapping.Length == length && mapping.Kind == kind);
}

// Calls FirmwareMemoryMap for one range that must be refused with one warning
// of the call and nothing mapped.
static void
__CheckRefused(uint64_t physical, size_t length, oserr_t expected)
{
    OSFirmwareMemoryRequest_t request = { physical, length };
    OSFirmwareMemoryMapping_t mapping = { (void*)1, 2, 3 };
    unsigned int              warnings = g_callWarnings;
    unsigned int              maps = g_maps;

    assert(ScFirmwareMemoryMap(&request, &mapping) == expected);
    assert(g_maps == maps && g_callWarnings == warnings + 1);
    assert(mapping.Address == (void*)1 && mapping.Length == 2 && mapping.Kind == 3);
}

// Arguments the call refuses before it asks the classifier.
static void
__TestBadArguments(void)
{
    OSFirmwareMemoryRequest_t request = { 0x10000, 4 };
    OSFirmwareMemoryMapping_t mapping = { 0 };
    unsigned int              maps = g_maps;
    unsigned int              warnings = g_callWarnings + g_hookWarnings;

    assert(ScFirmwareMemoryMap(NULL, &mapping) == OS_EINVALPARAMS);
    assert(ScFirmwareMemoryMap(&request, NULL) == OS_EINVALPARAMS);

    request = (OSFirmwareMemoryRequest_t){ 0x10000, 0 };
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    request = (OSFirmwareMemoryRequest_t){ 0, 0 };
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    request = (OSFirmwareMemoryRequest_t){ UINT64_MAX - 7, 16 };
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    request = (OSFirmwareMemoryRequest_t){ 0, SIZE_MAX };
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    request = (OSFirmwareMemoryRequest_t){ 0x1008, SIZE_MAX - 0x1000 };
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    // More pages than the page walkers can count.
    if (SIZE_MAX / 4096 > INT_MAX) {
        request = (OSFirmwareMemoryRequest_t){ 0, (size_t)INT_MAX * 4096 + 4096 };
        assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    }

    // Without the capability nothing is read or mapped.
    g_capability = 0;
    request = (OSFirmwareMemoryRequest_t){ 0x9000000, 4 };
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EPERMISSIONS);
    g_capability = 1;

    // A request that can't be read.
    g_failCopyFrom = 1;
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    g_failCopyFrom = 0;
    assert(g_maps == maps && g_callWarnings + g_hookWarnings == warnings);
}

// A mapping whose answer can't be copied back is removed again, and a
// failed mapping is logged.
static void
__TestMapFailures(void)
{
    OSFirmwareMemoryRequest_t request = { 0x9000010, 8 };
    OSFirmwareMemoryMapping_t mapping = { 0 };
    unsigned int              unmaps = g_unmaps;
    unsigned int              errors = g_errors;

    g_failCopyTo = 1;
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    assert(g_unmaps == unmaps + 1 && g_unmapAddress == TEST_MAP_BASE && g_unmapLength == 0x1000);
    g_failUnmap = 1;
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS);
    assert(g_errors == errors + 1);
    g_failUnmap = 0;
    g_failCopyTo = 0;

    g_failMap = 1;
    unmaps = g_unmaps;
    assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EOOM);
    assert(g_errors == errors + 2 && g_unmaps == unmaps);
    g_failMap = 0;
}

// FirmwareMemoryUnmap removes whole pages of a PERSISTENT user mapping, and
// refuses anything else.
static void
__TestUnmap(void)
{
    unsigned int unmaps = g_unmaps;
    unsigned int errors = g_errors;

    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)(TEST_MAP_BASE + 0x18), 36) == OS_EOK);
    assert(g_unmaps == unmaps + 1 && g_unmapAddress == TEST_MAP_BASE && g_unmapLength == 0x1000);
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)(TEST_MAP_BASE + 0xff8), 8) == OS_EOK);
    assert(g_unmapLength == 0x1000);

    // Bad arguments, kernel addresses, pages that are not firmware mappings.
    assert(ScFirmwareMemoryUnmap(NULL, 4) == OS_EINVALPARAMS);
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)TEST_MAP_BASE, 0) == OS_EINVALPARAMS);
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)(TEST_MAP_BASE + 1), SIZE_MAX) == OS_EINVALPARAMS);
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)TEST_USER_END, 4) == OS_EINVALPARAMS);
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)(TEST_USER_END - 8), 16) == OS_EINVALPARAMS);
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)(TEST_MAP_BASE + 0xff8), 16) == OS_EINVALPARAMS);
    g_userPageAttributes = MAPPING_COMMIT | MAPPING_PERSISTENT;
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)TEST_MAP_BASE, 4) == OS_EINVALPARAMS);
    g_userPageAttributes = MAPPING_USERSPACE | MAPPING_PERSISTENT;
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)TEST_MAP_BASE, 4) == OS_EINVALPARAMS);
    g_userPageAttributes = TEST_USER_FLAGS;
    g_capability = 0;
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)TEST_MAP_BASE, 4) == OS_EPERMISSIONS);
    g_capability = 1;
    assert(g_unmaps == unmaps + 2);

    // A failed unmap is logged and returned.
    g_failUnmap = 1;
    assert(ScFirmwareMemoryUnmap((void*)(uintptr_t)TEST_MAP_BASE, 4) == OS_EUNKNOWN);
    assert(g_errors == errors + 1);
    g_failUnmap = 0;
}

#ifndef TEST_ARM64
// Attribute words of the fixtures. The BIOS loader gives UC|WC|WT|WB for RAM
// and nothing for Reserved entries. The UEFI loader passes the UEFI bits on.
#define TEST_RAM_ATTRIBUTES  (VBOOT_MEMORY_UC | VBOOT_MEMORY_WC | VBOOT_MEMORY_WT | VBOOT_MEMORY_WB)
#define TEST_MMIO_ATTRIBUTES (VBOOT_MEMORY_UC | VBOOT_MEMORY_RUNTIME)
#define TEST_UNKNOWN_TYPE    ((enum VBootMemoryType)9)

// A map like the one the UEFI loader gives on QEMU q35 with OVMF. It is not
// sorted, as the kernel must not depend on the order. 0xA0000 to 0xFFFFF is
// not listed, and neither are the PCI windows.
static struct VBootMemoryEntry g_uefiMap[] = {
    { VBootMemoryType_Available, 0x100000, 0, 0x700000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Available, 0x0, 0, 0xA0000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_NVS, 0x800000, 0, 0x10000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Available, 0x810000, 0, 0xF0000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Firmware, 0x900000, 0, 0x100000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Reclaim, 0xA00000, 0, 0x1000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_DevicePool, 0xA01000, 0, 0x1000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Available, 0x2000000, 0, 0, TEST_RAM_ATTRIBUTES }, // empty, skipped
    { VBootMemoryType_ACPI, 0x7F000000, 0, 0x10000, TEST_RAM_ATTRIBUTES },
    { TEST_UNKNOWN_TYPE, 0x7F010000, 0, 0x1000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_NVS, 0x7FF00000, 0, 0x1000, TEST_RAM_ATTRIBUTES }, // a gap on both sides
    { VBootMemoryType_Reserved, 0xB0000000, 0, 0x10000000, TEST_MMIO_ATTRIBUTES }, // PCI configuration
    { VBootMemoryType_Reserved, 0xFFC00000, 0, 0x400000, TEST_MMIO_ATTRIBUTES },   // flash
    { VBootMemoryType_Available, 0x100000000ULL, 0, 0x40000000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Reserved, 0xFFFFFFFFFFFFF000ULL, 0, 0x1000, TEST_MMIO_ATTRIBUTES }, // ends at the top
};

// A map like the one the BIOS loader builds from E820 on QEMU with SeaBIOS,
// with ACPI and NVS entries added as a PC BIOS gives them. Sorted, Reserved
// entries without attribute bits, and the loader's own allocations: the map
// page at 0x9000 (Reclaim) and the kernel at 1 MiB (Firmware).
static struct VBootMemoryEntry g_biosMap[] = {
    { VBootMemoryType_Available, 0x0, 0, 0x9000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Reclaim, 0x9000, 0, 0x1000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Available, 0xA000, 0, 0x95C00, TEST_RAM_ATTRIBUTES },   // to 0x9FC00
    { VBootMemoryType_Reserved, 0x9FC00, 0, 0x400, 0 },                       // extended BIOS data area
    { VBootMemoryType_Reserved, 0xF0000, 0, 0x10000, 0 },                     // BIOS ROM
    { VBootMemoryType_Firmware, 0x100000, 0, 0x100000, TEST_RAM_ATTRIBUTES }, // the kernel
    { VBootMemoryType_Available, 0x200000, 0, 0x7FD00000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_ACPI, 0x7FF00000, 0, 0x10000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_NVS, 0x7FF10000, 0, 0x10000, TEST_RAM_ATTRIBUTES },
    { VBootMemoryType_Reserved, 0x7FFE0000, 0, 0x20000, 0 },
    { VBootMemoryType_Reserved, 0xFEFFC000, 0, 0x4000, 0 },
    { VBootMemoryType_Reserved, 0xFFFC0000, 0, 0x40000, 0 },
    { VBootMemoryType_Available, 0x100000000ULL, 0, 0x40000000, TEST_RAM_ATTRIBUTES },
};

// Room for the maps with more entries than the kernel keeps.
static struct VBootMemoryEntry g_largeMap[X86_MEMORY_MAP_CAPACITY + 16];

// Saves a map the way ArchMmuLoadKernel does, and checks the result and the log.
static void
__SaveX86Map(struct VBootMemoryEntry* entries, unsigned int count, unsigned int entrySize)
{
    struct VBoot boot = { .Memory = { count, entrySize, (uintptr_t)entries } };
    unsigned int debugLines = g_saveDebugLines;

    assert(X86MemoryMapSave(&boot) == OS_EOK);
    assert(g_saveDebugLines == debugLines + 1);
}

// Asks the x86 classifier about one page-aligned range and checks every field
// of the answer. The flags are always MAPPING_NOCACHE, and the entry fields
// are 0 when no entry is reported.
static void
__CheckX86(uint64_t physical, size_t length, enum FirmwareMemoryClass memoryClass,
           enum FirmwareMemoryVisibility listing, uint64_t entryAddress, unsigned int entryType,
           uint64_t entryAttributes)
{
    FirmwareMemoryClassification_t classification;

    memset(&classification, 0xA5, sizeof(classification));
    assert(ArchFirmwareClassifyMemory(physical, length, &classification) == OS_EOK);
    assert(classification.Class == memoryClass);
    assert(classification.MappingFlags == MAPPING_NOCACHE);
    assert(classification.Listing == listing);
    if (listing == FirmwareMemoryVisibilityNone) {
        entryAddress = 0;
        entryType = 0;
        entryAttributes = 0;
    }
    assert(classification.EntryAddress == entryAddress);
    assert(classification.EntryType == entryType);
    assert(classification.EntryAttributes == entryAttributes);
}

// Shorter forms for a listed and an unlisted answer.
#define CHECK_LISTED(physical, length, memoryClass, address, type, attributes) \
    __CheckX86(physical, length, memoryClass, FirmwareMemoryVisibilityMemoryMap, address, type, attributes)
#define CHECK_UNLISTED(physical, length, memoryClass) \
    __CheckX86(physical, length, memoryClass, FirmwareMemoryVisibilityNone, 0, 0, 0)

#define KERNEL_RAM   FirmwareMemoryClassKernelRam
#define FIRMWARE_RAM FirmwareMemoryClassFirmwareRam
#define DEVICE       FirmwareMemoryClassDevice

// Before ArchMmuLoadKernel saves the map nothing is known, so every range is
// kernel RAM, and FirmwareMemoryMap refuses it.
static void
__TestX86BeforeSave(void)
{
    CHECK_UNLISTED(0xB0000000, 0x1000, KERNEL_RAM);
    CHECK_UNLISTED(0x7F000000, 0x1000, KERNEL_RAM);
    __CheckNoEntry(0x7F000000, 0x1000, OS_ENOTSUPPORTED);
    __CheckRefused(0xfed00000, 0x400, OS_EPERMISSIONS);
}

// Descriptors the save refuses: nothing is changed, and each logs an error.
static void
__TestX86BadSaves(void)
{
    struct VBoot boot = { .Memory = { 1, sizeof(struct VBootMemoryEntry), (uintptr_t)g_uefiMap } };
    unsigned int errors = g_errors;

    assert(X86MemoryMapSave(NULL) == OS_EINVALPARAMS);
    boot.Memory.NumberOfEntries = 0;
    assert(X86MemoryMapSave(&boot) == OS_EINVALPARAMS);
    boot.Memory.NumberOfEntries = 1;
    boot.Memory.Entries = 0;
    assert(X86MemoryMapSave(&boot) == OS_EINVALPARAMS);
    boot.Memory.Entries = (uintptr_t)g_uefiMap;
    boot.Memory.EntrySize = sizeof(struct VBootMemoryEntry) - 4;
    assert(X86MemoryMapSave(&boot) == OS_EINVALPARAMS);
    assert(g_errors == errors + 4);
    CHECK_UNLISTED(0x100000, 0x1000, KERNEL_RAM);
}

// The UEFI-style map, saved with the entry size the UEFI loader sets.
static void
__TestX86UefiMap(void)
{
    unsigned int warnings = g_saveWarnings;
    unsigned int errors = g_errors;

    __SaveX86Map(g_uefiMap, sizeof(g_uefiMap) / sizeof(g_uefiMap[0]), sizeof(struct VBootMemoryEntry));
    assert(g_saveWarnings == warnings && g_errors == errors);

    // Every RAM type the kernel uses is kernel RAM.
    CHECK_LISTED(0x100000, 0x1000, KERNEL_RAM, 0x100000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x900000, 0x100000, KERNEL_RAM, 0x900000, VBootMemoryType_Firmware, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0xA00000, 0x1000, KERNEL_RAM, 0xA00000, VBootMemoryType_Reclaim, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0xA01000, 0x1000, KERNEL_RAM, 0xA01000, VBootMemoryType_DevicePool, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7F010000, 0x1000, KERNEL_RAM, 0x7F010000, TEST_UNKNOWN_TYPE, TEST_RAM_ATTRIBUTES);
    // ACPI tables and NVS are firmware RAM.
    CHECK_LISTED(0x7F000000, 0x10000, FIRMWARE_RAM, 0x7F000000, VBootMemoryType_ACPI, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x800000, 0x10000, FIRMWARE_RAM, 0x800000, VBootMemoryType_NVS, TEST_RAM_ATTRIBUTES);
    // Reserved entries and gaps above 1 MiB are registers. The empty entry
    // at 0x2000000 lists nothing.
    CHECK_LISTED(0xB0000000, 0x10000000, DEVICE, 0xB0000000, VBootMemoryType_Reserved, TEST_MMIO_ATTRIBUTES);
    CHECK_UNLISTED(0xC0000000, 0x1000, DEVICE);
    CHECK_UNLISTED(0xFEC00000, 0x1000, DEVICE);
    CHECK_UNLISTED(0x2000000, 0x1000, DEVICE);
    CHECK_UNLISTED(0xAFFFF000, 0x2000, DEVICE);

    // Below 1 MiB: page 0, which the kernel never hands out, so it is
    // firmware RAM even where the map says Available (X86_FIRMWARE_PAGE_END),
    // RAM the page allocator takes from page 1 on, the VGA window, and the
    // ROM area that the UEFI map does not list. A range over page 0 and page
    // 1 is kernel RAM, from page 1.
    CHECK_LISTED(0x0, 0x1000, FIRMWARE_RAM, 0x0, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x1000, 0x1000, KERNEL_RAM, 0x1000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x0, 0x2000, KERNEL_RAM, 0x1000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_UNLISTED(0xA0000, 0x20000, DEVICE);
    CHECK_UNLISTED(0xC0000, 0x40000, FIRMWARE_RAM);
    CHECK_UNLISTED(0xF0000, 0x10000, FIRMWARE_RAM);
    // Ranges across the boundaries below 1 MiB.
    CHECK_LISTED(0x9F000, 0x2000, KERNEL_RAM, 0x9F000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_UNLISTED(0xBF000, 0x2000, FIRMWARE_RAM);
    CHECK_LISTED(0xFF000, 0x2000, KERNEL_RAM, 0x100000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);

    // Mixed ranges get the most protected class, and report its first piece.
    CHECK_LISTED(0x80F000, 0x2000, KERNEL_RAM, 0x810000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7FF000, 0x2000, KERNEL_RAM, 0x7FF000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7F00F000, 0x2000, KERNEL_RAM, 0x7F010000, TEST_UNKNOWN_TYPE, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7FF00000, 0x2000, FIRMWARE_RAM, 0x7FF00000, VBootMemoryType_NVS, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7FEFF000, 0x2000, FIRMWARE_RAM, 0x7FF00000, VBootMemoryType_NVS, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7FEFF000, 0x3000, FIRMWARE_RAM, 0x7FF00000, VBootMemoryType_NVS, TEST_RAM_ATTRIBUTES);

    // Entries above 4 GiB, on i386 too. The lookup must not cut them to 32
    // bits, where 0x100000000 would become RAM at 0.
    CHECK_LISTED(0x100000000ULL, 0x1000, KERNEL_RAM, 0x100000000ULL, VBootMemoryType_Available,
                 TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x13FFFF000ULL, 0x2000, KERNEL_RAM, 0x13FFFF000ULL, VBootMemoryType_Available,
                 TEST_RAM_ATTRIBUTES);
    CHECK_UNLISTED(0x140000000ULL, 0x1000, DEVICE);
    // Addresses whose low 32 bits fall into ACPI tables and free RAM.
    CHECK_UNLISTED(0x17F000000ULL, 0x1000, DEVICE);
    CHECK_UNLISTED(0x200100000ULL, 0x1000, DEVICE);
    // The gap below an entry that ends at the very top, and a range that ends
    // at the very top, which is not judged.
    CHECK_UNLISTED(0xFFFFFFFFFFFFE000ULL, 0x1000, DEVICE);
    CHECK_UNLISTED(0xFFFFFFFFFFFFF000ULL, 0x1000, KERNEL_RAM);

    // FirmwareMemoryMap: kernel RAM is refused, everything else is mapped
    // uncached, as ACPICA has always mapped it on x86.
    __CheckRefused(0x100010, 4, OS_EPERMISSIONS);
    __CheckRefused(0xFF0, 0x20, OS_EPERMISSIONS);
    __CheckMapped(0x400, 2, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckRefused(0x80FFF0, 0x20, OS_EPERMISSIONS);
    __CheckMapped(0x7F000010, 36, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckMapped(0x800008, 8, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckMapped(0x7FF00FF0, 0x20, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x2000);
    __CheckMapped(0xE0010, 36, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckMapped(0xB0000000, 0x1000, DEVICE, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckMapped(0xfed00000, 0x400, DEVICE, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
#if defined(__i386__)
    // On i386 the call refuses a range above 4 GiB before it asks the
    // classifier.
    {
        OSFirmwareMemoryRequest_t request = { 0x100000000ULL, 4 };
        OSFirmwareMemoryMapping_t mapping = { 0 };
        unsigned int              maps = g_maps;

        assert(ScFirmwareMemoryMap(&request, &mapping) == OS_EINVALPARAMS && g_maps == maps);
    }
#endif
}

// The entries of the UEFI-style map, which is not sorted.
static void
__TestQueryX86(void)
{
    // Page 0 is one entry with the RAM behind it here. Only the classifier
    // treats the page on its own.
    __CheckEntry(0, 0x100000000ULL, 0, 0xA0000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckEntry(0xA0000, 0x100000000ULL, 0x100000, 0x700000, OSFIRMWAREMEMORYENTRY_RAM);
    // The first entry of the table that touches the range is not the lowest.
    __CheckEntry(0x80F000, 0x200000, 0x80F000, 0x1000, OSFIRMWAREMEMORYENTRY_FIRMWARE);
    __CheckEntry(0x810000, 0x200000, 0x810000, 0xF0000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckEntry(0x7FF000, 0x2000, 0x7FF000, 0x1000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckEntry(0x900000, 0x1000, 0x900000, 0x1000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckEntry(0xA00000, 0x1000, 0xA00000, 0x1000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckEntry(0xA01000, 0x1000, 0xA01000, 0x1000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckEntry(0x7F000000, 0x1000, 0x7F000000, 0x1000, OSFIRMWAREMEMORYENTRY_FIRMWARE);
    __CheckEntry(0x7F010000, 0x1000, 0x7F010000, 0x1000, OSFIRMWAREMEMORYENTRY_RAM);
    // Cut at the start, at the end and on both sides.
    __CheckEntry(0xB8000000, 0x10000000, 0xB8000000, 0x8000000, OSFIRMWAREMEMORYENTRY_RESERVED);
    __CheckEntry(0xA0000000, 0x10000001, 0xB0000000, 1, OSFIRMWAREMEMORYENTRY_RESERVED);
    __CheckEntry(0xBFFFFFFF, 1, 0xBFFFFFFF, 1, OSFIRMWAREMEMORYENTRY_RESERVED);
    __CheckEntry(0xC0000000, 0x40000000, 0xFFC00000, 0x400000, OSFIRMWAREMEMORYENTRY_RESERVED);
    // One byte short of an entry on both sides.
    __CheckNoEntry(0xC0000000, 0x3FC00000, OS_ENOENT);
    __CheckNoEntry(0xA0000000, 0x10000000, OS_ENOENT);
    __CheckNoEntry(0x2000000, 0x1000, OS_ENOENT);
    // Above 4 GiB, on i386 too, and an entry that ends at the last address.
    __CheckEntry(0x100000000ULL, 0x1000000000ULL, 0x100000000ULL, 0x40000000, OSFIRMWAREMEMORYENTRY_RAM);
    __CheckNoEntry(0x17F000000ULL, 0x1000, OS_ENOENT);
    __CheckEntry(0x200000000ULL, UINT64_MAX - 0x200000000ULL + 1, 0xFFFFFFFFFFFFF000ULL, 0x1000,
                 OSFIRMWAREMEMORYENTRY_RESERVED);
    __CheckEntry(UINT64_MAX, 1, UINT64_MAX, 1, OSFIRMWAREMEMORYENTRY_RESERVED);
    __CheckEntry(0, UINT64_MAX, 0, 0xA0000, OSFIRMWAREMEMORYENTRY_RAM);
    // Every entry but the empty one.
    assert(__CountEntries(0, UINT64_MAX) == sizeof(g_uefiMap) / sizeof(g_uefiMap[0]) - 1);
    __TestQueryArguments(0x100000);
}

// The BIOS-style map. The BIOS loader leaves the entry size at 0.
static void
__TestX86BiosMap(void)
{
    struct VBoot boot = { .Memory = { 1, 7, (uintptr_t)g_uefiMap } };
    unsigned int warnings = g_saveWarnings;
    unsigned int errors = g_errors;

    __SaveX86Map(g_biosMap, sizeof(g_biosMap) / sizeof(g_biosMap[0]), 0);
    assert(g_saveWarnings == warnings && g_errors == errors);

    // The kernel, the loader's map page and free RAM are kernel RAM.
    CHECK_LISTED(0x100000, 0x1000, KERNEL_RAM, 0x100000, VBootMemoryType_Firmware, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x9000, 0x1000, KERNEL_RAM, 0x9000, VBootMemoryType_Reclaim, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x200000, 0x1000, KERNEL_RAM, 0x200000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x100000000ULL, 0x1000, KERNEL_RAM, 0x100000000ULL, VBootMemoryType_Available,
                 TEST_RAM_ATTRIBUTES);
    // ACPI and NVS from E820 are firmware RAM, Reserved entries above 1 MiB
    // are registers, with no attribute bits.
    CHECK_LISTED(0x7FF00000, 0x10000, FIRMWARE_RAM, 0x7FF00000, VBootMemoryType_ACPI, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7FF10000, 0x10000, FIRMWARE_RAM, 0x7FF10000, VBootMemoryType_NVS, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7FF1F000, 0x2000, FIRMWARE_RAM, 0x7FF1F000, VBootMemoryType_NVS, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x7FFE0000, 0x20000, DEVICE, 0x7FFE0000, VBootMemoryType_Reserved, 0);
    CHECK_UNLISTED(0xFEC00000, 0x1000, DEVICE);

    // Below 1 MiB. Page 0 holds the interrupt table and the BIOS data area.
    // The kernel never hands it out, so it is firmware RAM, and page 1 is
    // kernel RAM again. The page of the extended BIOS data area, which E820
    // shares with RAM, stays kernel RAM.
    CHECK_LISTED(0x0, 0x1000, FIRMWARE_RAM, 0x0, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x1000, 0x1000, KERNEL_RAM, 0x1000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(0x9F000, 0x1000, KERNEL_RAM, 0x9F000, VBootMemoryType_Available, TEST_RAM_ATTRIBUTES);
    // The VGA window is registers, the ROM area is firmware RAM, listed or
    // not. ACPICA's search for the RSDP covers 0xE0000 to 0xFFFFF.
    CHECK_UNLISTED(0xA0000, 0x1000, DEVICE);
    CHECK_UNLISTED(0xB8000, 0x1000, DEVICE);
    CHECK_UNLISTED(0xC0000, 0x1000, FIRMWARE_RAM);
    CHECK_LISTED(0xF0000, 0x10000, FIRMWARE_RAM, 0xF0000, VBootMemoryType_Reserved, 0);
    CHECK_UNLISTED(0xE0000, 0x20000, FIRMWARE_RAM);

    // The BIOS data area maps, as an AML SystemMemory region over it would
    // (the EBDA pointer at 0x40E, the whole area). One byte more reaches
    // page 1 and is refused.
    __CheckMapped(0x40E, 2, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckMapped(0x400, 0x100, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckMapped(0x0, 0x1000, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckRefused(0x0, 0x1001, OS_EPERMISSIONS);
    __CheckRefused(0x9FC00, 0x400, OS_EPERMISSIONS);
    __CheckMapped(0xE0010, 36, FIRMWARE_RAM, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    __CheckMapped(0x7FFE0040, 36, DEVICE, OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);

    // A refused save leaves this map in place.
    assert(X86MemoryMapSave(&boot) == OS_EINVALPARAMS && g_errors == errors + 1);
    CHECK_LISTED(0x9000, 0x1000, KERNEL_RAM, 0x9000, VBootMemoryType_Reclaim, TEST_RAM_ATTRIBUTES);
}

// Fills g_largeMap with, in this order: entries of length 0 (ACPI and
// Reserved by turns), Reserved entries of one page from 0x20000000, and ACPI
// entries of one page, two pages apart, from 0x10000000. The Reserved entries
// come before the ACPI entries, so the save can't keep entries in map order.
// The entries of length 0 must not take room.
static unsigned int
__BuildLargeMap(unsigned int firmwareEntries, unsigned int reservedEntries, unsigned int emptyEntries)
{
    unsigned int count = 0;

    assert(firmwareEntries + reservedEntries + emptyEntries <= sizeof(g_largeMap) / sizeof(g_largeMap[0]));
    for (unsigned int i = 0; i < emptyEntries; i++) {
        g_largeMap[count++] = (struct VBootMemoryEntry){
            i % 2 ? VBootMemoryType_Reserved : VBootMemoryType_ACPI, 0x30000000ULL + i * 0x1000ULL, 0, 0, 0 };
    }
    for (unsigned int i = 0; i < reservedEntries; i++) {
        g_largeMap[count++] = (struct VBootMemoryEntry){ VBootMemoryType_Reserved,
            0x20000000ULL + i * 0x1000ULL, 0, 0x1000, 0 };
    }
    for (unsigned int i = 0; i < firmwareEntries; i++) {
        g_largeMap[count++] = (struct VBootMemoryEntry){ VBootMemoryType_ACPI,
            0x10000000ULL + i * 0x2000ULL, 0, 0x1000, TEST_RAM_ATTRIBUTES };
    }
    return count;
}

// Maps with more entries than the kernel keeps. Reserved entries that don't
// fit are logged with one warning and change no class. Other entries that
// don't fit are logged with one error, and every range outside the kept
// entries is then kernel RAM.
static void
__TestX86LargeMaps(void)
{
    uint64_t     last = 0x10000000ULL + (X86_MEMORY_MAP_CAPACITY - 1) * 0x2000ULL;
    unsigned int warnings = g_saveWarnings;
    unsigned int errors = g_errors;
    unsigned int count;

    // Exactly full, with empty entries that take no room: no message.
    count = __BuildLargeMap(X86_MEMORY_MAP_CAPACITY, 0, 4);
    __SaveX86Map(g_largeMap, count, sizeof(struct VBootMemoryEntry));
    assert(g_saveWarnings == warnings && g_errors == errors);
    CHECK_LISTED(last, 0x1000, FIRMWARE_RAM, last, VBootMemoryType_ACPI, TEST_RAM_ATTRIBUTES);
    CHECK_UNLISTED(0x10001000, 0x1000, DEVICE);
    __CheckEntry(0, 0x100000000ULL, 0x10000000, 0x1000, OSFIRMWAREMEMORYENTRY_FIRMWARE);
    __CheckNoEntry(0x10001000, 0x1000, OS_ENOENT);

    // Full with ACPI entries, and Reserved entries that don't fit.
    count = __BuildLargeMap(X86_MEMORY_MAP_CAPACITY, 8, 4);
    __SaveX86Map(g_largeMap, count, sizeof(struct VBootMemoryEntry));
    assert(g_saveWarnings == warnings + 1 && g_errors == errors);
    CHECK_LISTED(0x10000000, 0x1000, FIRMWARE_RAM, 0x10000000, VBootMemoryType_ACPI, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(last, 0x1000, FIRMWARE_RAM, last, VBootMemoryType_ACPI, TEST_RAM_ATTRIBUTES);
    CHECK_UNLISTED(0x20000000, 0x1000, DEVICE);
    CHECK_UNLISTED(0x10001000, 0x1000, DEVICE);
    // The query can't tell any more, also where an entry was kept.
    __CheckNoEntry(0x10000000, 0x1000, OS_EINCOMPLETE);
    __CheckNoEntry(0x20000000, 0x1000, OS_EINCOMPLETE);

    // Room for some of the Reserved entries: the ones that fit are listed.
    count = __BuildLargeMap(X86_MEMORY_MAP_CAPACITY - 2, 8, 0);
    __SaveX86Map(g_largeMap, count, sizeof(struct VBootMemoryEntry));
    assert(g_saveWarnings == warnings + 2 && g_errors == errors);
    CHECK_LISTED(0x20000000, 0x1000, DEVICE, 0x20000000, VBootMemoryType_Reserved, 0);
    CHECK_LISTED(0x20001000, 0x1000, DEVICE, 0x20001000, VBootMemoryType_Reserved, 0);
    CHECK_UNLISTED(0x20002000, 0x1000, DEVICE);
    __CheckNoEntry(0x20000000, 0x1000, OS_EINCOMPLETE);

    // One ACPI entry too many: the map is partial.
    count = __BuildLargeMap(X86_MEMORY_MAP_CAPACITY + 1, 2, 0);
    __SaveX86Map(g_largeMap, count, sizeof(struct VBootMemoryEntry));
    assert(g_saveWarnings == warnings + 3 && g_errors == errors + 1);
    CHECK_LISTED(0x10000000, 0x1000, FIRMWARE_RAM, 0x10000000, VBootMemoryType_ACPI, TEST_RAM_ATTRIBUTES);
    CHECK_LISTED(last, 0x1000, FIRMWARE_RAM, last, VBootMemoryType_ACPI, TEST_RAM_ATTRIBUTES);
    CHECK_UNLISTED(last + 0x2000, 0x1000, KERNEL_RAM);
    CHECK_UNLISTED(0x10001000, 0x1000, KERNEL_RAM);
    CHECK_UNLISTED(0x20000000, 0x1000, KERNEL_RAM);
    CHECK_UNLISTED(0xFEC00000, 0x1000, KERNEL_RAM);
    __CheckRefused(0xfed00000, 0x400, OS_EPERMISSIONS);
    __CheckNoEntry(0x10000000, 0x1000, OS_EINCOMPLETE);

    // One entry too many of the ACPI kind alone.
    count = __BuildLargeMap(X86_MEMORY_MAP_CAPACITY + 1, 0, 0);
    __SaveX86Map(g_largeMap, count, sizeof(struct VBootMemoryEntry));
    __CheckNoEntry(0x10000000, 0x1000, OS_EINCOMPLETE);
}
#endif

/******************************************************************************
 * FirmwareDmaQuery (docs/acpi-device-bus-design.md, D11). The path hook is
 * faked here. Its real AArch64 version runs in testing/smmu/discovery_test.c.
 *****************************************************************************/

static char         g_dmaPath[OSFIRMWAREDMA_PATH_LENGTH];
static unsigned int g_dmaCalls;
static oserr_t      g_dmaHookStatus = OS_EOK;

oserr_t
ArchIommuResolveAcpiDevice(const char* path, OSFirmwareDmaRoute_t* routeOut)
{
    g_dmaCalls++;
    assert(strlen(path) < sizeof(g_dmaPath));
    strcpy(g_dmaPath, path);
    if (g_dmaHookStatus != OS_EOK) {
        return g_dmaHookStatus;
    }
    memset(routeOut, 0, sizeof(*routeOut));
    routeOut->Status = OS_EOK;
    routeOut->Flags = 1;
    routeOut->TableCoherent = 1;
    routeOut->AddressLimit = 0xffffffffffULL;
    return OS_EOK;
}

// Runs one query that the call must refuse before it asks the hook, and
// checks that the caller's route is left alone.
static void
__CheckDmaQueryRefused(const OSFirmwareDmaQuery_t* query, oserr_t expected)
{
    OSFirmwareDmaRoute_t route;
    unsigned int         calls = g_dmaCalls;

    memset(&route, 0xa5, sizeof(route));
    assert(ScFirmwareDmaQuery(query, &route) == expected);
    assert(g_dmaCalls == calls && route.Status == 0xa5a5a5a5U);
}

static void
__TestDmaQuery(void)
{
    OSFirmwareDmaQuery_t query = { 0 };
    OSFirmwareDmaRoute_t route;

    // The path is padded before the hook sees it, and the route is copied
    // out whole, with no stale bytes.
    query.Kind = OSFIRMWAREDMA_ACPI_PATH;
    strcpy(query.Path, "\\_SB.USB3");
    memset(&route, 0xa5, sizeof(route));
    assert(ScFirmwareDmaQuery(&query, &route) == OS_EOK);
    assert(g_dmaCalls == 1 && !strcmp(g_dmaPath, "\\_SB_.USB3"));
    assert(route.Status == OS_EOK && route.Flags == 1 && route.TableCoherent == 1 && route.Reserved == 0);
    assert(route.AddressLimit == 0xffffffffffULL);

    // A padded path is passed on as it is.
    strcpy(query.Path, "\\_SB_.PCI0.RP1_");
    assert(ScFirmwareDmaQuery(&query, &route) == OS_EOK && !strcmp(g_dmaPath, "\\_SB_.PCI0.RP1_"));

    // Refused before the hook: missing pointers, the capability, unknown
    // kinds, a segment on a path query, bad and unterminated paths.
    assert(ScFirmwareDmaQuery(NULL, &route) == OS_EINVALPARAMS);
    assert(ScFirmwareDmaQuery(&query, NULL) == OS_EINVALPARAMS);
    g_capability = 0;
    __CheckDmaQueryRefused(&query, OS_EPERMISSIONS);
    g_capability = 1;
    g_failCopyFrom = 1;
    __CheckDmaQueryRefused(&query, OS_EINVALPARAMS);
    g_failCopyFrom = 0;
    query.Kind = 3;
    __CheckDmaQueryRefused(&query, OS_EINVALPARAMS);
    query.Kind = 0;
    __CheckDmaQueryRefused(&query, OS_EINVALPARAMS);
    query.Kind = OSFIRMWAREDMA_ACPI_PATH;
    query.Segment = 1;
    __CheckDmaQueryRefused(&query, OS_EINVALPARAMS);
    query.Segment = 0;
    strcpy(query.Path, "\\_sb.USB3");
    __CheckDmaQueryRefused(&query, OS_EINVALPARAMS);
    strcpy(query.Path, "_SB.USB3");
    __CheckDmaQueryRefused(&query, OS_EINVALPARAMS);
    memset(query.Path, 'A', sizeof(query.Path));
    query.Path[0] = '\\';
    __CheckDmaQueryRefused(&query, OS_EINVALPARAMS);

    // A PCI segment must be 16 bits. Without ACPI (these builds) the kernel
    // has no PCI roots to answer for.
    memset(&query, 0, sizeof(query));
    query.Kind = OSFIRMWAREDMA_PCI_SEGMENT;
    query.Segment = 0x10000;
    __CheckDmaQueryRefused(&query, OS_EINVALPARAMS);
    query.Segment = 5;
    __CheckDmaQueryRefused(&query, OS_ENOTSUPPORTED);

    // A failing hook and a failing copy out are passed on.
    query.Kind = OSFIRMWAREDMA_ACPI_PATH;
    query.Segment = 0;
    strcpy(query.Path, "\\_SB.USB3");
    g_dmaHookStatus = OS_EUNKNOWN;
    assert(ScFirmwareDmaQuery(&query, &route) == OS_EUNKNOWN);
    g_dmaHookStatus = OS_EOK;
    g_failCopyTo = 1;
    assert(ScFirmwareDmaQuery(&query, &route) == OS_EINVALPARAMS);
    g_failCopyTo = 0;
}

int
main(void)
{
#ifdef TEST_ARM64
    unsigned int hookWarnings;

    __TestClassifier();
    __TestQueryArm64();

    // ACPI tables and NVS: cached firmware RAM. The page offset is kept.
    __CheckMapped(TEST_ACPI + 0x18, 36, FirmwareMemoryClassFirmwareRam, OSFIRMWAREMEMORY_CACHED, 0, 0x1000);
    __CheckMapped(TEST_ACPI + 0xff8, 16, FirmwareMemoryClassFirmwareRam, OSFIRMWAREMEMORY_CACHED, 0, 0x2000);
    // Reserved RAM of the laptop's AML: cached, or uncached for WC.
    __CheckMapped(TEST_RESERVED_WB + 0x10, 528, FirmwareMemoryClassFirmwareRam,
                  OSFIRMWAREMEMORY_CACHED, 0, 0x1000);
    __CheckMapped(TEST_RESERVED_WC, 8, FirmwareMemoryClassFirmwareRam,
                  OSFIRMWAREMEMORY_UNCACHED, MAPPING_NOCACHE, 0x1000);
    // Registers: listed with only UC, or not listed.
    __CheckMapped(TEST_RESERVED_UC + 4, 4, FirmwareMemoryClassDevice,
                  OSFIRMWAREMEMORY_DEVICE, TEST_DEVICE, 0x1000);
    __CheckMapped(TEST_REGISTERS, 24, FirmwareMemoryClassDevice, OSFIRMWAREMEMORY_DEVICE, TEST_DEVICE, 0x1000);

    // RAM of the kernel is refused with one warning of the call.
    __CheckRefused(TEST_AVAILABLE, 4, OS_EPERMISSIONS);
    __CheckRefused(TEST_LOADER + 0x100, 4, OS_EPERMISSIONS);
    __CheckRefused(TEST_POOL, 64, OS_EPERMISSIONS);
    __CheckRefused(TEST_UNLISTED_RAM, 64, OS_EPERMISSIONS);
    // Firmware RAM next to kernel RAM is kernel RAM.
    __CheckRefused(TEST_NVS + 0xff0, 0x20, OS_EPERMISSIONS);
    // Ranges the classifier refuses: mixed kinds and read-protected entries.
    hookWarnings = g_hookWarnings;
    __CheckRefused(TEST_POOL + 0xff0, 0x20, OS_ENOTSUPPORTED);
    __CheckRefused(TEST_RESERVED_WB + 0xff0, 0x20, OS_ENOTSUPPORTED);
    __CheckRefused(TEST_RESERVED_RP, 4, OS_ENOTSUPPORTED);
    assert(g_hookWarnings == hookWarnings + 2);
#else
    __TestX86BeforeSave();
    __TestX86BadSaves();
    __TestX86BiosMap();
    __TestX86LargeMaps();
    // The UEFI map last: the tests below expect 0x9000000 to be registers.
    __TestX86UefiMap();
    __TestQueryX86();
#endif
    __TestBadArguments();
    __TestMapFailures();
    __TestUnmap();
    __TestDmaQuery();
#ifdef TEST_ARM64
    puts("Firmware memory (AArch64): classifier, mapping kinds, RAM refused, mixed ranges refused, "
         "capability, arguments and unmap: PASS");
#else
    puts("Firmware memory (x86): saved map, UEFI and BIOS maps, low memory, mixed ranges, large maps, "
         "non-cached mappings, capability, arguments and unmap: PASS");
#endif
    return 0;
}
