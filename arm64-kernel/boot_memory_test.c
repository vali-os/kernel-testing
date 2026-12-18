// Execute the production map validator without enabling host page tables.
#include <arm64/boot-memory.h>
#include <stdlib.h>
#include <string.h>
// exit() flushes the message, abort() could lose it when stdout is a pipe.
#define CHECK(value) do { if (!(value)) { printf("failed at %d: %s\n", __LINE__, #value); exit(1); } } while (0)
#include <stdio.h>
#include <os/types/syslog.h>

static struct VBootMemoryEntry entries[8];

// Number of kernel log messages written so far. Invalid input to
// Arm64BootMemoryFirstMatch must be logged.
static unsigned int g_logCount;

// boot-memory.c logs through the kernel log. Count the messages instead.
void
LogAppendMessage(
    enum OSSysLogLevel level,
    const char*        format, ...)
{
    (void)level;
    (void)format;
    g_logCount++;
}
static struct VBoot boot;
static const uint64_t limit = 1ULL << 39;

static void
__Reset(void)
{
    entries[0] = (struct VBootMemoryEntry){
        .Type = VBootMemoryType_Available, .PhysicalBase = 0x40000000, .Length = 0x1000000
    };
    entries[1] = (struct VBootMemoryEntry){
        .Type = VBootMemoryType_Firmware, .PhysicalBase = 0x41000000, .Length = 0x1000
    };
    entries[2] = (struct VBootMemoryEntry){
        .Type = VBootMemoryType_Reserved, .PhysicalBase = 1ULL << 44, .Length = 0x1000
    };
    entries[3] = (struct VBootMemoryEntry){
        .Type = VBootMemoryType_Firmware, .PhysicalBase = 0x41001000,
        .Length = 0x1000, .Attributes = VBOOT_MEMORY_NO_MAP
    };
    boot = (struct VBoot){ .Magic = VBOOT_MAGIC, .Version = VBOOT_VERSION,
        .Memory = {4, sizeof(entries[0]), (uintptr_t)entries} };
}

// Appends an entry after the ones in use and returns it.
static struct VBootMemoryEntry*
__AddEntry(
    enum VBootMemoryType type,
    uint64_t             base,
    uint64_t             length)
{
    struct VBootMemoryEntry* entry = &entries[boot.Memory.NumberOfEntries++];

    *entry = (struct VBootMemoryEntry){ .Type = type, .PhysicalBase = base, .Length = length };
    return entry;
}

// All RAM must end at or below the identity limit, as the kernel identity
// maps all of it. RAM above the limit or across it is rejected, of every RAM
// type. Reserved ranges above the limit, such as MMIO, are fine.
static void
__TestHighMemory(void)
{
    struct VBootMemoryEntry* entry;
    struct VBootMemoryEntry* copiedEntries;
    uint64_t                 mapEnd;
    unsigned int             type;

    // RAM that ends exactly at the limit passes.
    __Reset();
    __AddEntry(VBootMemoryType_Available, limit - 0x200000, 0x200000);
    CHECK(Arm64ValidateBootMemory(&boot, limit) == OS_EOK);

    // RAM wholly above the limit and RAM across it are rejected.
    __Reset();
    __AddEntry(VBootMemoryType_Available, limit, 0x200000);
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset();
    __AddEntry(VBootMemoryType_Available, limit - 0x100000, 0x200000);
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    for (type = VBootMemoryType_Firmware; type <= VBootMemoryType_DevicePool; type++) {
        __Reset();
        __AddEntry((enum VBootMemoryType)type, limit + 0x1000, 0x1000);
        CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    }

    // Reserved and NO_MAP entries are not RAM, and may lie above the limit.
    __Reset();
    __AddEntry(VBootMemoryType_Reserved, limit, 0x1000);
    CHECK(Arm64ValidateBootMemory(&boot, limit) == OS_EOK);
    __Reset();
    entry = __AddEntry(VBootMemoryType_Firmware, limit + 0x1000, 0x1000);
    entry->Attributes = VBOOT_MEMORY_NO_MAP;
    CHECK(Arm64ValidateBootMemory(&boot, limit) == OS_EOK);

    // A broken entry above the limit is still rejected.
    __Reset();
    __AddEntry(VBootMemoryType_Reserved, UINT64_MAX - 0x1000, 0x2000);
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);

    // The memory map must be readable at its physical address. Heap memory
    // in this host program lies far above the 512 GiB test limit, so a copy
    // of the entries there is a readable map above the limit.
    __Reset();
    boot.Memory.Entries = limit;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset();
    copiedEntries = malloc(sizeof(entries));
    CHECK(copiedEntries != NULL && (uintptr_t)copiedEntries >= limit);
    memcpy(copiedEntries, entries, sizeof(entries));
    boot.Memory.Entries = (uintptr_t)copiedEntries;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);

    // The whole map must end below the limit, not only its start. Here the
    // limit is moved to the copy, which stays readable either way.
    mapEnd = (uintptr_t)copiedEntries + boot.Memory.NumberOfEntries * sizeof(entries[0]);
    CHECK(Arm64ValidateBootMemory(&boot, mapEnd) == OS_EOK);
    CHECK(Arm64ValidateBootMemory(&boot, mapEnd - sizeof(entries[0])) != OS_EOK);
    free(copiedEntries);
}

