// Count the boot translation tables the production boot map code uses for a
// memory map shaped like the one of the Snapdragon X2 Elite laptop, and check
// the identity map it builds, the range lookup and Device mappings on those
// tables, the saved memory map, and how MmuCloneVirtualSpace fills a new
// root. The production
// kernel/arch/aarch64/common/memory.c is included as it is, and only its boot
// map path runs (Arm64ValidateBootMemory and __MapBootMemory). The table
// arena is the real one inside memory.c. The tables are only written, never
// used for translation, so the high physical addresses in the map are never
// touched. It also checks the mask that __AllocateTable passes to the
// physical allocator after boot, and the layout MmuGetMemoryConfiguration
// reports. The last part maps, commits and protects pages of a process and
// checks which frames get a code sync, and when. memory.c holds AArch64 system
// instructions, so this is a freestanding AArch64 program run under
// qemu-aarch64, without a C library.
#ifndef MEMORY_SOURCE
#define MEMORY_SOURCE "../../kernel/arch/aarch64/memory/memory.c"
#endif
#include MEMORY_SOURCE
#include <arm64/memory.h>

// Linux AArch64 system call numbers used by this freestanding program.
#define SYSCALL_WRITE   64
#define SYSCALL_EXIT    93
#define STANDARD_OUTPUT 1

#define TEST_MAX_ENTRIES 512

// The end of the first root slot (512 GiB). The map has free RAM across it.
#define TEST_ROOT_SLOT_END 0x8000000000ULL

// Ranges next to the 16 GiB bank that the laptop map does not have, one
// after the other: Reserved, a device pool entry and firmware RAM.
#define TEST_HIGH_RESERVED_BASE 0x8c00000000ULL
#define TEST_HIGH_RESERVED_END  0x8c00200000ULL
#define TEST_HIGH_POOL_BASE     0x8c00200000ULL
#define TEST_HIGH_POOL_END      0x8c01200000ULL
#define TEST_HIGH_FIRMWARE_BASE 0x8c01200000ULL
#define TEST_HIGH_FIRMWARE_END  0x8c01203000ULL

// A page the test maps at the user code base in the system space, so a range
// lookup at or above the identity limit would find it if it looked there.
#define TEST_USER_PHYSICAL 0x880000000ULL

static struct VBootMemoryEntry g_entries[TEST_MAX_ENTRIES];
static struct VBoot            g_boot;
static unsigned int            g_entryCount;

static long
__Syscall(
    _In_ long number,
    _In_ long first,
    _In_ long second,
    _In_ long third)
{
    register long x0 __asm__("x0") = first;
    register long x1 __asm__("x1") = second;
    register long x2 __asm__("x2") = third;
    register long x8 __asm__("x8") = number;

    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

static void
__WriteText(
    _In_ const char* text);

// Names the failed line and ends the program with a non-zero exit code.
#define TEXT_OF(value)  #value
#define LINE_TEXT(line) TEXT_OF(line)
#define CHECK(value) do { \
        if (!(value)) { \
            __WriteText("failed at line " LINE_TEXT(__LINE__) ": " #value "\n"); \
            __Syscall(SYSCALL_EXIT, 1, 0, 0); \
        } \
    } while (0)

void*
memset(
    void*  destination,
    int    value,
    size_t length)
{
    uint8_t* bytes = destination;

    while (length--) {
        *bytes++ = (uint8_t)value;
    }
    return destination;
}

// Pages handed out by the AllocatePhysicalMemory stub, one after the other,
// and the mask that __AllocateTable asked for. g_failAllocation makes the
// stub fail once g_allocatedCount reaches it (0 never fails).
#define TEST_ALLOCATED_PAGES 8
static uint64_t     g_allocatedPages[TEST_ALLOCATED_PAGES][ARM64_TABLE_ENTRIES] __attribute__((aligned(ARM64_PAGE_SIZE)));
static unsigned int g_allocatedCount;
static unsigned int g_failAllocation;
static uint64_t     g_allocatedMask;
static uintptr_t    g_freedPage;

// Stands in for the physical allocator once boot allocation has ended. It
// records the mask so the test can check where table pages may come from.
oserr_t
AllocatePhysicalMemory(
    _In_  uint64_t   mask,
    _In_  int        pageCount,
    _Out_ uintptr_t* pages)
{
    if (pageCount != 1 || g_allocatedCount == TEST_ALLOCATED_PAGES ||
        (g_failAllocation && g_allocatedCount + 1 == g_failAllocation)) {
        return OS_EOOM;
    }
    g_allocatedMask = mask;
    pages[0] = (uintptr_t)g_allocatedPages[g_allocatedCount++];
    return OS_EOK;
}

// Records the page MmuCloneVirtualSpace gives back when it fails.
void
FreePhysicalMemory(
    _In_ int              pageCount,
    _In_ const uintptr_t* pages)
{
    CHECK(pageCount == 1);
    g_freedPage = pages[0];
}

// The device pool the identity map maps uncached: 16 MiB of the free RAM
// between the boot services ranges and the ACPI tables.
#define TEST_POOL_BASE   0xc4000000ULL
#define TEST_POOL_LENGTH 0x1000000ULL

PlatformDevicePool_t
Arm64SelectedDevicePool(void)
{
    PlatformDevicePool_t pool = { .Base = TEST_POOL_BASE, .Length = TEST_POOL_LENGTH, .Cached = false };
    return pool;
}

// Arm64GetRangeContent reads the system space page tables through the
// machine structure, under the page table lock. This program runs on one CPU,
// so the lock only records that it is held. Taking it twice would hang a real
// CPU. Logging is dropped.
static SystemMachine_t g_machine;
static unsigned int    g_tableLockHeld;

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* spinlock)
{
    CHECK(spinlock == &g_tableLock && !g_tableLockHeld);
    g_tableLockHeld = 1;
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* spinlock)
{
    CHECK(spinlock == &g_tableLock && g_tableLockHeld);
    g_tableLockHeld = 0;
}

