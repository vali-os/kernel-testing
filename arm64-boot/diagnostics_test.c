// Check the data decoding of the UEFI loader's diagnostics screen: the memory
// map summary, the merged range list, memory type lookup, the short names,
// and the MADT GIC decoding. The production boot/uefi/diagnostics-data.c is
// included as it is. It calls no firmware service.
// Built as a freestanding AArch64 program and run under qemu-aarch64.
#include "../../boot/uefi/diagnostics-data.c"

// Linux AArch64 system call numbers used by this freestanding program.
#define SYSCALL_WRITE   64
#define SYSCALL_EXIT    93
#define STANDARD_OUTPUT 1

// Firmware may pad descriptors. Use a stride larger than the structure.
#define TEST_STRIDE     (sizeof(EFI_MEMORY_DESCRIPTOR) + 8)
#define TEST_DESCRIPTORS 10

// MADT layout: a 44 byte table header, then entries of type, length, data.
#define TEST_MADT_GICC_LENGTH 80
#define TEST_MADT_GICD_LENGTH 24
#define TEST_MADT_GICR_LENGTH 16
#define TEST_MADT_ITS_LENGTH  20

static UINT8  g_map[TEST_DESCRIPTORS * TEST_STRIDE] __attribute__((aligned(16)));
static UINTN  g_mapCount;
static UINT8  g_madt[512];
static UINT32 g_madtSize;