// Checks one reported cache range against the expected VBoot field.
static void
__CheckCacheRange(
    const struct Arm64BootCacheRange* range,
    uint64_t                          base,
    uint64_t                          length,
    enum Arm64BootCacheOperation      operation)
{
    CHECK(range->Base == base);
    CHECK(range->Length == length);
    CHECK(range->Operation == operation);
}

// The descriptor and the memory the kernel touched with the cache off are
// invalidated. Resources first read with the cache on are written back first.
static void
__TestCacheRanges(void)
{
    struct Arm64BootCacheRange ranges[ARM64_BOOT_CACHE_RANGE_COUNT];
    unsigned int               count;

    __Reset();
    boot.Kernel = (struct VBootModule){ .Base = 0x48000000, .EntryPoint = 0x48001000, .Length = 0x200000 };
    boot.Stack = (struct VBootStack){ .Base = 0x90000, .Length = 0x10000 };
    boot.DeviceTree = (struct VBootDeviceTree){ .PhysicalBase = 0x2eff0008, .Length = 0x15a3c };
    boot.Phoenix = (struct VBootModule){ .Base = 0x50000000, .EntryPoint = 0x1000, .Length = 0x40000 };
    boot.Ramdisk = (struct VBootRamdisk){ .Data = 0x2f000000, .Length = 0x123456 };

    count = Arm64BootCacheRanges(&boot, ranges);
    CHECK(count == ARM64_BOOT_CACHE_RANGE_COUNT);
    __CheckCacheRange(&ranges[0], (uintptr_t)&boot, sizeof(boot), Arm64BootCacheInvalidate);
    __CheckCacheRange(&ranges[1], (uintptr_t)entries, 4 * sizeof(entries[0]), Arm64BootCacheInvalidate);
    __CheckCacheRange(&ranges[2], 0x48000000, 0x200000, Arm64BootCacheInvalidate);
    __CheckCacheRange(&ranges[3], 0x90000, 0x10000, Arm64BootCacheInvalidate);
    __CheckCacheRange(&ranges[4], 0x2eff0008, 0x15a3c, Arm64BootCacheCleanInvalidate);
    __CheckCacheRange(&ranges[5], 0x50000000, 0x40000, Arm64BootCacheCleanInvalidate);
    __CheckCacheRange(&ranges[6], 0x2f000000, 0x123456, Arm64BootCacheCleanInvalidate);

    // A kernel-only boot has no device tree, Phoenix or ramdisk, and the
    // remaining ranges keep their order.
    boot.DeviceTree = (struct VBootDeviceTree){0};
    boot.Phoenix = (struct VBootModule){0};
    boot.Ramdisk = (struct VBootRamdisk){0};
    count = Arm64BootCacheRanges(&boot, ranges);
    CHECK(count == 4);
    __CheckCacheRange(&ranges[3], 0x90000, 0x10000, Arm64BootCacheInvalidate);

    // An empty memory map is skipped without shifting the later ranges wrongly.
    boot.Memory.NumberOfEntries = 0;
    count = Arm64BootCacheRanges(&boot, ranges);
    CHECK(count == 3);
    __CheckCacheRange(&ranges[1], 0x48000000, 0x200000, Arm64BootCacheInvalidate);
    __CheckCacheRange(&ranges[2], 0x90000, 0x10000, Arm64BootCacheInvalidate);
}