// Arm64MapDevice (device.c) checks a range and then maps it. The mapping
// itself is not under test, so it always succeeds at one fixed address.
#define TEST_DEVICE_VIRTUAL 0xffff800000100000ULL

MemorySpace_t*
GetDomainMemorySpace(void)
{
    return &g_machine.SystemSpace;
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    (void)memorySpace;
    (void)options;
    *mappingOut = TEST_DEVICE_VIRTUAL;
    return OS_EOK;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)level;
    (void)format;
}

static void
__WriteText(
    _In_ const char* text)
{
    unsigned long length = 0;

    while (text[length]) {
        length++;
    }
    __Syscall(SYSCALL_WRITE, STANDARD_OUTPUT, (long)text, (long)length);
}

static void
__WriteNumber(
    _In_ unsigned int value)
{
    char         digits[12];
    unsigned int index = sizeof(digits) - 1;

    digits[index] = 0;
    do {
        digits[--index] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    __WriteText(&digits[index]);
}

// Adds an entry with the given UEFI attribute word.
static void
__AddWithAttributes(
    _In_ enum VBootMemoryType type,
    _In_ uint64_t             base,
    _In_ uint64_t             end,
    _In_ uint64_t             attributes)
{
    CHECK(g_entryCount < TEST_MAX_ENTRIES && end > base);
    g_entries[g_entryCount++] = (struct VBootMemoryEntry){
        .Type = type, .PhysicalBase = base, .Length = end - base, .Attributes = attributes
    };
}

// Adds an entry that allows every cache setting (UC, WC, WT, WB and WP).
static void
__Add(
    _In_ enum VBootMemoryType type,
    _In_ uint64_t             base,
    _In_ uint64_t             end)
{
    __AddWithAttributes(type, base, end, 0x100f);
}

// Fills base..end with free RAM, cut around the given holes. Each hole is a
// base and an end, sorted, inside the range.
static void
__AddRamAround(
    _In_ uint64_t        base,
    _In_ uint64_t        end,
    _In_ const uint64_t* holes,
    _In_ unsigned int    holeCount)
{
    unsigned int i;

    for (i = 0; i < holeCount; i++) {
        if (holes[i * 2] > base) {
            __Add(VBootMemoryType_Available, base, holes[i * 2]);
        }
        base = holes[i * 2 + 1];
    }
    if (end > base) {
        __Add(VBootMemoryType_Available, base, end);
    }
}

// The map from the laptop's diagnostics screen, rebuilt from its summary: low
// RAM from 0x81a60000 with five reserved holes, runtime data, about 150
// alternating boot services ranges between 0xbc000000 and 0xc2000000, ACPI
// tables, the framebuffer as reserved memory, RAM from 34 GiB to 64 GiB with
// a boundary at 0x8c0000000, and a 16 GiB bank at 0x8800000000.
static void
__BuildLaptopMap(void)
{
    static const uint64_t lowHoles[] = {
        0x81bc0000, 0x81c00000,   // Reserved
        0x81d20000, 0x81d30000,   // Reserved
        0x83f00000, 0x84400000,   // Reserved
        0x85370000, 0x85d90000,   // Reserved
        0xa8f00000, 0xa9100000,   // Runtime data, then reserved
        0xbc000000, 0xc2000000,   // Boot services code and data
        0xd6da0000, 0xd6f00000,   // ACPI NVS, then ACPI reclaim
        0xf9a20000, 0xfade7000    // Framebuffer
    };
    static const uint64_t sizes[] = {
        0x1000, 0x3000, 0x12000, 0x5000, 0x2000, 0x41000, 0x7000, 0x203000, 0x1000, 0x9000, 0x4e000
    };
    uint64_t     address;
    unsigned int i;

    g_entryCount = 0;
    __AddRamAround(0x81a60000, 0x100000000ULL, lowHoles, sizeof(lowHoles) / sizeof(lowHoles[0]) / 2);
    __Add(VBootMemoryType_Reserved, 0x81bc0000, 0x81c00000);
    // Firmware DRAM that AML reads, listed as write-back runtime memory.
    __AddWithAttributes(VBootMemoryType_Reserved, 0x81d20000, 0x81d30000,
                        VBOOT_MEMORY_WB | VBOOT_MEMORY_RUNTIME);
    __Add(VBootMemoryType_Reserved, 0x83f00000, 0x84400000);
    __Add(VBootMemoryType_Reserved, 0x85370000, 0x85d90000);
    __Add(VBootMemoryType_Firmware, 0xa8f00000, 0xa9000000);
    __Add(VBootMemoryType_Reserved, 0xa9000000, 0xa9100000);
    __Add(VBootMemoryType_NVS, 0xd6da0000, 0xd6e00000);
    __Add(VBootMemoryType_ACPI, 0xd6e00000, 0xd6f00000);
    __Add(VBootMemoryType_Reserved, 0xf9a20000, 0xfade7000);

    // Boot services code and data take turns, with sizes from 4 KiB to a
    // few MiB, so most 2 MiB blocks in this stretch hold an edge.
    address = 0xbc000000;
    for (i = 0; address < 0xc2000000; i++) {
        uint64_t end = address + sizes[i % (sizeof(sizes) / sizeof(sizes[0]))];

        if (end > 0xc2000000) {
            end = 0xc2000000;
        }
        __Add(i % 2 ? VBootMemoryType_Firmware : VBootMemoryType_Available, address, end);
        address = end;
    }

    // MMIO the firmware lists is not RAM.
    __Add(VBootMemoryType_Reserved, 0x0c000000, 0x0c100000);

    __Add(VBootMemoryType_Available, 0x880000000ULL, 0x8c0000000ULL);
    __Add(VBootMemoryType_Available, 0x8c0000000ULL, 0x1000000000ULL);
    __Add(VBootMemoryType_Available, 0x8800000000ULL, 0x8c00000000ULL);

    // Not part of the laptop's map: free RAM across 512 GiB, the end of the
    // first root slot, so one RAM entry spans two root slots.
    __Add(VBootMemoryType_Available, TEST_ROOT_SLOT_END - 0x200000, TEST_ROOT_SLOT_END + 0x200000);

    // Not part of the laptop's map either, next to the bank: a Reserved
    // range, which the identity map must leave out, a device pool entry, which
    // it holds uncached, and three pages of firmware RAM, too few for a 2 MiB
    // block, which it holds as single pages.
    __Add(VBootMemoryType_Reserved, TEST_HIGH_RESERVED_BASE, TEST_HIGH_RESERVED_END);
    __Add(VBootMemoryType_DevicePool, TEST_HIGH_POOL_BASE, TEST_HIGH_POOL_END);
    __Add(VBootMemoryType_Firmware, TEST_HIGH_FIRMWARE_BASE, TEST_HIGH_FIRMWARE_END);

    g_boot = (struct VBoot){ .Magic = VBOOT_MAGIC, .Version = VBOOT_VERSION,
        .Memory = { g_entryCount, sizeof(g_entries[0]), (uintptr_t)g_entries } };
}

// Tables are used through their physical address. All RAM is identity
// mapped, so after boot any page will do. The memory configuration reports
// three masks and the user layout.
static void
__TestTableMask(void)
{
    PlatformMemoryConfiguration_t configuration;
    uintptr_t                     table;

    g_bootAllocating = 0;
    g_allocatedCount = 0;
    g_allocatedPages[0][0] = 1;
    table = __AllocateTable();
    CHECK(table == (uintptr_t)g_allocatedPages[0] && g_allocatedPages[0][0] == 0);
    CHECK(g_allocatedMask == UINT64_MAX);

    MmuGetMemoryConfiguration(&configuration);
    CHECK(configuration.MemoryMaskCount == 3);
    CHECK(configuration.MemoryMasks[0] == 0x7fffffffULL);
    CHECK(configuration.MemoryMasks[1] == 0xffffffffULL);
    CHECK(configuration.MemoryMasks[2] == UINT64_MAX);
    CHECK(configuration.MemoryMap.UserCode.Start == 0x400000000000ULL);
    CHECK(configuration.MemoryMap.UserHeap.Start == 0x400100000000ULL);
}

// Asks Arm64GetRangeContent about one range and returns the answer.
static enum Arm64RangeContent
__Content(
    _In_ uint64_t base,
    _In_ uint64_t length)
{
    enum Arm64RangeContent content = (enum Arm64RangeContent)99;

    CHECK(Arm64GetRangeContent(base, length, &content) == OS_EOK);
    CHECK(content != (enum Arm64RangeContent)99);
    return content;
}

// Tells whether the identity tables map one page.
static int
__IdentityMapped(
    _In_ uint64_t address)
{
    unsigned int attributes = 0;
    int          retrieved = 0;

    CHECK(ArchMmuGetPageAttributes(&g_machine.SystemSpace, address, 1, &attributes, &retrieved) == OS_EOK);
    CHECK(retrieved == 1);
    return (attributes & MAPPING_COMMIT) != 0;
}

// Gives a RAM entry rounded out to whole pages, cut at the identity limit.
// Returns 0 if the entry is not RAM or lies wholly at or above the limit.
static int
__IdentityPart(
    _In_  const struct VBootMemoryEntry* entry,
    _Out_ uint64_t*                      baseOut,
    _Out_ uint64_t*                      endOut)
{
    uint64_t base = entry->PhysicalBase & ~(ARM64_PAGE_SIZE - 1ULL);
    uint64_t end = (entry->PhysicalBase + entry->Length + ARM64_PAGE_SIZE - 1) & ~(ARM64_PAGE_SIZE - 1ULL);

    if (!Arm64BootMemoryIsRam(entry) || base >= ARM64_BOOT_IDENTITY_LIMIT) {
        return 0;
    }
    *baseOut = base;
    *endOut = end < ARM64_BOOT_IDENTITY_LIMIT ? end : ARM64_BOOT_IDENTITY_LIMIT;
    return 1;
}

// Walks the identity table below one table entry and checks every mapping:
// it must map its own physical address, lie inside one RAM entry, and be
// uncached exactly for the selected pool and device pool entries. Only the identity slots of the root may be used. Returns the
// number of bytes mapped.
static uint64_t
__CheckIdentityTable(
    _In_ uintptr_t    table,
    _In_ unsigned int level,
    _In_ uint64_t     virtual)
{
    const uint64_t* entries = (const uint64_t*)table;
    unsigned int    shift = ARM64_TABLE_ROOT_SHIFT - level * ARM64_TABLE_LEVEL_BITS;
    uint64_t        mapped = 0;

    for (unsigned int i = 0; i < ARM64_TABLE_ENTRIES; i++) {
        uint64_t     entryVirtual = virtual + ((uint64_t)i << shift);
        uint64_t     size = 1ULL << shift;
        uint64_t     base = 0;
        uint64_t     end = 0;
        uint64_t     memoryType;
        unsigned int index;

        if (level == 0 && i >= ARM64_USER_ROOT_SLOT) {
            CHECK(!entries[i]);
            continue;
        }
        if (!(entries[i] & TABLE_VALID)) {
            continue;
        }
        if (level < ARM64_TABLE_PAGE_LEVEL && (entries[i] & TABLE_TYPE_MASK) == TABLE_NEXT) {
            mapped += __CheckIdentityTable(entries[i] & TABLE_ADDRESS, level + 1, entryVirtual);
            continue;
        }

        CHECK(level == ARM64_TABLE_BLOCK_LEVEL || level == ARM64_TABLE_PAGE_LEVEL);
        CHECK((entries[i] & TABLE_ADDRESS) == entryVirtual);
        for (index = 0; index < g_entryCount; index++) {
            if (__IdentityPart(&g_entries[index], &base, &end) &&
                entryVirtual >= base && entryVirtual + size <= end) {
                break;
            }
        }
        CHECK(index < g_entryCount);
        memoryType = (g_entries[index].Type == VBootMemoryType_DevicePool ||
            (entryVirtual >= TEST_POOL_BASE && entryVirtual < TEST_POOL_BASE + TEST_POOL_LENGTH)) ?
            PAGE_NORMAL_NOCACHE : 0;
        CHECK((entries[i] & PAGE_MEMORY_TYPE) == memoryType);
        mapped += size;
    }
    return mapped;
}

// The identity map holds every RAM entry, the 16 GiB bank and the entry
// across 512 GiB included, and nothing else.
static void
__TestIdentityMap(void)
{
    uint64_t expected = 0;
    uint64_t base;
    uint64_t end;

    for (unsigned int i = 0; i < g_entryCount; i++) {
        if (__IdentityPart(&g_entries[i], &base, &end)) {
            expected += end - base;
        }
    }
    CHECK(__CheckIdentityTable(g_identityTable, 0, 0) == expected);
    CHECK(__IdentityMapped(TEST_ROOT_SLOT_END - 0x1000));
    CHECK(__IdentityMapped(TEST_ROOT_SLOT_END));
    CHECK(__IdentityMapped(0x8800000000ULL));
    CHECK(__IdentityMapped(0x8bfffff000ULL));
    CHECK(__IdentityMapped(TEST_HIGH_POOL_BASE));
    CHECK(__IdentityMapped(TEST_HIGH_FIRMWARE_END - 0x1000));
    CHECK(!__IdentityMapped(TEST_HIGH_RESERVED_BASE));

    // The kernel table holds nothing in its lower half. RAM has one kernel
    // mapping, at its physical address.
    for (unsigned int i = 0; i < ARM64_TABLE_ENTRIES / 2; i++) {
        CHECK(!((const uint64_t*)g_kernelTable)[i]);
    }
}



// Arm64GetRangeContent and Arm64MapDevice on the real tables: the bank is
// cached RAM, the device pools are uncached RAM and the Reserved ranges and
// holes are no RAM. From ARM64_BOOT_IDENTITY_LIMIT up nothing is RAM, even
// with a page mapped at the user code base in the system space.
static void
__TestRangeContent(void)
{
    // Cached RAM, the uncached device pools, and holes or Reserved ranges.
    CHECK(__Content(0x880000000ULL, 0x2000) == Arm64RangeCachedRam);
    CHECK(__Content(TEST_POOL_BASE, TEST_POOL_LENGTH) == Arm64RangeUncachedRam);
    CHECK(__Content(0x81bc0000, 0x40000) == Arm64RangeNoRam);
    CHECK(__Content(0x0c000000, 0x1000) == Arm64RangeNoRam);
    CHECK(__Content(0x1000000000ULL, 0x1000) == Arm64RangeNoRam);
    CHECK(__Content(0x8800000000ULL, 0x2000) == Arm64RangeCachedRam);
    CHECK(__Content(TEST_ROOT_SLOT_END - 0x1000, 0x2000) == Arm64RangeCachedRam);
    CHECK(__Content(TEST_HIGH_POOL_BASE, TEST_HIGH_POOL_END - TEST_HIGH_POOL_BASE) == Arm64RangeUncachedRam);
    CHECK(__Content(TEST_HIGH_FIRMWARE_BASE, 0x3000) == Arm64RangeCachedRam);
    CHECK(__Content(TEST_HIGH_RESERVED_BASE, 0x200000) == Arm64RangeNoRam);

    // From cached RAM into the pool, from RAM into the Reserved range, from
    // Reserved into the high pool and from that pool into RAM.
    CHECK(__Content(TEST_POOL_BASE - 0x1000, 0x2000) == Arm64RangeOther);
    CHECK(__Content(0x8bfffff000ULL, 0x2000) == Arm64RangeOther);
    CHECK(__Content(TEST_HIGH_POOL_BASE - 0x1000, 0x2000) == Arm64RangeOther);
    CHECK(__Content(TEST_HIGH_POOL_END - 0x1000, 0x2000) == Arm64RangeOther);

    // Nothing at or above the limit is RAM, also where the system space
    // holds a mapping there.
    CHECK(__IdentityMapped(MEMORY_LOCATION_RING3_CODE));
    CHECK(__Content(ARM64_BOOT_IDENTITY_LIMIT, 0x1000) == Arm64RangeNoRam);
    CHECK(__Content(ARM64_BOOT_IDENTITY_LIMIT - 0x1000, 0x2000) == Arm64RangeNoRam);

    // Empty or unaligned ranges are refused.
    CHECK(Arm64GetRangeContent(0x880000000ULL, 0, &(enum Arm64RangeContent){ 0 }) == OS_EINVALPARAMS);
    CHECK(Arm64GetRangeContent(0x880000800ULL, 0x1000, &(enum Arm64RangeContent){ 0 }) == OS_EINVALPARAMS);

    // A Device mapping is only made where there is no RAM.
    CHECK(Arm64MapDevice(0x0c000000, 0x1000) == TEST_DEVICE_VIRTUAL);
    CHECK(Arm64MapDevice(TEST_HIGH_RESERVED_BASE + 0x10, 0x10) == TEST_DEVICE_VIRTUAL + 0x10);
    CHECK(Arm64MapDevice(ARM64_BOOT_IDENTITY_LIMIT, 0x1000) == TEST_DEVICE_VIRTUAL);
    CHECK(Arm64MapDevice(0x8800000000ULL, 0x1000) == 0);
    CHECK(Arm64MapDevice(TEST_ROOT_SLOT_END - 0x1000, 0x2000) == 0);
    CHECK(Arm64MapDevice(0x880000000ULL, 0x1000) == 0);
    CHECK(Arm64MapDevice(TEST_POOL_BASE, 0x1000) == 0);
    CHECK(Arm64MapDevice(TEST_HIGH_POOL_BASE, 0x1000) == 0);
}

// The Reserved entry at 0x81d20000 holds the firmware memory that AML read on
// the laptop. It is not identity mapped, so the page tables report no RAM,
// and ACPI must read its type and cache setting from the saved map. That map
// must still be found once the boot information is cleared.
static void
__TestSavedMap(void)
{
    struct Arm64BootMemoryRange piece;

    CHECK(!__IdentityMapped(0x81d20000));
    CHECK(!__IdentityMapped(0x81d2f000));
    CHECK(__Content(0x81d20000, 0x10000) == Arm64RangeNoRam);

    g_boot.Memory.NumberOfEntries = 0;
    g_boot.Memory.Entries = 0;
    CHECK(Arm64BootMemoryFirstMatch(0x81d20010, 0x81d20010 + 528, &piece) == OS_EOK);
    CHECK(piece.Listing == Arm64BootMemoryVisibilityMemoryMap && piece.End == 0x81d20010 + 528);
    CHECK(piece.Type == VBootMemoryType_Reserved);
    CHECK(piece.Attributes == (VBOOT_MEMORY_WB | VBOOT_MEMORY_RUNTIME));
}

// Arm64RamKernelAddress gives arch code the kernel address of RAM: its
// physical address, as all RAM is identity mapped.
static void
__TestRamKernelAddress(void)
{
    CHECK(Arm64RamKernelAddress(0) == 0);
    CHECK(Arm64RamKernelAddress(0x880000000ULL) == 0x880000000ULL);
    CHECK(Arm64RamKernelAddress(0x8bfffffff0ULL) == 0x8bfffffff0ULL);
    CHECK(Arm64RamKernelAddress(ARM64_BOOT_IDENTITY_LIMIT - 1) == ARM64_BOOT_IDENTITY_LIMIT - 1);
}

// MmuCloneVirtualSpace splits a new root at ARM64_USER_ROOT_SLOT. Below it,
// every populated identity slot is linked from g_identityTable and marked
// inherited. The process branch is created at ARM64_USER_ROOT_SLOT. With
// inheritance, the user slots up to the thread-local slot are linked from the
// parent. The thread-local slot stays empty.
static void
__TestCloneSlots(void)
{
    const uint64_t* identity = (const uint64_t*)g_identityTable;
    MemorySpace_t   parent = { 0 };
    MemorySpace_t   child = { 0 };
    MemorySpace_t   failed = { 0 };
    uint64_t*       root;
    uint64_t*       childRoot;
    unsigned int    populated = 0;

    CHECK(ARM64_USER_ROOT_SLOT == 128 && ARM64_THREAD_ROOT_SLOT == 511);
    g_bootAllocating = 0;
    g_allocatedCount = 0;
    g_failAllocation = 0;

    // A fresh space: identity slots, a new process branch, nothing else.
    CHECK(MmuCloneVirtualSpace(NULL, &parent, 0) == OS_EOK);
    root = (uint64_t*)parent.PlatformData.TablePhysical;
    CHECK(root == g_allocatedPages[0] && parent.PlatformData.KernelTablePhysical == g_kernelTable);
    for (unsigned int i = 0; i < ARM64_USER_ROOT_SLOT; i++) {
        CHECK(root[i] == (identity[i] ? (identity[i] | TABLE_INHERITED) : 0));
        populated += identity[i] ? 1 : 0;
    }
    // The low RAM is in slot 0. The 16 GiB bank above 512 GiB fills slot 1
    // as well.
    CHECK(identity[0] && identity[1] && populated == 2);
    CHECK(root[ARM64_USER_ROOT_SLOT] == ((uintptr_t)g_allocatedPages[1] | TABLE_NEXT));
    for (unsigned int i = ARM64_USER_ROOT_SLOT + 1; i < ARM64_TABLE_ENTRIES; i++) {
        CHECK(!root[i]);
    }

    // Inheritance links the parent's user slots, and only those. The parent's
    // thread-local slot is private to its threads.
    root[ARM64_USER_ROOT_SLOT + 1] = (uintptr_t)g_allocatedPages[5] | TABLE_NEXT;
    root[ARM64_THREAD_ROOT_SLOT - 1] = (uintptr_t)g_allocatedPages[6] | TABLE_NEXT;
    root[ARM64_THREAD_ROOT_SLOT] = (uintptr_t)g_allocatedPages[7] | TABLE_NEXT;
    CHECK(MmuCloneVirtualSpace(&parent, &child, 1) == OS_EOK);
    childRoot = (uint64_t*)child.PlatformData.TablePhysical;
    CHECK(childRoot == g_allocatedPages[2] && g_allocatedCount == 3);
    for (unsigned int i = 0; i < ARM64_USER_ROOT_SLOT; i++) {
        CHECK(childRoot[i] == (identity[i] ? (identity[i] | TABLE_INHERITED) : 0));
    }
    CHECK(childRoot[ARM64_USER_ROOT_SLOT] == (root[ARM64_USER_ROOT_SLOT] | TABLE_INHERITED));
    CHECK(childRoot[ARM64_USER_ROOT_SLOT + 1] == (root[ARM64_USER_ROOT_SLOT + 1] | TABLE_INHERITED));
    CHECK(childRoot[ARM64_THREAD_ROOT_SLOT - 1] == (root[ARM64_THREAD_ROOT_SLOT - 1] | TABLE_INHERITED));
    CHECK(!childRoot[ARM64_THREAD_ROOT_SLOT]);

    // When the process branch can't be created, the new root is given back.
    g_failAllocation = g_allocatedCount + 2;
    CHECK(MmuCloneVirtualSpace(NULL, &failed, 0) == OS_EOOM);
    CHECK(g_freedPage == (uintptr_t)g_allocatedPages[3]);
    g_failAllocation = 0;
}

// The code sync (cpu.c) is replaced by a log. code_sync_test.c tests the real
// one. Frames below are RAM of the laptop map, and are only named in tables.
#define TEST_SYNC_LIMIT 16
#define TEST_CODE       MEMORY_LOCATION_RING3_CODE
#define TEST_FRAME_A    0x880005000ULL
#define TEST_FRAME_B    0x8800000000ULL
#define TEST_FRAME_C    0x880001000ULL
#define TEST_USER_CODE  (MAPPING_USERSPACE | MAPPING_EXECUTABLE | MAPPING_COMMIT)

struct CodeSync {
    uintptr_t Address;
    size_t    Length;
};

static MemorySpace_t   g_process;
static struct CodeSync g_syncs[TEST_SYNC_LIMIT];
static unsigned int    g_syncCount;
static unsigned int    g_finishCount;

// Tells whether user mode can execute the page at an address of the process.
static int
__ProcessExecutes(
    _In_ uintptr_t address)
{
    const unsigned int code = TEST_USER_CODE;
    unsigned int       attributes = 0;
    int                retrieved = 0;

    CHECK(ArchMmuGetPageAttributes(&g_process, address, 1, &attributes, &retrieved) == OS_EOK);
    return (attributes & code) == code;
}

// The real function touches the memory, so the address must be mapped in the
// kernel. It also works through a whole page, so it must run without the page
// table lock, which masks interrupts.
void
Arm64CodeSyncRange(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    CHECK(!g_tableLockHeld && !g_finishCount);
    CHECK(length != 0 && (address & (ARM64_PAGE_SIZE - 1)) + length <= ARM64_PAGE_SIZE);
    CHECK(address < ARM64_BOOT_IDENTITY_LIMIT && __IdentityMapped(address));
    CHECK(g_syncCount < TEST_SYNC_LIMIT);
    g_syncs[g_syncCount++] = (struct CodeSync){ .Address = address, .Length = length };
}

// No page of the process may be executable before the sync has completed. The
// test sets g_firstExecutable to the first page that a call makes executable.
static uintptr_t g_firstExecutable;

void
Arm64CodeSyncFinish(void)
{
    CHECK(!g_tableLockHeld);
    CHECK(!g_firstExecutable || !__ProcessExecutes(g_firstExecutable));
    g_finishCount++;
}

static void
__BeginSyncs(
    _In_ uintptr_t firstExecutable)
{
    g_firstExecutable = firstExecutable;
    g_syncCount = 0;
    g_finishCount = 0;
}

// Expects one sync of whole frames, in order, completed once.
static void
__ExpectSyncedFrames(
    _In_ const paddr_t* frames,
    _In_ unsigned int   count)
{
    CHECK(g_syncCount == count && g_finishCount == 1);
    for (unsigned int i = 0; i < count; i++) {
        CHECK(g_syncs[i].Address == frames[i] && g_syncs[i].Length == ARM64_PAGE_SIZE);
    }
}

static void
__ExpectNoSync(void)
{
    CHECK(g_syncCount == 0 && g_finishCount == 0);
}

static void
__SetPages(
    _In_ uintptr_t      address,
    _In_ const paddr_t* frames,
    _In_ int            count,
    _In_ unsigned int   flags)
{
    int updated = 0;

    CHECK(ArchMmuSetVirtualPages(&g_process, address, frames, count, flags, &updated) == OS_EOK);
    CHECK(updated == count);
}

static void
__ClearPages(
    _In_ uintptr_t address,
    _In_ int       count)
{
    paddr_t frames[8];
    int     freed;
    int     cleared;

    CHECK(count <= 8);
    CHECK(ArchMmuClearVirtualPages(&g_process, address, count, frames, &freed, &cleared) == OS_EOK);
}

static void
__TestSyncOnSet(void)
{
    static const paddr_t      frames[] = { TEST_FRAME_A, TEST_FRAME_B, TEST_FRAME_C };
    static const paddr_t      pool = TEST_POOL_BASE;
    static const paddr_t      notRam = 0x81bc0000;
    static const paddr_t      aboveRam = ARM64_BOOT_IDENTITY_LIMIT;
    static const paddr_t      nothing[] = { 0, 0 };
    static const unsigned int otherFlags[] = {
        MAPPING_USERSPACE | MAPPING_COMMIT,
        MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_READONLY,
        MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_WRITES_CODE,
        TEST_USER_CODE | MAPPING_DEVICE,
        TEST_USER_CODE | MAPPING_DEVICE | MAPPING_NOCACHE
    };
    int updated;

    __BeginSyncs(TEST_CODE);
    __SetPages(TEST_CODE, frames, 3, TEST_USER_CODE | MAPPING_READONLY);
    __ExpectSyncedFrames(frames, 3);
    CHECK(__ProcessExecutes(TEST_CODE) && __ProcessExecutes(TEST_CODE + 0x2000));
    __ClearPages(TEST_CODE, 3);

    // Uncached RAM needs it too, as the instruction cache may still hold lines.
    __BeginSyncs(TEST_CODE);
    __SetPages(TEST_CODE, &pool, 1, TEST_USER_CODE | MAPPING_NOCACHE);
    __ExpectSyncedFrames(&pool, 1);
    __ClearPages(TEST_CODE, 1);

    for (unsigned int i = 0; i < sizeof(otherFlags) / sizeof(otherFlags[0]); i++) {
        __BeginSyncs(0);
        __SetPages(TEST_CODE, frames, 3, otherFlags[i]);
        __ExpectNoSync();
        __ClearPages(TEST_CODE, 3);
    }

    // Kernel code, a reservation, and an empty call.
    __BeginSyncs(0);
    __SetPages(MEMORY_LOCATION_SHARED_START, frames, 1, MAPPING_EXECUTABLE | MAPPING_COMMIT);
    __ExpectNoSync();
    __ClearPages(MEMORY_LOCATION_SHARED_START, 1);
    __SetPages(TEST_CODE, nothing, 2, TEST_USER_CODE & ~MAPPING_COMMIT);
    __ExpectNoSync();
    __ClearPages(TEST_CODE, 2);
    CHECK(ArchMmuSetVirtualPages(&g_process, TEST_CODE, frames, 0, TEST_USER_CODE, &updated) == OS_EOK);
    __ExpectNoSync();

    // A frame the kernel has no mapping for is mapped but not touched.
    __BeginSyncs(0);
    __SetPages(TEST_CODE, &notRam, 1, TEST_USER_CODE);
    __SetPages(TEST_CODE + 0x1000, &aboveRam, 1, TEST_USER_CODE);
    CHECK(g_syncCount == 0);
    __ClearPages(TEST_CODE, 2);

    // The consecutive form goes through the same path.
    __BeginSyncs(0);
    CHECK(ArchMmuSetContiguousVirtualPages(&g_process, TEST_CODE, TEST_FRAME_C, 1, TEST_USER_CODE,
                                           &updated) == OS_EOK);
    __ExpectSyncedFrames(&frames[2], 1);
    __ClearPages(TEST_CODE, 1);
}

static void
__TestSyncOnCommit(void)
{
    static const paddr_t frames[] = { TEST_FRAME_A, TEST_FRAME_B, TEST_FRAME_C };
    static const paddr_t executable[] = { TEST_FRAME_A, TEST_FRAME_C };
    int                  reserved;
    int                  committed;

    // The middle page is data. Its frame gets no sync.
    CHECK(ArchMmuReserveVirtualPages(&g_process, TEST_CODE, 3, TEST_USER_CODE, &reserved) == OS_EOK);
    __ClearPages(TEST_CODE + 0x1000, 1);
    CHECK(ArchMmuReserveVirtualPages(&g_process, TEST_CODE + 0x1000, 1, MAPPING_USERSPACE, &reserved) == OS_EOK);
    __BeginSyncs(TEST_CODE);
    CHECK(ArchMmuCommitVirtualPage(&g_process, TEST_CODE, frames, 3, &committed) == OS_EOK && committed == 3);
    __ExpectSyncedFrames(executable, 2);
    CHECK(__ProcessExecutes(TEST_CODE) && !__ProcessExecutes(TEST_CODE + 0x1000));

    // Pages that are committed already are refused, and not synced again.
    __BeginSyncs(0);
    CHECK(ArchMmuCommitVirtualPage(&g_process, TEST_CODE, frames, 1, &committed) == OS_ENOENT);
    __ExpectNoSync();
    __ClearPages(TEST_CODE, 3);
    CHECK(ArchMmuCommitVirtualPage(&g_process, TEST_CODE, frames, 1, &committed) == OS_ENOENT);
    __ExpectNoSync();

    CHECK(ArchMmuReserveVirtualPages(&g_process, TEST_CODE, 2, MAPPING_USERSPACE, &reserved) == OS_EOK);
    CHECK(ArchMmuCommitVirtualPage(&g_process, TEST_CODE, frames, 2, &committed) == OS_EOK);
    __ExpectNoSync();
    __ClearPages(TEST_CODE, 2);
}

static void
__UpdatePages(
    _In_ int          count,
    _In_ unsigned int flags)
{
    unsigned int attributes = flags;
    int          updated;

    CHECK(ArchMmuUpdatePageAttributes(&g_process, TEST_CODE, count, &attributes, &updated) == OS_EOK);
    CHECK(updated == count);
}

static void
__TestSyncOnUpdate(void)
{
    static const paddr_t frames[] = { TEST_FRAME_B, TEST_FRAME_A };
    int                  reserved;

    __SetPages(TEST_CODE, frames, 2, MAPPING_USERSPACE | MAPPING_COMMIT);
    __BeginSyncs(TEST_CODE);
    __UpdatePages(2, TEST_USER_CODE | MAPPING_READONLY);
    __ExpectSyncedFrames(frames, 2);
    CHECK(__ProcessExecutes(TEST_CODE) && __ProcessExecutes(TEST_CODE + 0x1000));

    __BeginSyncs(0);
    __UpdatePages(2, MAPPING_USERSPACE | MAPPING_COMMIT);
    __ExpectNoSync();
    __ClearPages(TEST_CODE, 2);

    // A reservation has no frame. The sync comes with its commit.
    CHECK(ArchMmuReserveVirtualPages(&g_process, TEST_CODE, 1, MAPPING_USERSPACE, &reserved) == OS_EOK);
    __UpdatePages(1, TEST_USER_CODE & ~MAPPING_COMMIT);
    __ExpectNoSync();
    __ClearPages(TEST_CODE, 1);
}

// The hook that shared code uses. The process is not the active memory space
// here, so only the frame addresses can work.
static void
__TestSyncOfRange(void)
{
    static const paddr_t frames[] = { TEST_FRAME_A, TEST_FRAME_B, TEST_FRAME_C };

    __SetPages(TEST_CODE, frames, 3, MAPPING_USERSPACE | MAPPING_COMMIT);

    // From the end of the first page into the second one.
    __BeginSyncs(0);
    ArchMmuSyncCode(&g_process, TEST_CODE + 0xf10, 0x200);
    CHECK(g_syncCount == 2 && g_finishCount == 1);
    CHECK(g_syncs[0].Address == TEST_FRAME_A + 0xf10 && g_syncs[0].Length == 0xf0);
    CHECK(g_syncs[1].Address == TEST_FRAME_B && g_syncs[1].Length == 0x110);

    __BeginSyncs(0);
    ArchMmuSyncCode(&g_process, TEST_CODE, 0x3000);
    __ExpectSyncedFrames(frames, 3);

    __BeginSyncs(0);
    ArchMmuSyncCode(&g_process, TEST_CODE, 0);
    __ExpectNoSync();

    // A hole in the range is skipped, and the page after it is still synced.
    __ClearPages(TEST_CODE + 0x1000, 1);
    ArchMmuSyncCode(&g_process, TEST_CODE, 0x3000);
    CHECK(g_syncCount == 2 && g_finishCount == 1);
    CHECK(g_syncs[0].Address == TEST_FRAME_A && g_syncs[1].Address == TEST_FRAME_C);
    __ClearPages(TEST_CODE, 1);
    __ClearPages(TEST_CODE + 0x2000, 1);
}

// memory.c invalidates cached translations after each table change, with an
// instruction that is not allowed in user mode. There are no translations to
// invalidate in this program, so the fault handler steps over that one
// instruction. Every other illegal instruction fails the test.
#define SYSCALL_SIGACTION   134
#define SIGNAL_ILLEGAL      4
#define SIGNAL_WITH_CONTEXT 4UL
#define INSTRUCTION_TLBI    0xd508831fU // tlbi vmalle1is
#define CONTEXT_PC_OFFSET   440         // Offset of the PC in struct ucontext

struct SignalAction {
    void          (*Handler)(int, void*, void*);
    unsigned long Flags;
    void*         Restorer;
    unsigned long Mask;
};

static void
__HandleIllegalInstruction(
    _In_ int   signal,
    _In_ void* information,
    _In_ void* context)
{
    uint64_t* pc = (uint64_t*)((uint8_t*)context + CONTEXT_PC_OFFSET);

    (void)information;
    CHECK(signal == SIGNAL_ILLEGAL);
    CHECK(*(const uint32_t*)*pc == INSTRUCTION_TLBI);
    *pc += ARM64_INSTRUCTION_SIZE;
}

static void
__TestCodeSyncs(void)
{
    static struct SignalAction action = {
        .Handler = __HandleIllegalInstruction, .Flags = SIGNAL_WITH_CONTEXT
    };
    register long x0 __asm__("x0") = SIGNAL_ILLEGAL;
    register long x1 __asm__("x1") = (long)&action;
    register long x2 __asm__("x2") = 0;
    register long x3 __asm__("x3") = sizeof(action.Mask);
    register long x8 __asm__("x8") = SYSCALL_SIGACTION;

    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    CHECK(x0 == 0);

    g_bootAllocating = 0;
    g_allocatedCount = 0;
    g_failAllocation = 0;
    CHECK(MmuCloneVirtualSpace(NULL, &g_process, 0) == OS_EOK);

    // The page tables do not know the flag of a loader's mapping.
    CHECK(__EncodeAttributes(MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_WRITES_CODE) ==
          __EncodeAttributes(MAPPING_USERSPACE | MAPPING_COMMIT));

    __TestSyncOnSet();
    __TestSyncOnCommit();
    __TestSyncOnUpdate();
    __TestSyncOfRange();
    CHECK(!g_tableLockHeld);
}

void
_start(void)
{
    __BuildLaptopMap();
    CHECK(Arm64ValidateBootMemory(&g_boot, ARM64_BOOT_IDENTITY_LIMIT) == OS_EOK);
    CHECK(Arm64BootMemorySaveMap(&g_boot) == OS_EOK);

    // The same steps as Arm64BootMemoryInitialize, without the system
    // registers: both roots, then the identity map of every RAM entry.
    g_bootAllocating = 1;
    g_identityTable = __AllocateTable();
    g_kernelTable = __AllocateTable();
    CHECK(g_identityTable && g_kernelTable);
    CHECK(__MapBootMemory(&g_boot) == OS_EOK);

    __WriteText("Boot identity map for the laptop memory map: ");
    __WriteNumber(g_entryCount);
    __WriteText(" entries, ");
    __WriteNumber(g_bootTableCount);
    __WriteText(" of ");
    __WriteNumber(ARM64_BOOT_TABLE_COUNT);
    __WriteText(" boot tables\n");

    // Keep at least half of the arena free for maps with more edges.
    CHECK(g_bootTableCount * 2 <= ARM64_BOOT_TABLE_COUNT);
    __WriteText("ARM64 boot table count: PASS\n");

    g_machine.SystemSpace.PlatformData.TablePhysical = g_identityTable;
    g_machine.SystemSpace.PlatformData.KernelTablePhysical = g_kernelTable;
    __TestIdentityMap();
    __WriteText("ARM64 identity map holds exactly the RAM: PASS\n");

    // One page at the user code base, outside the identity window. The arena
    // is checked above, so this table use does not count.
    CHECK(__MapBootRange(g_identityTable, TEST_USER_PHYSICAL, MEMORY_LOCATION_RING3_CODE,
                         ARM64_PAGE_SIZE, 0, 0) == OS_EOK);
    __TestRangeContent();
    __WriteText("ARM64 range content and device mappings on the identity tables: PASS\n");
    __TestRamKernelAddress();
    __WriteText("ARM64 kernel address of RAM: PASS\n");
    __TestSavedMap();
    __WriteText("ARM64 saved map lists the firmware memory AML reads: PASS\n");

    __TestTableMask();
    __WriteText("ARM64 table allocation from any page: PASS\n");
    __TestCloneSlots();
    __WriteText("ARM64 root slots of a new address space: PASS\n");
    __TestCodeSyncs();
    __WriteText("ARM64 code sync of executable user pages: PASS\n");
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