static long
__Syscall(
    long number,
    long first,
    long second,
    long third)
{
    register long x0 __asm__("x0") = first;
    register long x1 __asm__("x1") = second;
    register long x2 __asm__("x2") = third;
    register long x8 __asm__("x8") = number;

    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

// Ends the program with a non-zero exit code taken from the failed line.
#define CHECK(value) do { if (!(value)) { __Syscall(SYSCALL_EXIT, 1 + __LINE__ % 250, 0, 0); } } while (0)

void*
memset(
    void*         destination,
    int           value,
    unsigned long length)
{
    UINT8* bytes = destination;

    while (length--) {
        *bytes++ = (UINT8)value;
    }
    return destination;
}

VOID*
EFIAPI
SetMem(
    OUT VOID* Buffer,
    IN  UINTN Length,
    IN  UINT8 Value)
{
    return memset(Buffer, Value, Length);
}

static BOOLEAN
__SameText(
    CONST CHAR16* Left,
    CONST CHAR16* Right)
{
    while (*Left && *Left == *Right) {
        Left++;
        Right++;
    }
    return *Left == *Right;
}

static void
__AddDescriptor(
    UINT32 type,
    UINT64 base,
    UINT64 pages,
    UINT64 attributes)
{
    EFI_MEMORY_DESCRIPTOR* descriptor = (VOID*)(g_map + g_mapCount * TEST_STRIDE);

    // Fill the padding too, so a stride mistake reads wrong values.
    memset(descriptor, 0xa5, TEST_STRIDE);
    descriptor->Type = type;
    descriptor->PhysicalStart = base;
    descriptor->VirtualStart = 0;
    descriptor->NumberOfPages = pages;
    descriptor->Attribute = attributes;
    g_mapCount++;
}

static struct DiagnosticsMemoryMap
__Map(void)
{
    struct DiagnosticsMemoryMap map;

    map.Descriptors = (const EFI_MEMORY_DESCRIPTOR*)g_map;
    map.Size = g_mapCount * TEST_STRIDE;
    map.Stride = TEST_STRIDE;
    return map;
}

// A map with merged and unmerged neighbours, one range with attribute bit 20,
// one with an unknown attribute bit, and one type beyond EfiMaxMemoryType.
static void
__BuildMap(void)
{
    g_mapCount = 0;
    __AddDescriptor(EfiMemoryMappedIO, 0x09000000, 16, EFI_MEMORY_UC | EFI_MEMORY_RUNTIME);
    __AddDescriptor(EfiConventionalMemory, 0x40000000, 0x1000, EFI_MEMORY_WB);
    __AddDescriptor(EfiConventionalMemory, 0x41000000, 2, EFI_MEMORY_WB);
    __AddDescriptor(EfiLoaderData, 0x41002000, 1, EFI_MEMORY_WB);
    __AddDescriptor(EfiReservedMemoryType, 0x80000000, 4, EFI_MEMORY_WB | 0x200000);
    __AddDescriptor(EfiConventionalMemory, 0x100000000ULL, 0x10000, EFI_MEMORY_WB | 0x100000);
    __AddDescriptor(EfiConventionalMemory, 0x300000000ULL, 1, EFI_MEMORY_WB);
    __AddDescriptor(EfiConventionalMemory, 0x300001000ULL, 1, EFI_MEMORY_WB | EFI_MEMORY_UC);
    __AddDescriptor(20, 0x400000000ULL, 1, 0);
}

static void
__TestSummary(void)
{
    struct DiagnosticsMemoryMap     map;
    struct DiagnosticsMemorySummary summary;

    __BuildMap();
    map = __Map();
    DiagnosticsSummarizeMemoryMap(&map, &summary);
    CHECK(summary.DescriptorCount == 9);
    CHECK(summary.ConventionalRanges == 5);
    CHECK(summary.ConventionalBytes == (0x1000 + 2 + 0x10000 + 1 + 1) * EFI_PAGE_SIZE);
    CHECK(summary.TypeBytes[EfiConventionalMemory] == summary.ConventionalBytes);
    CHECK(summary.TypeBytes[EfiLoaderData] == EFI_PAGE_SIZE);
    CHECK(summary.TypeBytes[EfiMemoryMappedIO] == 16 * EFI_PAGE_SIZE);
    CHECK(summary.TypeBytes[EfiMaxMemoryType] == EFI_PAGE_SIZE);
    CHECK(summary.LargestConventionalBase == 0x100000000ULL);
    CHECK(summary.LargestConventionalBytes == 0x10000ULL * EFI_PAGE_SIZE);

    // MMIO, reserved and unknown types are not RAM.
    CHECK(summary.LowestRam == 0x40000000);
    CHECK(summary.HighestRam == 0x300001fffULL);
    CHECK(summary.ConventionalBelow2G && summary.ConventionalBelow4G);
    CHECK(summary.ConventionalBit20Ranges == 1);
    CHECK(summary.UnknownAttributeRanges == 1 && summary.UnknownAttributes == 0x200000);

    // Memory that starts at 2 GiB is below 4 GiB but not below 2 GiB.
    g_mapCount = 0;
    __AddDescriptor(EfiConventionalMemory, 0x80000000ULL, 1, EFI_MEMORY_WB);
    map = __Map();
    DiagnosticsSummarizeMemoryMap(&map, &summary);
    CHECK(!summary.ConventionalBelow2G && summary.ConventionalBelow4G);

    // Only memory above 4 GiB: both flags stay clear.
    g_mapCount = 0;
    __AddDescriptor(EfiConventionalMemory, 0x880000000ULL, 1, EFI_MEMORY_WB);
    map = __Map();
    DiagnosticsSummarizeMemoryMap(&map, &summary);
    CHECK(!summary.ConventionalBelow2G && !summary.ConventionalBelow4G);
    CHECK(summary.LowestRam == 0x880000000ULL && summary.HighestRam == 0x880000fffULL);

    // An empty map gives zeros, not the search start value.
    map.Stride = 0;
    DiagnosticsSummarizeMemoryMap(&map, &summary);
    CHECK(summary.DescriptorCount == 0 && summary.LowestRam == 0 && summary.HighestRam == 0);
}

static void
__TestRanges(void)
{
    struct DiagnosticsMemoryMap   map;
    struct DiagnosticsMemoryRange range;
    UINTN                         cursor = 0;

    __BuildMap();
    map = __Map();
    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range));
    CHECK(range.Type == EfiMemoryMappedIO && range.Base == 0x09000000 && range.Bytes == 16 * EFI_PAGE_SIZE);

    // Two conventional descriptors that follow each other are joined.
    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range));
    CHECK(range.Type == EfiConventionalMemory && range.Base == 0x40000000);
    CHECK(range.Bytes == 0x1002ULL * EFI_PAGE_SIZE && range.Attributes == EFI_MEMORY_WB);
    CHECK(cursor == 3 * TEST_STRIDE);

    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range) && range.Type == EfiLoaderData);
    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range) && range.Type == EfiReservedMemoryType);
    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range) && range.Base == 0x100000000ULL);

    // Neighbours with different attributes stay apart.
    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range));
    CHECK(range.Base == 0x300000000ULL && range.Bytes == EFI_PAGE_SIZE);
    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range));
    CHECK(range.Base == 0x300001000ULL && range.Attributes == (EFI_MEMORY_WB | EFI_MEMORY_UC));

    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range) && range.Type == 20);
    CHECK(!DiagnosticsNextMemoryRange(&map, &cursor, &range));

    // A range at the top of the address space is not joined past the end.
    g_mapCount = 0;
    __AddDescriptor(EfiReservedMemoryType, 0xfffffffffffff000ULL, 1, 0);
    __AddDescriptor(EfiReservedMemoryType, 0, 1, 0);
    map = __Map();
    cursor = 0;
    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range) && range.Bytes == EFI_PAGE_SIZE);
    CHECK(DiagnosticsNextMemoryRange(&map, &cursor, &range) && range.Base == 0);
    CHECK(!DiagnosticsNextMemoryRange(&map, &cursor, &range));
}