// Attribute word of the Reserved entry from the X2 Elite boot log: firmware
// DRAM that AML reads, listed as write-back runtime memory.
#define PIECE_RESERVED_ATTRIBUTES (VBOOT_MEMORY_WB | VBOOT_MEMORY_RUNTIME)

// Builds a valid map that is not sorted by address:
//   0x80000000-0x81000000 Available
//   0x81D00000-0x81D01000 NVS
//   0x81D20000-0x81D30000 Reserved, write-back
//   0x81000000-0x81000800 Firmware, touches the Available entry
//   0x81E00000-0x81E02000 ACPI
// The lowest entry above 0x81C00000 (NVS) is not the last one in the array,
// so a gap search that takes the last match instead of the nearest is caught.
static void
__ResetPieceMap(void)
{
    struct VBootMemoryEntry* entry;

    __Reset();
    boot.Memory.NumberOfEntries = 0;
    __AddEntry(VBootMemoryType_Available, 0x80000000, 0x1000000);
    __AddEntry(VBootMemoryType_NVS, 0x81D00000, 0x1000);
    entry = __AddEntry(VBootMemoryType_Reserved, 0x81D20000, 0x10000);
    entry->Attributes = PIECE_RESERVED_ATTRIBUTES;
    __AddEntry(VBootMemoryType_Firmware, 0x81000000, 0x800);
    __AddEntry(VBootMemoryType_ACPI, 0x81E00000, 0x2000);
    CHECK(Arm64BootMemorySaveMap(&boot) == OS_EOK);
}

// Looks up the first piece of [base, end) and checks every field of it.
static void
__CheckPiece(
    uint64_t                    base,
    uint64_t                    end,
    uint64_t                    expectedEnd,
    enum Arm64BootMemoryVisibility listing,
    enum VBootMemoryType        type,
    uint64_t                    attributes)
{
    struct Arm64BootMemoryRange piece;
    unsigned int                logCount = g_logCount;

    CHECK(Arm64BootMemoryFirstMatch(base, end, &piece) == OS_EOK);
    CHECK(g_logCount == logCount);
    CHECK(piece.Start == base);
    CHECK(piece.End == expectedEnd);
    CHECK(piece.Listing == listing);
    CHECK(piece.Type == type);
    CHECK(piece.Attributes == attributes);
}

// Checks that invalid input is refused, logged, and leaves the result as it was.
static void
__CheckInvalidPiece(
    uint64_t base,
    uint64_t end)
{
    struct Arm64BootMemoryRange piece;
    unsigned int                logCount = g_logCount;

    memset(&piece, 0xA5, sizeof(piece));
    CHECK(Arm64BootMemoryFirstMatch(base, end, &piece) == OS_EINVALPARAMS);
    CHECK(g_logCount == logCount + 1);
    for (size_t i = 0; i < sizeof(piece); i++) {
        CHECK(((const uint8_t*)&piece)[i] == 0xA5);
    }
}

// Walks [base, end) piece by piece and returns the number of pieces. Each
// piece must start where the last one ended, and the walk must end at end.
static unsigned int
__WalkPieces(
    uint64_t                     base,
    uint64_t                     end,
    struct Arm64BootMemoryRange* pieces,
    unsigned int                 capacity)
{
    unsigned int count = 0;

    while (base < end) {
        CHECK(count < capacity);
        CHECK(Arm64BootMemoryFirstMatch(base, end, &pieces[count]) == OS_EOK);
        CHECK(pieces[count].Start == base);
        CHECK(pieces[count].End > base && pieces[count].End <= end);
        base = pieces[count].End;
        count++;
    }
    CHECK(base == end);
    return count;
}

// The map lookup that the ACPI mapping hook uses for ranges the page tables
// do not hold as RAM. It must report each piece with the type and attributes
// of the entry that holds it, and gaps as not listed, in an unsorted map.
static void
__TestFirstPiece(void)
{
    struct Arm64BootMemoryRange pieces[4];
    struct Arm64BootMemoryRange piece;
    struct VBootMemoryEntry     entriesBefore[8];
    struct VBootMemoryEntry*    entry;
    unsigned int                count;

    // The map these cases use is one the kernel accepts.
    __ResetPieceMap();
    CHECK(Arm64ValidateBootMemory(&boot, limit) == OS_EOK);

    // The failing AML access: 528 bytes inside the Reserved entry. The type
    // and attribute word come back unchanged.
    __CheckPiece(0x81D20010, 0x81D20010 + 528, 0x81D20010 + 528,
                 Arm64BootMemoryVisibilityMemoryMap, VBootMemoryType_Reserved, PIECE_RESERVED_ATTRIBUTES);

    // A range that runs past the entry ends at the entry end.
    __CheckPiece(0x81D2F000, 0x81D31000, 0x81D30000,
                 Arm64BootMemoryVisibilityMemoryMap, VBootMemoryType_Reserved, PIECE_RESERVED_ATTRIBUTES);

    // base exactly at an entry start is inside it. base exactly at its end is
    // not, and the gap runs to the next entry inside the range.
    __CheckPiece(0x81D20000, 0x81D20001, 0x81D20001,
                 Arm64BootMemoryVisibilityMemoryMap, VBootMemoryType_Reserved, PIECE_RESERVED_ATTRIBUTES);
    __CheckPiece(0x81D30000, 0x82000000, 0x81E00000,
                 Arm64BootMemoryVisibilityNone, VBootMemoryType_Reserved, 0);

    // A gap ends at the lowest entry start inside the range, even when that
    // entry comes after others in the array. With no entry inside the range,
    // the gap runs to end.
    __CheckPiece(0x81C00000, 0x82000000, 0x81D00000,
                 Arm64BootMemoryVisibilityNone, VBootMemoryType_Reserved, 0);
    __CheckPiece(0x81D30000, 0x81D31000, 0x81D31000,
                 Arm64BootMemoryVisibilityNone, VBootMemoryType_Reserved, 0);
    __CheckPiece(0x90000000, 0x90001000, 0x90001000,
                 Arm64BootMemoryVisibilityNone, VBootMemoryType_Reserved, 0);

    // Two touching entries give two pieces, each with its own type.
    count = __WalkPieces(0x80FFF000, 0x81000800, pieces, 4);
    CHECK(count == 2);
    CHECK(pieces[0].End == 0x81000000);
    CHECK(pieces[0].Listing == Arm64BootMemoryVisibilityMemoryMap && pieces[0].Type == VBootMemoryType_Available);
    CHECK(pieces[1].End == 0x81000800);
    CHECK(pieces[1].Listing == Arm64BootMemoryVisibilityMemoryMap && pieces[1].Type == VBootMemoryType_Firmware);

    // A walk over listed, unlisted and listed memory.
    count = __WalkPieces(0x81D00800, 0x81D20100, pieces, 4);
    CHECK(count == 3);
    CHECK(pieces[0].End == 0x81D01000);
    CHECK(pieces[0].Listing == Arm64BootMemoryVisibilityMemoryMap && pieces[0].Type == VBootMemoryType_NVS);
    CHECK(pieces[1].End == 0x81D20000);
    CHECK(pieces[1].Listing == Arm64BootMemoryVisibilityNone);
    CHECK(pieces[2].End == 0x81D20100);
    CHECK(pieces[2].Listing == Arm64BootMemoryVisibilityMemoryMap && pieces[2].Type == VBootMemoryType_Reserved);
    CHECK(pieces[2].Attributes == PIECE_RESERVED_ATTRIBUTES);

    // An entry that ends at the top of the address space does not overflow.
    __ResetPieceMap();
    entry = __AddEntry(VBootMemoryType_Reserved, UINT64_MAX - 0x1000, 0x1000);
    entry->Attributes = VBOOT_MEMORY_UC;
    CHECK(Arm64ValidateBootMemory(&boot, limit) == OS_EOK);
    CHECK(Arm64BootMemorySaveMap(&boot) == OS_EOK);
    __CheckPiece(UINT64_MAX - 0x800, UINT64_MAX, UINT64_MAX,
                 Arm64BootMemoryVisibilityMemoryMap, VBootMemoryType_Reserved, VBOOT_MEMORY_UC);
    __CheckPiece(UINT64_MAX - 0x2000, UINT64_MAX, UINT64_MAX - 0x1000,
                 Arm64BootMemoryVisibilityNone, VBootMemoryType_Reserved, 0);

    // Invalid input: no result, an empty range, a range that ends below its
    // base, and an end that wrapped past zero.
    __ResetPieceMap();
    count = g_logCount;
    CHECK(Arm64BootMemoryFirstMatch(0x81D20000, 0x81D30000, NULL) == OS_EINVALPARAMS);
    CHECK(g_logCount == count + 1);
    __CheckInvalidPiece(0x81D20000, 0x81D20000);
    __CheckInvalidPiece(0x81D20000, 0x81D1FFFF);
    __CheckInvalidPiece(UINT64_MAX - 0x100, UINT64_MAX - 0x100 + 0x200);

    // The lookup does not write to the map.
    __ResetPieceMap();
    memcpy(entriesBefore, entries, sizeof(entries));
    CHECK(Arm64BootMemoryFirstMatch(0x80000000, 0x90000000, &piece) == OS_EOK);
    CHECK(memcmp(entriesBefore, entries, sizeof(entries)) == 0);
}