static void
__TestTypes(void)
{
    struct DiagnosticsMemoryMap map;

    __BuildMap();
    map = __Map();
    CHECK(DiagnosticsMemoryTypeAt(&map, 0x09000000) == EfiMemoryMappedIO);
    CHECK(DiagnosticsMemoryTypeAt(&map, 0x0900ffff) == EfiMemoryMappedIO);
    CHECK(DiagnosticsMemoryTypeAt(&map, 0x09010000) == MAX_UINT32);
    CHECK(DiagnosticsMemoryTypeAt(&map, 0x41002fff) == EfiLoaderData);
    CHECK(DiagnosticsMemoryTypeAt(&map, 0) == MAX_UINT32);
    map.Stride = 0;
    CHECK(DiagnosticsMemoryTypeAt(&map, 0x09000000) == MAX_UINT32);

    CHECK(__SameText(DiagnosticsMemoryTypeName(EfiConventionalMemory), L"Conv"));
    CHECK(__SameText(DiagnosticsMemoryTypeName(EfiMemoryMappedIO), L"MMIO"));
    CHECK(__SameText(DiagnosticsMemoryTypeName(EfiACPIReclaimMemory), L"ACPIRecl"));
    CHECK(__SameText(DiagnosticsMemoryTypeName(EfiUnacceptedMemoryType), L"Unaccept"));
    CHECK(__SameText(DiagnosticsMemoryTypeName(EfiMaxMemoryType), L"Other"));
    CHECK(__SameText(DiagnosticsMemoryTypeName(MAX_UINT32), L"none"));

    CHECK(__SameText(DiagnosticsPixelFormatName(PixelRedGreenBlueReserved8BitPerColor), L"RGBX8"));
    CHECK(__SameText(DiagnosticsPixelFormatName(PixelBlueGreenRedReserved8BitPerColor), L"BGRX8"));
    CHECK(__SameText(DiagnosticsPixelFormatName(PixelBitMask), L"Mask"));
    CHECK(__SameText(DiagnosticsPixelFormatName(PixelBltOnly), L"BltOnly"));
    CHECK(__SameText(DiagnosticsPixelFormatName(PixelFormatMax), L"Unknown"));
}

static void
__Write64(
    UINT8* bytes,
    UINT64 value)
{
    UINTN index;

    for (index = 0; index < 8; index++) {
        bytes[index] = (UINT8)(value >> (index * 8));
    }
}

static UINT8*
__AppendEntry(
    UINT8 type,
    UINT8 length)
{
    UINT8* entry = g_madt + g_madtSize;

    memset(entry, 0, length);
    entry[0] = type;
    entry[1] = length;
    g_madtSize += length;
    return entry;
}

static void
__AppendCpu(
    UINT64 mpidr,
    UINT64 redistributor)
{
    UINT8* entry = __AppendEntry(11, TEST_MADT_GICC_LENGTH);

    __Write64(entry + 60, redistributor);
    __Write64(entry + 68, mpidr);
}

static void
__AppendDistributor(
    UINT64 base,
    UINT8  version)
{
    UINT8* entry = __AppendEntry(12, TEST_MADT_GICD_LENGTH);

    __Write64(entry + 8, base);
    entry[20] = version;
}