// Before any map is saved, a lookup fails with OS_ENOENT. It is not logged,
// and the result is left as it was. Must run before anything saves a map.
static void
__TestNothingSaved(void)
{
    struct Arm64BootMemoryRange piece;
    unsigned int                logCount = g_logCount;

    memset(&piece, 0xA5, sizeof(piece));
    CHECK(Arm64BootMemoryFirstMatch(0x81D20000, 0x81D30000, &piece) == OS_ENOENT);
    CHECK(g_logCount == logCount);
    for (size_t i = 0; i < sizeof(piece); i++) {
        CHECK(((const uint8_t*)&piece)[i] == 0xA5);
    }

    // Saving a map that can't be used saves nothing either.
    __Reset();
    boot.Memory.NumberOfEntries = 0;
    CHECK(Arm64BootMemorySaveMap(&boot) == OS_EINVALPARAMS);
    CHECK(Arm64BootMemoryFirstMatch(0x81D20000, 0x81D30000, &piece) == OS_ENOENT);
}

// The kernel saves the map once during boot. MachineMemoryInitialize then
// clears the map fields of the boot information, and lookups must still find
// the entries. A later save of the cleared or a broken descriptor is refused
// and keeps the saved map.
static void
__TestSavedMap(void)
{
    uint64_t savedEntries;

    __ResetPieceMap();
    savedEntries = boot.Memory.Entries;
    boot.Memory.NumberOfEntries = 0;
    boot.Memory.Entries = 0;
    __CheckPiece(0x81D20010, 0x81D20010 + 528, 0x81D20010 + 528,
                 Arm64BootMemoryVisibilityMemoryMap, VBootMemoryType_Reserved, PIECE_RESERVED_ATTRIBUTES);

    // The cleared copy, no boot information, a map without an address and
    // a wrong entry size.
    CHECK(Arm64BootMemorySaveMap(&boot) == OS_EINVALPARAMS);
    CHECK(Arm64BootMemorySaveMap(NULL) == OS_EINVALPARAMS);
    boot.Memory.NumberOfEntries = 5;
    CHECK(Arm64BootMemorySaveMap(&boot) == OS_EINVALPARAMS);
    boot.Memory.Entries = savedEntries;
    boot.Memory.EntrySize++;
    CHECK(Arm64BootMemorySaveMap(&boot) == OS_EINVALPARAMS);
    __CheckPiece(0x81D20010, 0x81D20010 + 528, 0x81D20010 + 528,
                 Arm64BootMemoryVisibilityMemoryMap, VBootMemoryType_Reserved, PIECE_RESERVED_ATTRIBUTES);
    __CheckPiece(0x81E00000, 0x81E01000, 0x81E01000,
                 Arm64BootMemoryVisibilityMemoryMap, VBootMemoryType_ACPI, 0);

    // Only the descriptor is saved. The entries are read where the loader
    // put them, so a change to an entry shows in the next lookup.
    entries[2].Attributes = VBOOT_MEMORY_WC;
    __CheckPiece(0x81D20010, 0x81D20010 + 528, 0x81D20010 + 528,
                 Arm64BootMemoryVisibilityMemoryMap, VBootMemoryType_Reserved, VBOOT_MEMORY_WC);
}

int
main(void)
{
    unsigned int type;

    __TestNothingSaved();

    __Reset();
    CHECK(Arm64ValidateBootMemory(&boot, limit) == OS_EOK);
    CHECK(Arm64BootMemoryIsRam(&entries[0]));
    CHECK(Arm64BootMemoryIsRam(&entries[1]));
    CHECK(!Arm64BootMemoryIsRam(&entries[2]));
    CHECK(!Arm64BootMemoryIsRam(&entries[3]));
    for (type = VBootMemoryType_Firmware; type <= VBootMemoryType_DevicePool; type++) {
        entries[1].Type = type;
        CHECK(Arm64ValidateBootMemory(&boot, limit) == OS_EOK);
        CHECK(Arm64BootMemoryIsRam(&entries[1]));
    }
    __Reset(); boot.Version--;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset(); boot.Memory.EntrySize++;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    // An unknown type is refused, also below the limit.
    __Reset(); entries[2].Type = 99; entries[2].PhysicalBase = 0x42000000;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset(); entries[2].PhysicalBase = UINT64_MAX - 4;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset(); entries[2].Length = 0;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    // RAM above the limit is refused, Reserved there is fine.
    __Reset(); entries[2].Type = VBootMemoryType_Firmware;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset(); entries[2].PhysicalBase = entries[0].PhysicalBase;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    // Two free RAM entries may not overlap either, even though they could
    // share pages after rounding.
    __Reset(); entries[2].PhysicalBase = entries[0].PhysicalBase + 0x1000;
    entries[2].Type = VBootMemoryType_Available;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset(); entries[1].Type = VBootMemoryType_DevicePool;
    entries[1].Attributes = VBOOT_MEMORY_NO_MAP;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset(); entries[0].Attributes = VBOOT_MEMORY_NO_MAP;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);

    // A reserved or no-map byte must not become readable through rounding an
    // adjacent RAM fragment. Equivalent RAM fragments may share the same page.
    __Reset(); entries[1].Length = 0x800;
    entries[2].PhysicalBase = entries[1].PhysicalBase + 0x800;
    entries[2].Length = 0x800;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    entries[2].Type = VBootMemoryType_Firmware;
    CHECK(Arm64ValidateBootMemory(&boot, limit) == OS_EOK);
    entries[2].Attributes = VBOOT_MEMORY_NO_MAP;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    entries[2].Attributes = 0;
    entries[2].Type = VBootMemoryType_DevicePool;
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);

    // Free RAM and a device pool must start and end on page boundaries, even
    // with nothing next to them.
    __Reset(); __AddEntry(VBootMemoryType_Available, 0x50000000, 0x800);
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);
    __Reset(); __AddEntry(VBootMemoryType_DevicePool, 0x50000800, 0x1000);
    CHECK(Arm64ValidateBootMemory(&boot, limit) != OS_EOK);

    __TestCacheRanges();
    __TestHighMemory();
    puts("ARM64 boot memory classification, boundaries, cache ranges and RAM above the limit PASS");
    __TestFirstPiece();
    puts("ARM64 boot memory map pieces PASS");
    __TestSavedMap();
    puts("ARM64 saved boot memory map PASS");
    return 0;
}