static void
__AppendRedistributorRange(
    UINT64 base,
    UINT32 length)
{
    UINT8* entry = __AppendEntry(14, TEST_MADT_GICR_LENGTH);

    __Write64(entry + 4, base);
    entry[12] = (UINT8)length;
    entry[13] = (UINT8)(length >> 8);
    entry[14] = (UINT8)(length >> 16);
    entry[15] = (UINT8)(length >> 24);
}

static void
__AppendIts(
    UINT64 base)
{
    UINT8* entry = __AppendEntry(15, TEST_MADT_ITS_LENGTH);

    __Write64(entry + 8, base);
}

static void
__TestMadt(void)
{
    struct DiagnosticsMadt madt;

    // Per-CPU redistributors. MPIDR bit 31 (RES1) and bit 30 (U) are not
    // part of the affinity, so the boot CPU's MPIDR still matches.
    memset(g_madt, 0, sizeof(g_madt));
    g_madtSize = 44;
    __AppendCpu(0x000, 0x080a0000);
    __AppendCpu(0x100, 0x080c0000);
    __AppendDistributor(0x08000000, 3);
    __AppendIts(0x08080000);
    __AppendIts(0x080a0000);
    DiagnosticsDecodeMadt(g_madt, g_madtSize, 0xc0000100ULL, &madt);
    CHECK(madt.CpuEntries == 2 && madt.RedistributorBase == 0x080c0000);
    CHECK(madt.DistributorBase == 0x08000000 && madt.GicVersion == 3);
    CHECK(madt.RedistributorEntries == 0);
    CHECK(madt.ItsEntries == 2 && madt.FirstItsBase == 0x08080000);

    // A boot CPU that the MADT does not list has no redistributor.
    DiagnosticsDecodeMadt(g_madt, g_madtSize, 0x80000200ULL, &madt);
    CHECK(madt.CpuEntries == 2 && madt.RedistributorBase == 0);

    // GICR ranges replace the per-CPU addresses. The range entry ends the
    // table, so reading its length must stay inside the entry.
    memset(g_madt, 0, sizeof(g_madt));
    g_madtSize = 44;
    __AppendCpu(0x000, 0x080a0000);
    __AppendDistributor(0x17a00000, 4);
    __AppendRedistributorRange(0x17a60000, 0x1c0000);
    __AppendRedistributorRange(0x17c60000, 0x40000);
    DiagnosticsDecodeMadt(g_madt, g_madtSize, 0x80000000ULL, &madt);
    CHECK(madt.GicVersion == 4 && madt.DistributorBase == 0x17a00000);
    CHECK(madt.RedistributorEntries == 2 && madt.RedistributorBase == 0);
    CHECK(madt.FirstRedistributorRange == 0x17a60000 && madt.FirstRedistributorLength == 0x1c0000);
    CHECK(madt.ItsEntries == 0);

    // A short CPU entry is skipped. An entry that runs past the table stops
    // the walk, and so does a zero length.
    memset(g_madt, 0, sizeof(g_madt));
    g_madtSize = 44;
    __AppendEntry(11, 40);
    __AppendDistributor(0x08000000, 2);
    __AppendEntry(15, 0);
    // The zero length entry still takes its type and length bytes.
    g_madtSize += 2;
    __AppendIts(0x08080000);
    DiagnosticsDecodeMadt(g_madt, g_madtSize, 0, &madt);
    CHECK(madt.CpuEntries == 0 && madt.GicVersion == 2 && madt.ItsEntries == 0);

    memset(g_madt, 0, sizeof(g_madt));
    g_madtSize = 44;
    __AppendDistributor(0x08000000, 3);
    __AppendIts(0x08080000);
    DiagnosticsDecodeMadt(g_madt, g_madtSize - 1, 0, &madt);
    CHECK(madt.DistributorBase == 0x08000000 && madt.ItsEntries == 0);
}

void
_start(void)
{
    static const char message[] = "UEFI loader diagnostics decoding: PASS\n";

    __TestSummary();
    __TestRanges();
    __TestTypes();
    __TestMadt();

    __Syscall(SYSCALL_WRITE, STANDARD_OUTPUT, (long)message, sizeof(message) - 1);
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
