// Check the data decoding of the UEFI loader's diagnostics screen: the memory
// map summary, the merged range list, memory type lookup, the short names,
// the MADT GIC decoding, the IORT walk and SMMUv3 fields, and for the
// Zenbook checks the memory attribute names, the MCFG windows, the IORT check
// that guards them, the USB and MMU-500 register decoders, the xHCI extended
// capability walk, the MMU-500 context bank decoders, the page table walk and
// its input addresses, and the survey of the whole MMU-500. Made-up values
// are used, and the register values the Zenbook gave on 2026-12-07 as fixed
// cases. The production boot/uefi/diagnostics-data.c is included as it is.
// It calls no firmware service.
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

void*
memcpy(
    void*         destination,
    const void*   source,
    unsigned long length)
{
    UINT8*       to = destination;
    const UINT8* from = source;

    while (length--) {
        *to++ = *from++;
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

static UINT8  g_iort[1024] __attribute__((aligned(8)));
static UINT32 g_iortSize;
static UINT32 g_iortNodes;

static void
__Write32(
    UINT8* bytes,
    UINT32 value)
{
    UINTN index;

    for (index = 0; index < 4; index++) {
        bytes[index] = (UINT8)(value >> (index * 8));
    }
}

// Appends an IORT node with a fixed part of fixed bytes and maps ID
// mappings after it. Returns the node's offset.
static UINT32
__AddIortNode(
    UINT8  type,
    UINT8  revision,
    UINT32 fixed,
    UINT32 maps)
{
    UINT32 offset = g_iortSize;
    UINT8* node = g_iort + offset;
    UINT32 length = fixed + maps * 20;

    memset(node, 0, length);
    node[0] = type;
    node[1] = (UINT8)length;
    node[2] = (UINT8)(length >> 8);
    node[3] = revision;
    __Write32(node + 8, maps);
    __Write32(node + 12, maps ? fixed : 0);
    g_iortSize += length;
    g_iortNodes++;
    __Write32(g_iort + 36, g_iortNodes);
    return offset;
}

static void
__SetIortMapping(
    UINT32 node,
    UINT32 input,
    UINT32 count,
    UINT32 output,
    UINT32 target)
{
    UINT8* mapping = g_iort + node + (g_iort[node + 12] | (g_iort[node + 13] << 8));

    __Write32(mapping, input);
    __Write32(mapping + 4, count);
    __Write32(mapping + 8, output);
    __Write32(mapping + 12, target);
}

// An IORT like the laptop's: an ITS group, an SMMUv3 labelled revision 0
// with its mapping at 68, PCI roots in the four address size layouts, and an
// SMMUv1/v2 unit. Nodes of other types are skipped.
static void
__TestIort(void)
{
    struct DiagnosticsIortNode node;
    UINT32                     its, v3, layout, trueRev0, rev3, reserved, mmu500;
    UINT32                     index = 0;

    memset(g_iort, 0, sizeof(g_iort));
    g_iortSize = 48;
    g_iortNodes = 0;
    __Write32(g_iort + 40, 48);
    its = __AddIortNode(0, 1, 24, 0);
    v3 = __AddIortNode(DIAGNOSTICS_IORT_SMMU_V3, 0, 68, 1);
    __Write64(g_iort + v3 + 16, 0x15480000);
    __Write32(g_iort + v3 + 24, 1);
    __Write32(g_iort + v3 + 44, 4100);
    __Write32(g_iort + v3 + 48, 0);
    __Write32(g_iort + v3 + 52, 4096);
    __Write32(g_iort + v3 + 56, 4098);
    __SetIortMapping(v3, 0, 0x7ffff, 0, its);
    layout = __AddIortNode(DIAGNOSTICS_IORT_PCI, 0, 36, 1);
    __Write32(g_iort + layout + 28, 5);
    g_iort[layout + 32] = 40;
    __SetIortMapping(layout, 0, 0xffff, 0x50000, v3);
    trueRev0 = __AddIortNode(DIAGNOSTICS_IORT_PCI, 0, 32, 1);
    rev3 = __AddIortNode(DIAGNOSTICS_IORT_PCI, 3, 36, 0);
    g_iort[rev3 + 32] = 44;
    g_iort[rev3 + 33] = 0x1f;
    reserved = __AddIortNode(DIAGNOSTICS_IORT_PCI, 0, 36, 0);
    g_iort[reserved + 32] = 40;
    g_iort[reserved + 35] = 1;
    mmu500 = __AddIortNode(DIAGNOSTICS_IORT_SMMU, 3, 76, 0);
    __Write64(g_iort + mmu500 + 16, 0x15000000);
    __Write64(g_iort + mmu500 + 24, 0x80000);
    __Write32(g_iort + mmu500 + 32, 3);

    CHECK(DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
    CHECK(node.Type == DIAGNOSTICS_IORT_SMMU_V3 && node.Offset == v3 && node.Revision == 0);
    CHECK(node.Base == 0x15480000 && node.Flags == 1);
    CHECK(node.Gsivs[0] == 4100 && node.Gsivs[1] == 0 && node.Gsivs[2] == 4096 && node.Gsivs[3] == 4098);
    CHECK(node.MappingCount == 1 && node.IdCount == 0x7ffff && node.OutputReference == its);

    CHECK(DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
    CHECK(node.Type == DIAGNOSTICS_IORT_PCI && node.Segment == 5 && node.AddressBits == 40);
    CHECK(node.AddressSize == DiagnosticsAddressSizeStatedRevision0Layout);
    CHECK(node.InputBase == 0 && node.IdCount == 0xffff && node.OutputBase == 0x50000 && node.OutputReference == v3);

    CHECK(DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
    CHECK(node.Offset == trueRev0 && node.AddressSize == DiagnosticsAddressSizeNotStated && node.AddressBits == 0);
    CHECK(DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
    CHECK(node.Offset == rev3 && node.AddressSize == DiagnosticsAddressSizeStated && node.AddressBits == 44);
    CHECK(DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
    CHECK(node.Offset == reserved && node.AddressSize == DiagnosticsAddressSizeNotStatedReservedBytes);
    CHECK(node.AddressBits == 0);
    CHECK(DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
    CHECK(node.Type == DIAGNOSTICS_IORT_SMMU && node.Base == 0x15000000 && node.Span == 0x80000 && node.Model == 3);
    CHECK(!DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
    CHECK(__SameText(DiagnosticsAddressSizeName(DiagnosticsAddressSizeStatedRevision0Layout),
        L"rev 1 layout under label 0"));

    // A node that runs past the table ends the walk, and so does a mapping
    // array that runs past its node.
    index = 0;
    CHECK(!DiagnosticsNextIortNode(g_iort, v3 + 40, &index, &node));
    g_iort[layout + 8] = 2;
    index = 2;
    CHECK(!DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
    g_iort[layout + 8] = 1;

    // A short table has no nodes.
    index = 0;
    CHECK(!DiagnosticsNextIortNode(g_iort, 40, &index, &node));

    // An SMMUv3 node too short for its interrupt fields ends the walk.
    memset(g_iort, 0, sizeof(g_iort));
    g_iortSize = 48;
    g_iortNodes = 0;
    __Write32(g_iort + 40, 48);
    __AddIortNode(DIAGNOSTICS_IORT_SMMU_V3, 0, 56, 0);
    index = 0;
    CHECK(!DiagnosticsNextIortNode(g_iort, g_iortSize, &index, &node));
}

// The SMMUv3 register decoders, with known values.
static void
__TestSmmuDecoders(void)
{
    CHAR16 text[DIAGNOSTICS_DECODE_LENGTH];

    DiagnosticsDescribeSmmuIdr0((1U << 27) | (1U << 24) | (1U << 18) | (1U << 13) | (1U << 4) | (2U << 2) | 3U, text);
    CHECK(__SameText(text, L"S1 S2 2-level COHACC MSI VMID16 terminate only TTF AArch64"));
    // ST_LEVEL 2 is reserved, so no two-level table is claimed.
    DiagnosticsDescribeSmmuIdr0((2U << 27) | (2U << 24) | (1U << 10) | (3U << 2) | 1U, text);
    CHECK(__SameText(text, L"S2 ATS stall forced TTF both"));
    DiagnosticsDescribeSmmuIdr1((19U << 21) | (19U << 16) | (20U << 6) | 19U | (1U << 30), text);
    CHECK(__SameText(text, L"SID bits 19, SSID bits 20, CMDQ log2 19, EVTQ log2 19 tables preset"));
    DiagnosticsDescribeSmmuIdr3(1U << 10, text);
    CHECK(__SameText(text, L"range invalidation"));
    DiagnosticsDescribeSmmuIdr3(0, text);
    CHECK(__SameText(text, L"no range invalidation"));
    DiagnosticsDescribeSmmuIdr5(4U | (1U << 4) | (1U << 6), text);
    CHECK(__SameText(text, L"OAS 44 bits, granules 4K 64K"));
    DiagnosticsDescribeSmmuIdr5(7U | (1U << 5), text);
    CHECK(__SameText(text, L"OAS reserved, granules 16K"));
    DiagnosticsDescribeSmmuCr0(0, text);
    CHECK(__SameText(text, L"all off"));
    DiagnosticsDescribeSmmuCr0(0xdU, text);
    CHECK(__SameText(text, L"SMMUEN EVTQEN CMDQEN"));
    DiagnosticsDescribeSmmuCr0(0x12U, text);
    CHECK(__SameText(text, L"PRIQEN ATSCHK"));
    DiagnosticsDescribeSmmuGbpa(1U << 20, text);
    CHECK(__SameText(text, L"ABORT (DMA refused while off)"));
    DiagnosticsDescribeSmmuGbpa(1U << 31, text);
    CHECK(__SameText(text, L"bypass while off UPDATE pending"));
    DiagnosticsDescribeSmmuGerror(0x101U, 0x001U, text);
    CHECK(__SameText(text, L"SFM_ERR"));
    DiagnosticsDescribeSmmuGerror(0x1fdU, 0x1fdU, text);
    CHECK(__SameText(text, L"no active errors"));
    DiagnosticsDescribeSmmuGerror(0x5U, 0x0U, text);
    CHECK(__SameText(text, L"CMDQ_ERR EVTQ_ABT"));
    DiagnosticsDescribeSmmuStreamTable((1U << 16) | (8U << 6) | 19U, text);
    CHECK(__SameText(text, L"two-level, LOG2SIZE 19, SPLIT 8"));
    DiagnosticsDescribeSmmuStreamTable(5U, text);
    CHECK(__SameText(text, L"linear, LOG2SIZE 5, SPLIT 0"));
}

// The GIC ITS register decoders, with known values.
static void
__TestItsDecoders(void)
{
    CHAR16 text[DIAGNOSTICS_DECODE_LENGTH];

    // Physical LPIs, 8-byte ITT entries, 16 event ID bits, 20 device ID bits,
    // redistributors named by processor number.
    DiagnosticsDescribeItsTyper(1ULL | (7ULL << 4) | (15ULL << 8) | (19ULL << 13), text);
    CHECK(__SameText(text, L"phys, ITT 8 B, IDbits 16, Devbits 20"));
    // Every field set: the longest text.
    DiagnosticsDescribeItsTyper(0xbULL | (11ULL << 4) | (31ULL << 8) | (31ULL << 13) | (1ULL << 19) |
        (4ULL << 24) | (15ULL << 32) | (1ULL << 36), text);
    CHECK(__SameText(text, L"phys virt CCT, ITT 12 B, IDbits 32, Devbits 32, PTA, HCC 4, CIDbits 16"));
    // CIDbits without CIL is not valid, so it is left out.
    DiagnosticsDescribeItsTyper(1ULL | (7ULL << 4) | (15ULL << 8) | (15ULL << 13) | (15ULL << 32), text);
    CHECK(__SameText(text, L"phys, ITT 8 B, IDbits 16, Devbits 16"));

    // A valid two-level device table of 8-byte entries in two 64 KiB pages.
    DiagnosticsDescribeItsBaser((1ULL << 63) | (1ULL << 62) | (1ULL << 56) | (7ULL << 48) | (2ULL << 8) | 1ULL,
        text);
    CHECK(__SameText(text, L"valid indirect devices, entry 8 B, 64K pages x 2"));
    // A valid flat collection table: valid does not mean indirect.
    DiagnosticsDescribeItsBaser((1ULL << 63) | (4ULL << 56) | (15ULL << 48), text);
    CHECK(__SameText(text, L"valid collections, entry 16 B, 4K pages x 1"));
    // A collection table that firmware did not set up, one 4 KiB page.
    DiagnosticsDescribeItsBaser((4ULL << 56) | (15ULL << 48), text);
    CHECK(__SameText(text, L"not valid collections, entry 16 B, 4K pages x 1"));
    DiagnosticsDescribeItsBaser((2ULL << 56) | (31ULL << 48) | (1ULL << 8) | 255ULL, text);
    CHECK(__SameText(text, L"not valid vPEs, entry 32 B, 16K pages x 256"));
    // Page size 3 is read as 64 KiB, as the architecture says.
    DiagnosticsDescribeItsBaser((1ULL << 56) | (3ULL << 8), text);
    CHECK(__SameText(text, L"not valid devices, entry 1 B, 64K pages x 1"));
    // Type 0 has no table, whatever the other fields hold.
    DiagnosticsDescribeItsBaser((1ULL << 63) | (7ULL << 48) | 3ULL, text);
    CHECK(__SameText(text, L"unused"));
}

// Memory map lookup of one descriptor, and the attribute names.
static void
__TestMemoryAttributes(void)
{
    struct DiagnosticsMemoryMap   map;
    struct DiagnosticsMemoryRange range;
    CHAR16                        text[DIAGNOSTICS_DECODE_LENGTH];

    __BuildMap();
    map = __Map();
    CHECK(DiagnosticsMemoryDescriptorAt(&map, 0x0900f000, &range));
    CHECK(range.Type == EfiMemoryMappedIO && range.Base == 0x09000000 && range.Bytes == 16 * EFI_PAGE_SIZE);
    CHECK(range.Attributes == (EFI_MEMORY_UC | EFI_MEMORY_RUNTIME));

    // Descriptors are not joined: the second conventional descriptor is its
    // own range.
    CHECK(DiagnosticsMemoryDescriptorAt(&map, 0x41001000, &range));
    CHECK(range.Base == 0x41000000 && range.Bytes == 2 * EFI_PAGE_SIZE);
    CHECK(!DiagnosticsMemoryDescriptorAt(&map, 0x09010000, &range) && range.Type == 0 && range.Attributes == 0);
    map.Stride = 0;
    CHECK(!DiagnosticsMemoryDescriptorAt(&map, 0x09000000, &range));

    DiagnosticsDescribeMemoryAttributes(EFI_MEMORY_UC | EFI_MEMORY_RUNTIME, text);
    CHECK(__SameText(text, L"UC RUNTIME"));
    DiagnosticsDescribeMemoryAttributes(EFI_MEMORY_UC | EFI_MEMORY_WC | EFI_MEMORY_WT | EFI_MEMORY_WB |
        EFI_MEMORY_RP | EFI_MEMORY_XP | EFI_MEMORY_RO | EFI_MEMORY_RUNTIME, text);
    CHECK(__SameText(text, L"UC WC WT WB RP XP RO RUNTIME"));
    DiagnosticsDescribeMemoryAttributes(EFI_MEMORY_WB | DIAGNOSTICS_ATTRIBUTE_BIT20, text);
    CHECK(__SameText(text, L"WB"));
    DiagnosticsDescribeMemoryAttributes(0, text);
    CHECK(__SameText(text, L"no cache or protection bits"));
}

static void
__TestMcfg(void)
{
    struct DiagnosticsMcfgWindow windows[2];
    UINT8                        table[44 + 3 * 16];
    UINT32                       index;

    memset(table, 0, sizeof(table));
    for (index = 0; index < 3; index++) {
        UINT8* entry = table + 44 + index * 16;

        __Write64(entry, 0x200000000ULL + index * 0x10000000ULL);
        entry[8] = (UINT8)(index + 1);
        entry[10] = 0;
        entry[11] = (UINT8)(0x10 * (index + 1));
    }

    CHECK(DiagnosticsReadMcfgWindows(table, sizeof(table), windows, 2) == 3);
    CHECK(windows[0].Base == 0x200000000ULL && windows[0].Segment == 1 && windows[0].LastBus == 0x10);
    CHECK(windows[1].Base == 0x210000000ULL && windows[1].Segment == 2 && windows[1].FirstBus == 0);

    // A cut-short last entry is not counted, and a table without room for
    // entries has none.
    CHECK(DiagnosticsReadMcfgWindows(table, sizeof(table) - 1, windows, 2) == 2);
    CHECK(DiagnosticsReadMcfgWindows(table, 43, windows, 2) == 0);
}

// Adds a named component with Name, padded to Fixed bytes, and one ID
// mapping. Returns the node offset.
static UINT32
__AddNamedComponent(
    CONST char* Name,
    UINT32      Fixed,
    UINT32      Stream,
    UINT32      Target)
{
    UINT32 node = __AddIortNode(1, 4, Fixed, 1);
    UINT32 index;

    for (index = 0; Name[index] && 29 + index < Fixed; index++) {
        g_iort[node + 29 + index] = (UINT8)Name[index];
    }
    __SetIortMapping(node, 0, 0, Stream, Target);
    return node;
}

// Adds an SMMUv1/v2 node with a base and a model. Returns the node offset.
static UINT32
__AddSmmuNode(
    UINT64 Base,
    UINT32 Model)
{
    UINT32 node = __AddIortNode(DIAGNOSTICS_IORT_SMMU, 0, 76, 0);

    __Write64(g_iort + node + 16, Base);
    __Write64(g_iort + node + 24, 0x100000);
    __Write32(g_iort + node + 32, Model);
    return node;
}

static void
__StartIort(void)
{
    memset(g_iort, 0, sizeof(g_iort));
    g_iortSize = 48;
    g_iortNodes = 0;
    __Write32(g_iort + 40, 48);
}

// The Zenbook check, on made-up tables that hold the facts it looks for.
static void
__TestZenbookGate(void)
{
    UINT32 other, mmu500, usb3;

    // The laptop's layout: a second MMU-500 comes first, then the one at
    // 0x15000000, then \_SB.USB3 as stream 0xda0 on it.
    __StartIort();
    other = __AddSmmuNode(0x3da0000, 3);
    mmu500 = __AddSmmuNode(DIAGNOSTICS_ZENBOOK_MMU500, 3);
    usb3 = __AddNamedComponent("\\_SB.USB3", 48, DIAGNOSTICS_ZENBOOK_USB3_STREAM, mmu500);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, g_iortSize) == DiagnosticsZenbookGateOpen);
    CHECK(__SameText(DiagnosticsZenbookGateText(DiagnosticsZenbookGateOpen), L"the IORT matches the Zenbook's"));

    // The stream on the other unit, or another stream on the right unit.
    __SetIortMapping(usb3, 0, 0, DIAGNOSTICS_ZENBOOK_USB3_STREAM, other);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, g_iortSize) == DiagnosticsZenbookGateUsb3Elsewhere);
    __SetIortMapping(usb3, 0, 0, DIAGNOSTICS_ZENBOOK_USB3_STREAM + 1, mmu500);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, g_iortSize) == DiagnosticsZenbookGateUsb3Elsewhere);
    CHECK(__SameText(DiagnosticsZenbookGateText(DiagnosticsZenbookGateUsb3Elsewhere),
        L"\\_SB.USB3 is not stream 0xda0 on the MMU-500"));

    // A second mapping can carry the stream.
    __StartIort();
    mmu500 = __AddSmmuNode(DIAGNOSTICS_ZENBOOK_MMU500, 3);
    usb3 = __AddIortNode(1, 4, 48, 2);
    memcpy(g_iort + usb3 + 29, "\\_SB_.USB3", 10);
    __SetIortMapping(usb3, 0, 0, 0x100, mmu500);
    __Write32(g_iort + usb3 + 48 + 20 + 8, DIAGNOSTICS_ZENBOOK_USB3_STREAM);
    __Write32(g_iort + usb3 + 48 + 20 + 12, mmu500);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, g_iortSize) == DiagnosticsZenbookGateOpen);

    // Names that only start like \_SB.USB3, and a name without its NUL byte
    // inside the node's fixed part.
    __StartIort();
    mmu500 = __AddSmmuNode(DIAGNOSTICS_ZENBOOK_MMU500, 3);
    __AddNamedComponent("\\_SB.USB30", 48, DIAGNOSTICS_ZENBOOK_USB3_STREAM, mmu500);
    __AddNamedComponent("\\_SB.USB3", 29 + 9, DIAGNOSTICS_ZENBOOK_USB3_STREAM, mmu500);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, g_iortSize) == DiagnosticsZenbookGateNoUsb3);

    // The unit at another address, or of another model.
    __StartIort();
    mmu500 = __AddSmmuNode(DIAGNOSTICS_ZENBOOK_MMU500 + 0x1000, 3);
    __AddNamedComponent("\\_SB.USB3", 48, DIAGNOSTICS_ZENBOOK_USB3_STREAM, mmu500);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, g_iortSize) == DiagnosticsZenbookGateNoMmu500);
    __StartIort();
    mmu500 = __AddSmmuNode(DIAGNOSTICS_ZENBOOK_MMU500, 2);
    __AddNamedComponent("\\_SB.USB3", 48, DIAGNOSTICS_ZENBOOK_USB3_STREAM, mmu500);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, g_iortSize) == DiagnosticsZenbookGateNoMmu500);

    // A table cut inside the named component ends the walk.
    __StartIort();
    mmu500 = __AddSmmuNode(DIAGNOSTICS_ZENBOOK_MMU500, 3);
    usb3 = __AddNamedComponent("\\_SB.USB3", 48, DIAGNOSTICS_ZENBOOK_USB3_STREAM, mmu500);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, usb3 + 40) == DiagnosticsZenbookGateNoUsb3);

    CHECK(DiagnosticsCheckZenbookIort(NULL, 0) == DiagnosticsZenbookGateNoIort);
    CHECK(DiagnosticsCheckZenbookIort(g_iort, 40) == DiagnosticsZenbookGateNoIort);
}

// The USB register decoders, with made-up values.
static void
__TestUsbDecoders(void)
{
    CHAR16 text[DIAGNOSTICS_DECODE_LENGTH];
    UINT32 operational;
    UINT32 ports;

    DiagnosticsDescribeDwc3Id(0x5533290aU, text);
    CHECK(__SameText(text, L"DWC_usb3 core, release 0x290a"));
    DiagnosticsDescribeDwc3Id(0x33310000U, text);
    CHECK(__SameText(text, L"DWC_usb31 core, low 16 bits 0x0"));
    DiagnosticsDescribeDwc3Id(0x3332abcdU, text);
    CHECK(__SameText(text, L"DWC_usb32 core, low 16 bits 0xabcd"));
    DiagnosticsDescribeDwc3Id(0x12340000U, text);
    CHECK(__SameText(text, L"unknown core ID 0x1234"));
    DiagnosticsDescribeDwc3Id(0xffffffffU, text);
    CHECK(__SameText(text, L"all bits set: the block does not answer (off?)"));
    DiagnosticsDescribeDwc3Id(0, text);
    CHECK(__SameText(text, L"zero: no DWC3 core answers here"));

    DiagnosticsDescribeDwc3Hwparams0(0x20402005U, text);
    CHECK(__SameText(text, L"built for host only"));
    DiagnosticsDescribeDwc3Hwparams0(0x2U, text);
    CHECK(__SameText(text, L"built for dual role"));
    DiagnosticsDescribeDwc3Hwparams0(0x0U, text);
    CHECK(__SameText(text, L"built for device only"));

    DiagnosticsDescribeDwc3Gctl(0x1000U, text);
    CHECK(__SameText(text, L"port set to host"));
    DiagnosticsDescribeDwc3Gctl(0x2000U, text);
    CHECK(__SameText(text, L"port set to device"));
    DiagnosticsDescribeDwc3Gctl(0x3800U, text);
    CHECK(__SameText(text, L"port set to OTG, core held in soft reset"));
    DiagnosticsDescribeDwc3Gctl(0x0U, text);
    CHECK(__SameText(text, L"port direction not set"));

    DiagnosticsDescribeXhciCapability(0x01100020U, text);
    CHECK(__SameText(text, L"CAPLENGTH 0x20, xHCI version 1.10"));
    DiagnosticsDescribeXhciCapability(0x01000080U, text);
    CHECK(__SameText(text, L"CAPLENGTH 0x80, xHCI version 1.00"));
    DiagnosticsDescribeXhciHcsParams1(0x06000840U, text);
    CHECK(__SameText(text, L"slots 64, interrupters 8, ports 6"));
    DiagnosticsDescribeXhciHccParams1(0x01100005U, text);
    CHECK(__SameText(text, L"64-bit DMA, 64-byte contexts, extended capabilities at 0x440"));
    DiagnosticsDescribeXhciHccParams1(0, text);
    CHECK(__SameText(text, L"32-bit DMA only, 32-byte contexts, no extended capabilities"));

    DiagnosticsDescribeXhciCommand(0x5U, text);
    CHECK(__SameText(text, L"run bit set (driver runs it), interrupts on"));
    DiagnosticsDescribeXhciCommand(0x2U, text);
    CHECK(__SameText(text, L"run bit clear (stopped), reset in progress"));
    DiagnosticsDescribeXhciStatus(0x1U, text);
    CHECK(__SameText(text, L"halted"));
    DiagnosticsDescribeXhciStatus(0x4U, text);
    CHECK(__SameText(text, L"running, host system error"));
    DiagnosticsDescribeXhciStatus(0x1819U, text);
    CHECK(__SameText(text, L"halted, controller error, not ready, event pending, port change"));

    DiagnosticsDescribeXhciPort(0x0e03U, text);
    CHECK(__SameText(text, L"connected, enabled, powered, high speed, link U0"));
    DiagnosticsDescribeXhciPort(0x02a0U, text);
    CHECK(__SameText(text, L"not connected, disabled, powered, link RxDetect"));
    DiagnosticsDescribeXhciPort(0x0098U, text);
    CHECK(__SameText(text, L"not connected, disabled, no power, over-current, in reset, link disabled"));
    DiagnosticsDescribeXhciPort(0x1603U, text);
    CHECK(__SameText(text, L"connected, enabled, powered, SuperSpeedPlus, link U0"));
    DiagnosticsDescribeXhciPort(0x2661U, text);
    CHECK(__SameText(text, L"connected, disabled, powered, speed 9, link U3 (suspended)"));

    CHECK(DiagnosticsXhciLayout(0x01100020U, 0x06000840U, &operational, &ports));
    CHECK(operational == 0x20 && ports == 6);
    CHECK(!DiagnosticsXhciLayout(0xffffffffU, 0x06000840U, &operational, &ports));
    CHECK(operational == 0 && ports == 0);
    CHECK(!DiagnosticsXhciLayout(0x01100020U, 0xffffffffU, &operational, &ports));
    CHECK(!DiagnosticsXhciLayout(0x01100010U, 0x06000840U, &operational, &ports));
    CHECK(!DiagnosticsXhciLayout(0x01100022U, 0x06000840U, &operational, &ports));
    CHECK(!DiagnosticsXhciLayout(0x01100020U, 0x00000840U, &operational, &ports));

    // The values USB3 gave on the Zenbook in the first run (2026-12-07).
    DiagnosticsDescribeDwc3Id(0x33313130U, text);
    CHECK(__SameText(text, L"DWC_usb31 core, low 16 bits 0x3130"));
    DiagnosticsDescribeDwc3Hwparams0(0x40208009U, text);
    CHECK(__SameText(text, L"built for host only"));
    DiagnosticsDescribeDwc3Gctl(0x00101005U, text);
    CHECK(__SameText(text, L"port set to host"));
    DiagnosticsDescribeXhciCapability(0x01200030U, text);
    CHECK(__SameText(text, L"CAPLENGTH 0x30, xHCI version 1.20"));
    DiagnosticsDescribeXhciHcsParams1(0x04000340U, text);
    CHECK(__SameText(text, L"slots 64, interrupters 3, ports 4"));
    DiagnosticsDescribeXhciHccParams1(0x0120ffc5U, text);
    CHECK(__SameText(text, L"64-bit DMA, 64-byte contexts, extended capabilities at 0x480"));
    DiagnosticsDescribeXhciCommand(0x1U, text);
    CHECK(__SameText(text, L"run bit set (driver runs it)"));
    DiagnosticsDescribeXhciStatus(0x18U, text);
    CHECK(__SameText(text, L"running, event pending, port change"));
    DiagnosticsDescribeXhciPort(0x00000e03U, text);
    CHECK(__SameText(text, L"connected, enabled, powered, high speed, link U0"));
    DiagnosticsDescribeXhciPort(0x000002a0U, text);
    CHECK(__SameText(text, L"not connected, disabled, powered, link RxDetect"));
    DiagnosticsDescribeXhciPort(0x00001203U, text);
    CHECK(__SameText(text, L"connected, enabled, powered, SuperSpeed, link U0"));
    CHECK(DiagnosticsXhciLayout(0x01200030U, 0x04000340U, &operational, &ports));
    CHECK(operational == 0x30 && ports == 4);
}

// A made-up xHCI window for the extended capability walk. Reads past the
// window are refused, and every read is counted.
#define TEST_XHCI_WINDOW 0x8000U

static UINT32 g_xhci[TEST_XHCI_WINDOW / 4];
static UINT32 g_xhciReads;
static UINT32 g_xhciRefuseAt;

static BOOLEAN
__ReadXhci(
    VOID*   Context,
    UINT32  Offset,
    UINT32* Value)
{
    (VOID)Context;
    if (Offset >= TEST_XHCI_WINDOW || (Offset & 3U) || (g_xhciRefuseAt && Offset == g_xhciRefuseAt)) {
        return FALSE;
    }
    g_xhciReads++;
    *Value = g_xhci[Offset / 4];
    return TRUE;
}

static void
__ResetXhci(
    UINT32 Fill)
{
    UINT32 index;

    for (index = 0; index < TEST_XHCI_WINDOW / 4; index++) {
        g_xhci[index] = Fill;
    }
    g_xhciReads = 0;
    g_xhciRefuseAt = 0;
}

// The extended capability walk: two supported protocol capabilities after a
// legacy one, lists that run on or leave the window, and the texts.
static void
__TestXhciCapabilities(void)
{
    struct DiagnosticsXhciCapabilities list;
    CHAR16                             text[DIAGNOSTICS_DECODE_LENGTH];

    // Legacy support at 0x480 (next 4 words), USB 2.00 at 0x490 for ports 1
    // and 2 (next 8 words), USB 3.10 at 0x4b0 for ports 3 and 4, the end.
    __ResetXhci(0);
    g_xhci[0x480 / 4] = 0x00000401U;
    g_xhci[0x490 / 4] = 0x02000802U;
    g_xhci[0x494 / 4] = 0x20425355U;
    g_xhci[0x498 / 4] = 0x00000201U;
    g_xhci[0x4b0 / 4] = 0x03100002U;
    g_xhci[0x4b4 / 4] = 0x20425355U;
    g_xhci[0x4b8 / 4] = 0x00000203U;
    DiagnosticsWalkXhciCapabilities(0x0120ffc5U, TEST_XHCI_WINDOW, __ReadXhci, NULL, &list);
    CHECK(list.End == DiagnosticsXhciListComplete && list.Count == 3);
    CHECK(g_xhciReads == 7);
    CHECK(list.Capabilities[0].Offset == 0x480 && list.Capabilities[0].Header == 0x00000401U);
    CHECK(list.Capabilities[1].Offset == 0x490 && list.Capabilities[1].Ports == 0x00000201U);
    CHECK(list.Capabilities[2].Offset == 0x4b0 && list.Capabilities[2].Name == 0x20425355U);
    DiagnosticsDescribeXhciExtended(&list.Capabilities[0], text);
    CHECK(__SameText(text, L"ID 1, USB legacy support"));
    DiagnosticsDescribeXhciExtended(&list.Capabilities[1], text);
    CHECK(__SameText(text, L"USB 2.00, ports 1 to 2"));
    DiagnosticsDescribeXhciExtended(&list.Capabilities[2], text);
    CHECK(__SameText(text, L"USB 3.10, ports 3 to 4"));
    CHECK(__SameText(DiagnosticsXhciListEndText(list.End), L"end of the list"));

    // One port, no ports, another name, and an ID that is not decoded.
    list.Capabilities[0].Header = 0x03200002U;
    list.Capabilities[0].Name = 0x20425355U;
    list.Capabilities[0].Ports = 0x00000105U;
    DiagnosticsDescribeXhciExtended(&list.Capabilities[0], text);
    CHECK(__SameText(text, L"USB 3.20, port 5"));
    list.Capabilities[0].Ports = 0x00000005U;
    list.Capabilities[0].Name = 0x12345678U;
    DiagnosticsDescribeXhciExtended(&list.Capabilities[0], text);
    CHECK(__SameText(text, L"protocol 3.20, no ports, name is not \"USB \""));
    list.Capabilities[0].Header = 0x0000000aU;
    DiagnosticsDescribeXhciExtended(&list.Capabilities[0], text);
    CHECK(__SameText(text, L"ID 10"));

    // No list at all.
    DiagnosticsWalkXhciCapabilities(0x0000ffc5U, TEST_XHCI_WINDOW, __ReadXhci, NULL, &list);
    CHECK(list.End == DiagnosticsXhciListEmpty && list.Count == 0);

    // A block that answers the same word everywhere never ends its list. The
    // walk stops after 16 capabilities.
    __ResetXhci(0x00000101U);
    DiagnosticsWalkXhciCapabilities(0x0120ffc5U, TEST_XHCI_WINDOW, __ReadXhci, NULL, &list);
    CHECK(list.End == DiagnosticsXhciListTooLong && list.Count == DIAGNOSTICS_XHCI_CAPABILITY_LIMIT);
    CHECK(list.Capabilities[15].Offset == 0x480 + 15 * 4);
    CHECK(g_xhciReads == DIAGNOSTICS_XHCI_CAPABILITY_LIMIT);

    // A list whose next capability lies past the window, and a protocol
    // capability whose three words do not fit in it.
    __ResetXhci(0);
    g_xhci[0x7ffc / 4] = 0x00000101U;
    DiagnosticsWalkXhciCapabilities(0x1fff0000U, TEST_XHCI_WINDOW, __ReadXhci, NULL, &list);
    CHECK(list.End == DiagnosticsXhciListOutside && list.Count == 1);
    __ResetXhci(0);
    g_xhci[0x7ff8 / 4] = 0x00000002U;
    DiagnosticsWalkXhciCapabilities(0x1ffe0000U, TEST_XHCI_WINDOW, __ReadXhci, NULL, &list);
    CHECK(list.End == DiagnosticsXhciListOutside && list.Count == 0);
    CHECK(g_xhciReads == 1);

    // A long jump ends outside the window too.
    __ResetXhci(0);
    g_xhci[0x7c08 / 4] = 0x0000ff01U;
    DiagnosticsWalkXhciCapabilities(0x1f020000U, TEST_XHCI_WINDOW, __ReadXhci, NULL, &list);
    CHECK(list.End == DiagnosticsXhciListOutside && list.Count == 1);

    // A block that reads all bits set, and a refused read.
    __ResetXhci(0xffffffffU);
    DiagnosticsWalkXhciCapabilities(0x0120ffc5U, TEST_XHCI_WINDOW, __ReadXhci, NULL, &list);
    CHECK(list.End == DiagnosticsXhciListNoAnswer && list.Count == 0);
    __ResetXhci(0);
    g_xhci[0x480 / 4] = 0x00000202U;
    g_xhciRefuseAt = 0x488;
    DiagnosticsWalkXhciCapabilities(0x0120ffc5U, TEST_XHCI_WINDOW, __ReadXhci, NULL, &list);
    CHECK(list.End == DiagnosticsXhciListReadFailed && list.Count == 0);
}

// sIDR0 with stream matching, 64 slots, 15 stream ID bits and both stages.
#define TEST_SIDR0      ((1U << 27) | (1U << 30) | (1U << 29) | (15U << 9) | 64U)
#define TEST_SMR(id, mask) ((1U << 31) | ((UINT32)(mask) << 16) | (UINT32)(id))
#define TEST_USFCFG     (1U << 10)

static UINT32 g_smrs[DIAGNOSTICS_MMU500_MAX_SLOTS];
static UINT32 g_s2crs[DIAGNOSTICS_MMU500_MAX_SLOTS];

// The MMU-500 stream rules and decoders, on made-up register values.
static void
__TestMmu500(void)
{
    struct DiagnosticsMmu500Stream stream;
    CHAR16                         text[DIAGNOSTICS_DECODE_LENGTH];

    memset(g_smrs, 0, sizeof(g_smrs));
    memset(g_s2crs, 0, sizeof(g_s2crs));
    g_smrs[3] = TEST_SMR(0xda0, 0);
    g_s2crs[3] = 1U << 16;
    g_smrs[5] = TEST_SMR(0x1420, 0x80);
    g_s2crs[5] = 7;
    g_smrs[6] = 0xce0;
    g_s2crs[6] = 1U << 16;
    g_smrs[8] = TEST_SMR(0x1460, 0);
    g_smrs[9] = TEST_SMR(0x1461, 0x1);
    g_smrs[10] = TEST_SMR(0x420, 0);
    g_s2crs[10] = 2U << 16;
    // Beyond the 64 slots that sIDR0 gives, so never looked at.
    g_smrs[64] = TEST_SMR(0xce0, 0);

    CHECK(DiagnosticsMmu500SlotCount(TEST_SIDR0) == 64);
    CHECK(DiagnosticsMmu500SlotCount(TEST_SIDR0 & ~(1U << 27)) == 0);
    CHECK(DiagnosticsMmu500SlotCount(0xffffffffU) == 0);

    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0, g_smrs, g_s2crs, 64, 0xda0, &stream);
    CHECK(stream.Route == DiagnosticsMmu500Matched && stream.Slot == 3 && stream.Matches == 1);
    CHECK(stream.Smr == g_smrs[3] && stream.S2cr == g_s2crs[3]);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"SMR3 matches: bypass"));

    // The mask lets slot 5 match 0x14a0 too.
    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0, g_smrs, g_s2crs, 64, 0x14a0, &stream);
    CHECK(stream.Route == DiagnosticsMmu500Matched && stream.Slot == 5);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"SMR5 matches: translate, context bank 7"));

    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0, g_smrs, g_s2crs, 64, 0x420, &stream);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"SMR10 matches: fault"));

    // An SMR without its valid bit, and one past the slot count, match
    // nothing. USFCFG then decides.
    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0, g_smrs, g_s2crs, 64, 0xce0, &stream);
    CHECK(stream.Route == DiagnosticsMmu500Unmatched && stream.Matches == 0 && stream.Smr == 0);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"no SMR matches stream 0xce0, so it faults (USFCFG 1)"));
    DiagnosticsFindMmu500Stream(0, TEST_SIDR0, g_smrs, g_s2crs, 64, 0xce0, &stream);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"no SMR matches stream 0xce0, so it bypasses (USFCFG 0)"));

    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0, g_smrs, g_s2crs, 64, 0x1460, &stream);
    CHECK(stream.Route == DiagnosticsMmu500Conflict && stream.Matches == 2 && stream.Slot == 8);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"2 SMRs match (first SMR8): conflict, result undefined"));
    DiagnosticsFindMmu500Stream(TEST_USFCFG | (1U << 21), TEST_SIDR0, g_smrs, g_s2crs, 64, 0x1460, &stream);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"2 SMRs match (first SMR8): conflict, it faults"));

    // CLIENTPD wins over the tables, and a unit without stream matching is
    // not decoded.
    DiagnosticsFindMmu500Stream(TEST_USFCFG | 1U, TEST_SIDR0, g_smrs, g_s2crs, 64, 0xce0, &stream);
    CHECK(stream.Route == DiagnosticsMmu500ClientsOff);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"bypass: CLIENTPD is 1, the unit is off"));
    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0 & ~(1U << 27), g_smrs, g_s2crs, 64, 0xda0, &stream);
    CHECK(stream.Route == DiagnosticsMmu500NoMatching);

    // A stream ID wider than 15 bits never matches without extended IDs.
    // With sCR0.EXIDENABLE and sIDR0.EXIDS, the ID and mask are 16 bits and
    // S2CR.EXIDVALID is the valid bit.
    g_smrs[12] = TEST_SMR(0xdb0, 0xf);
    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0, g_smrs, g_s2crs, 64, 0xdb5, &stream);
    CHECK(stream.Route == DiagnosticsMmu500Matched && stream.Slot == 12);
    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0, g_smrs, g_s2crs, 64, 0x8db5, &stream);
    CHECK(stream.Route == DiagnosticsMmu500Unmatched);
    g_smrs[11] = (0x000fU << 16) | 0x8da0U;
    g_s2crs[11] = (1U << 10) | (1U << 16);
    DiagnosticsFindMmu500Stream(TEST_USFCFG, TEST_SIDR0, g_smrs, g_s2crs, 64, 0x8da5, &stream);
    CHECK(stream.Route == DiagnosticsMmu500Unmatched);
    DiagnosticsFindMmu500Stream(TEST_USFCFG | (1U << 3), TEST_SIDR0 | (1U << 8), g_smrs, g_s2crs, 64, 0x8da5,
        &stream);
    CHECK(stream.Route == DiagnosticsMmu500Matched && stream.Slot == 11);
    g_s2crs[11] = 1U << 16;
    DiagnosticsFindMmu500Stream(TEST_USFCFG | (1U << 3), TEST_SIDR0 | (1U << 8), g_smrs, g_s2crs, 64, 0x8da5,
        &stream);
    CHECK(stream.Route == DiagnosticsMmu500Unmatched);

    DiagnosticsDescribeMmu500Scr0(TEST_USFCFG, text);
    CHECK(__SameText(text, L"CLIENTPD 0 (unit on), unmatched streams fault"));
    DiagnosticsDescribeMmu500Scr0(0, text);
    CHECK(__SameText(text, L"CLIENTPD 0 (unit on), unmatched streams pass"));
    DiagnosticsDescribeMmu500Scr0(1U | TEST_USFCFG, text);
    CHECK(__SameText(text, L"CLIENTPD 1: unit off, all DMA passes untranslated"));
    DiagnosticsDescribeMmu500Scr0((1U << 1) | (1U << 3) | TEST_USFCFG | (1U << 21), text);
    CHECK(__SameText(text, L"CLIENTPD 0 (unit on), unmatched streams fault, 16-bit IDs, conflicts fault"));
    DiagnosticsDescribeMmu500Sidr0(TEST_SIDR0, text);
    CHECK(__SameText(text, L"stream matching, 64 SMRs, 15 stream ID bits, stages S1 S2"));
    DiagnosticsDescribeMmu500Sidr0((1U << 8) | 128U, text);
    CHECK(__SameText(text, L"no stream matching, 128 SMRs, 0 stream ID bits, EXIDS, stages none"));
    DiagnosticsDescribeMmu500S2cr(7, text);
    CHECK(__SameText(text, L"translate, context bank 7"));
    DiagnosticsDescribeMmu500S2cr(1U << 16, text);
    CHECK(__SameText(text, L"bypass"));
    DiagnosticsDescribeMmu500S2cr(2U << 16, text);
    CHECK(__SameText(text, L"fault"));
    DiagnosticsDescribeMmu500S2cr(3U << 16, text);
    CHECK(__SameText(text, L"type 3 (reserved)"));
}

// The MMU-500 values the Zenbook gave in the first run (2026-12-07): sCR0,
// sIDR0, and the SMR of each USB stream with its S2CR (context bank 2).
#define ZENBOOK_SCR0  0x00240406U
#define ZENBOOK_SIDR0 0x7c017ebaU
#define ZENBOOK_S2CR  0x03000002U
#define ZENBOOK_SLOTS 186U

static void
__ZenbookSlots(void)
{
    memset(g_smrs, 0, sizeof(g_smrs));
    memset(g_s2crs, 0, sizeof(g_s2crs));
    g_smrs[7] = 0x80001420U;
    g_smrs[8] = 0x80001460U;
    g_smrs[9] = 0x80000420U;
    g_smrs[10] = 0x80000da0U;
    g_smrs[11] = 0x80000ce0U;
    g_s2crs[7] = ZENBOOK_S2CR;
    g_s2crs[8] = ZENBOOK_S2CR;
    g_s2crs[9] = ZENBOOK_S2CR;
    g_s2crs[10] = ZENBOOK_S2CR;
    g_s2crs[11] = ZENBOOK_S2CR;
}

// The Zenbook's MMU-500 values through the existing decoders.
static void
__TestMmu500Zenbook(void)
{
    struct DiagnosticsMmu500Stream stream;
    CHAR16                         text[DIAGNOSTICS_DECODE_LENGTH];
    static const UINT32            streams[] = { 0x1420, 0x1460, 0x420, 0xda0, 0xce0 };
    UINT32                         index;

    __ZenbookSlots();
    DiagnosticsDescribeMmu500Scr0(ZENBOOK_SCR0, text);
    CHECK(__SameText(text, L"CLIENTPD 0 (unit on), unmatched streams fault, conflicts fault"));
    DiagnosticsDescribeMmu500Sidr0(ZENBOOK_SIDR0, text);
    CHECK(__SameText(text, L"stream matching, 186 SMRs, 15 stream ID bits, stages S1 S2"));
    CHECK(DiagnosticsMmu500SlotCount(ZENBOOK_SIDR0) == ZENBOOK_SLOTS);

    DiagnosticsFindMmu500Stream(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, ZENBOOK_SLOTS, 0xda0, &stream);
    DiagnosticsDescribeMmu500Stream(&stream, text);
    CHECK(__SameText(text, L"SMR10 matches: translate, context bank 2"));
    for (index = 0; index < sizeof(streams) / sizeof(streams[0]); index++) {
        DiagnosticsFindMmu500Stream(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, ZENBOOK_SLOTS, streams[index],
            &stream);
        CHECK(stream.Route == DiagnosticsMmu500Matched && stream.Slot == 7 + index);
        CHECK(stream.S2cr == ZENBOOK_S2CR);
    }
}

// The context bank page layout from sIDR1, and the ID and bank register
// decoders, on made-up values.
static void
__TestMmu500Bank(void)
{
    struct DiagnosticsMmu500Layout layout;
    CHAR16                         text[DIAGNOSTICS_DECODE_LENGTH];
    UINT64                         offset;
    // 64 KiB pages, NUMPAGENDXB 3 (16 global pages), 2 stage 2 only banks,
    // 16 banks.
    UINT32                         sidr1 = (1U << 31) | (3U << 28) | (2U << 16) | 16U;

    CHECK(DiagnosticsMmu500BankOffset(sidr1, 2, 0x200000, &layout, &offset) == DiagnosticsMmu500BankOk);
    CHECK(layout.PageSize == 0x10000 && layout.GlobalPages == 16 && layout.ContextBase == 0x100000);
    CHECK(layout.ContextCount == 16 && layout.Stage2Count == 2);
    CHECK(offset == 0x120000);
    CHECK(DiagnosticsMmu500BankOffset(sidr1, 15, 0x200000, &layout, &offset) == DiagnosticsMmu500BankOk);
    CHECK(offset == 0x1f0000);

    // The bank's whole page must lie inside the IORT length.
    CHECK(DiagnosticsMmu500BankOffset(sidr1, 2, 0x12ffff, &layout, &offset) == DiagnosticsMmu500BankOutsideSpan);
    CHECK(offset == 0);
    CHECK(DiagnosticsMmu500BankOffset(sidr1, 2, 0x130000, &layout, &offset) == DiagnosticsMmu500BankOk);
    CHECK(DiagnosticsMmu500BankOffset(sidr1, 2, 0, &layout, &offset) == DiagnosticsMmu500BankOutsideSpan);
    CHECK(DiagnosticsMmu500BankOffset(sidr1, 16, 0x200000, &layout, &offset) == DiagnosticsMmu500BankMissing);
    CHECK(DiagnosticsMmu500BankOffset(sidr1 + 1, 16, 0x200000, &layout, &offset) == DiagnosticsMmu500BankBadLayout);
    CHECK(DiagnosticsMmu500BankOffset(sidr1 & ~0xffU, 0, 0x200000, &layout, &offset) ==
        DiagnosticsMmu500BankBadLayout);
    CHECK(DiagnosticsMmu500BankOffset(0xffffffffU, 0, 0x200000, &layout, &offset) == DiagnosticsMmu500BankNoAnswer);

    // 4 KiB pages and 256 global pages: the banks start at 1 MiB, 4 KiB apart.
    CHECK(DiagnosticsMmu500BankOffset((7U << 28) | 32U, 1, 0x200000, &layout, &offset) == DiagnosticsMmu500BankOk);
    CHECK(layout.PageSize == 0x1000 && layout.GlobalPages == 256 && offset == 0x101000);
    CHECK(__SameText(DiagnosticsMmu500BankCheckText(DiagnosticsMmu500BankMissing),
        L"the bank number is not below sIDR1.NUMCB"));

    DiagnosticsDescribeMmu500Sidr1(sidr1, text);
    CHECK(__SameText(text, L"64 KiB pages, 16 global pages, 16 context banks (2 stage 2 only)"));
    DiagnosticsDescribeMmu500Sidr2(0x5055U, text);
    CHECK(__SameText(text, L"input 48 bits, output 48 bits, granules 4K 64K"));
    DiagnosticsDescribeMmu500Sidr2(0x2042U | (1U << 13), text);
    CHECK(__SameText(text, L"input 40 bits, output 44 bits, granules 16K"));
    DiagnosticsDescribeMmu500Sidr2(0x7U, text);
    CHECK(__SameText(text, L"input code 7, output 32 bits, granules"));
    DiagnosticsDescribeMmu500Sidr7(0x24U, text);
    CHECK(__SameText(text, L"r2p4, a revision the driver accepts"));
    DiagnosticsDescribeMmu500Sidr7(0x10U, text);
    CHECK(__SameText(text, L"r1p0, a revision the driver accepts"));
    DiagnosticsDescribeMmu500Sidr7(0x23U, text);
    CHECK(__SameText(text, L"r2p3, NOT a revision the driver accepts"));

    DiagnosticsDescribeMmu500Cbar(0x00000003U, text);
    CHECK(__SameText(text, L"stage 2 only, VMID 3"));
    DiagnosticsDescribeMmu500Cbar(0x00010000U, text);
    CHECK(__SameText(text, L"stage 1, stage 2 bypass, VMID 0"));
    DiagnosticsDescribeMmu500Cbar(0x00020005U, text);
    CHECK(__SameText(text, L"stage 1, stage 2 fault, VMID 5"));
    DiagnosticsDescribeMmu500Cbar(0xff03ff00U, text);
    CHECK(__SameText(text, L"nested, stage 1 then 2, VMID 0"));
    CHECK(DiagnosticsMmu500BankTypeOf(0x00010000U) == DiagnosticsMmu500BankStage1Bypass);
    DiagnosticsDescribeMmu500Cba2r(1, text);
    CHECK(__SameText(text, L"VA64 1, AArch64 tables"));
    DiagnosticsDescribeMmu500Cba2r(0xfffffffeU, text);
    CHECK(__SameText(text, L"VA64 0, AArch32 tables"));

    DiagnosticsDescribeMmu500Sctlr(0x21U, text);
    CHECK(__SameText(text, L"M 1, translation on, fault ends the access, CFRE"));
    DiagnosticsDescribeMmu500Sctlr(0xc0U, text);
    CHECK(__SameText(text, L"M 0, translation off, stall on fault, CFIE"));
    DiagnosticsDescribeMmu500Fsr(0, text);
    CHECK(__SameText(text, L"no fault recorded"));
    DiagnosticsDescribeMmu500Fsr(0x80000002U, text);
    CHECK(__SameText(text, L"TF MULTI"));
    DiagnosticsDescribeMmu500Fsr(0x400001fcU, text);
    CHECK(__SameText(text, L"AFF PF EF TLBMCF TLBLKF ASF UUT SS"));

    DiagnosticsDescribeMmu500Tcr(0x2U, (2U << 16) | (1U << 6) | 24U, text);
    CHECK(__SameText(text, L"T0SZ 24 (40-bit input), TG0 4K, SL0 1, PS 2"));
    DiagnosticsDescribeMmu500Tcr(0x10000U, (1U << 23) | (1U << 14) | 25U, text);
    CHECK(__SameText(text, L"T0SZ 25 (39-bit input), TG0 64K, EPD0 0, EPD1 1"));
}

// Page tables for the walk tests: 8 pages of RAM at 0x80000000. Reads go
// through DiagnosticsIsReadableRam on g_walkMap, as the loader's do.
#define TEST_TABLE_BASE  0x80000000ULL
#define TEST_TABLE_PAGES 8U

static UINT64                      g_tables[TEST_TABLE_PAGES][512] __attribute__((aligned(4096)));
static struct DiagnosticsMemoryMap g_walkMap;

static BOOLEAN
__ReadTable(
    VOID*   Context,
    UINT64  Address,
    UINT64* Value)
{
    (VOID)Context;
    if (!DiagnosticsIsReadableRam(&g_walkMap, Address, 8)) {
        return FALSE;
    }
    CHECK(Address >= TEST_TABLE_BASE && Address - TEST_TABLE_BASE < sizeof(g_tables));
    *Value = g_tables[0][(Address - TEST_TABLE_BASE) / 8];
    return TRUE;
}

static void
__Walk(
    const struct DiagnosticsTableWalk* Walk,
    UINT64                             Input,
    struct DiagnosticsWalkResult*      Result,
    CHAR16*                            Text)
{
    DiagnosticsWalkTable(Walk, Input, __ReadTable, NULL, Result);
    DiagnosticsDescribeWalk(Walk, Input, Result, Text);
}

// Which bank registers allow a walk, and where it starts.
static void
__TestWalkSetup(void)
{
    struct DiagnosticsMmu500Bank bank;
    struct DiagnosticsTableWalk  walk;
    CHAR16                       text[DIAGNOSTICS_DECODE_LENGTH];

    // Stage 2, 40-bit input, SL0 1: level 1 with two concatenated tables.
    bank.Cbar = 0x2;
    bank.Cba2r = 1;
    bank.Sctlr = 0x21;
    bank.Tcr = (2U << 16) | (1U << 6) | 24U;
    bank.Ttbr0 = TEST_TABLE_BASE;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady && walk.Stage == DiagnosticsWalkStage2);
    CHECK(walk.InputBits == 40 && walk.StartLevel == 1 && walk.StartBits == 10 && walk.Root == TEST_TABLE_BASE);
    DiagnosticsDescribeWalkSetup(&walk, text);
    CHECK(__SameText(text, L"stage 2, 4 KiB granule, 40-bit input, walk starts at level 1 at 0x80000000"));

    // SL0 0 starts at level 2, which would need 19 bits there. SL0 3 is not
    // decoded.
    bank.Tcr = (2U << 16) | 24U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkStartLevel);
    bank.Tcr = (3U << 6) | 24U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkStartLevel);
    DiagnosticsDescribeWalkSetup(&walk, text);
    CHECK(__SameText(text, L"walk skipped: SL0 does not fit the input size"));

    // Stage 2, 48-bit input from level 0.
    bank.Tcr = (2U << 6) | 16U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady && walk.StartLevel == 0 && walk.StartBits == 9);

    // Translation off, AArch32 tables, a 64 KiB or 16 KiB granule, and an
    // input size outside 25 to 48 bits.
    bank.Tcr = (1U << 6) | 24U;
    bank.Sctlr = 0x20;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkTranslationOff);
    DiagnosticsDescribeWalkSetup(&walk, text);
    CHECK(__SameText(text, L"translation off (SCTLR.M 0): DMA passes through untranslated"));
    bank.Sctlr = 0x1;
    bank.Cba2r = 0;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkAArch32);
    bank.Cba2r = 1;
    bank.Tcr = (1U << 14) | (1U << 6) | 24U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkGranule);
    DiagnosticsDescribeWalkSetup(&walk, text);
    CHECK(__SameText(text, L"walk skipped: the granule is not 4 KiB"));
    bank.Tcr = (2U << 14) | (1U << 6) | 24U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkGranule);
    bank.Tcr = (2U << 6) | 12U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkInputSize);
    DiagnosticsDescribeWalkSetup(&walk, text);
    CHECK(__SameText(text, L"walk skipped: input size 52 bits is outside 25 to 48"));
    bank.Tcr = 40U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkInputSize);

    // Stage 1: the start level follows the input size, and the ASID and CnP
    // bits of TTBR0 are not part of the table address.
    bank.Cbar = 0x10000;
    bank.Tcr = 25U;
    bank.Ttbr0 = (5ULL << 48) | 0x80004000ULL | 1U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady && walk.Stage == DiagnosticsWalkStage1);
    CHECK(walk.InputBits == 39 && walk.StartLevel == 1 && walk.StartBits == 9 && walk.Root == 0x80004000ULL);
    bank.Tcr = 24U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady && walk.StartLevel == 0 && walk.StartBits == 1);
    bank.Tcr = 32U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady && walk.StartLevel == 1 && walk.StartBits == 2);
    bank.Tcr = 34U;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady && walk.StartLevel == 2 && walk.StartBits == 9);
    bank.Tcr = 25U | (1U << 7);
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkTtbr0Off);
    DiagnosticsDescribeWalkSetup(&walk, text);
    CHECK(__SameText(text, L"walk skipped: EPD0 1, TTBR0 is never walked, DMA faults"));
    bank.Tcr = 25U | (1U << 23);
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady);
}

// The table walk on made-up tables: blocks and pages, one-to-one and not,
// unmapped at each level, tables outside readable memory and the input range.
static void
__TestTableWalk(void)
{
    struct DiagnosticsMmu500Bank bank;
    struct DiagnosticsTableWalk  walk;
    struct DiagnosticsTableWalk  outside;
    struct DiagnosticsWalkResult result;
    CHAR16                       text[DIAGNOSTICS_DECODE_LENGTH];
    UINT64*                      level1 = g_tables[0];

    g_mapCount = 0;
    __AddDescriptor(EfiConventionalMemory, TEST_TABLE_BASE, TEST_TABLE_PAGES, 0xf);
    __AddDescriptor(EfiReservedMemoryType, 0xf0000000, 1, 0xf);
    __AddDescriptor(EfiPalCode, 0xe0000000, 1, 0xf);
    g_walkMap = __Map();
    memset(g_tables, 0, sizeof(g_tables));

    // The rule for which memory a walk may read.
    CHECK(DiagnosticsIsReadableRam(&g_walkMap, TEST_TABLE_BASE, 8));
    CHECK(DiagnosticsIsReadableRam(&g_walkMap, TEST_TABLE_BASE + 0x7ff8, 8));
    CHECK(!DiagnosticsIsReadableRam(&g_walkMap, TEST_TABLE_BASE + 0x7ffc, 8));
    CHECK(!DiagnosticsIsReadableRam(&g_walkMap, TEST_TABLE_BASE, 0));
    CHECK(!DiagnosticsIsReadableRam(&g_walkMap, 0xf0000000, 8));
    CHECK(!DiagnosticsIsReadableRam(&g_walkMap, 0xe0000000, 8));
    CHECK(!DiagnosticsIsReadableRam(&g_walkMap, 0x70000000, 8));

    // Stage 2, 40-bit input: level 1 is pages 0 and 1 (1024 entries).
    // 0x80000000: a level 2 table on page 2 with a 2 MiB block, read/write.
    //   Bit 52 of the table entry is ignored by the hardware.
    // 0x80200000: a level 3 table on page 3 with a read-only page elsewhere.
    // 0x40000000: a 1 GiB block with AF 0. 0xc0000000: write only.
    // 0x140000000: no access. 0x100000000: a table in reserved memory.
    // 1 << 39: entry 512, on page 1, a 1 GiB block.
    level1[2] = 0x80002000ULL | 3U | (1ULL << 52);
    g_tables[2][0] = 0x80000000ULL | 1U | 0xc0U | 0x400U;
    g_tables[2][1] = 0x80003000ULL | 3U;
    g_tables[3][0] = 0x90000000ULL | 3U | 0x40U | 0x400U;
    g_tables[3][2] = 0x91000000ULL | 1U | 0xc0U | 0x400U;
    level1[1] = 0x40000000ULL | 1U | 0xc0U;
    level1[3] = 0xc0000000ULL | 1U | 0x80U | 0x400U;
    level1[5] = 0x140000000ULL | 1U | 0x400U;
    level1[4] = 0xf0000000ULL | 3U;
    g_tables[1][0] = (1ULL << 39) | 1U | 0xc0U | 0x400U;

    bank.Cbar = 0x2;
    bank.Cba2r = 1;
    bank.Sctlr = 0x21;
    bank.Tcr = (2U << 16) | (1U << 6) | 24U;
    bank.Ttbr0 = TEST_TABLE_BASE;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady);

    __Walk(&walk, 0x80001234ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkMapped && result.Level == 2 && result.Output == 0x80001234ULL);
    CHECK(result.Bytes == 0x200000 && result.Access == DiagnosticsWalkReadWrite && result.AccessFlag == 1);
    CHECK(result.Entry == g_tables[2][0] && result.EntryAddress == 0x80002000ULL);
    CHECK(__SameText(text, L"maps to 0x80001234 (one-to-one), read/write, 2 MiB block"));

    __Walk(&walk, 0x80200010ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkMapped && result.Level == 3 && result.Output == 0x90000010ULL);
    CHECK(result.Bytes == 0x1000 && result.Access == DiagnosticsWalkReadOnly);
    CHECK(__SameText(text, L"maps to 0x90000010 (NOT one-to-one), read only, 4 KiB page"));

    __Walk(&walk, 0x40000000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkMapped && result.Level == 1 && result.AccessFlag == 0);
    CHECK(__SameText(text, L"maps to 0x40000000 (one-to-one), read/write, 1 GiB block, AF 0"));
    __Walk(&walk, 0xc0000000ULL, &result, text);
    CHECK(result.Access == DiagnosticsWalkWriteOnly);
    __Walk(&walk, 0x140000000ULL, &result, text);
    CHECK(result.Access == DiagnosticsWalkNoAccess);
    CHECK(__SameText(text, L"maps to 0x140000000 (one-to-one), no access, 1 GiB block"));
    __Walk(&walk, 1ULL << 39, &result, text);
    CHECK(result.Answer == DiagnosticsWalkMapped && result.Output == (1ULL << 39));
    CHECK(result.EntryAddress == TEST_TABLE_BASE + 0x1000);

    // Not mapped at levels 1, 2 and 3, and a block entry at level 3.
    __Walk(&walk, 0, &result, text);
    CHECK(result.Answer == DiagnosticsWalkNotMapped && result.Level == 1);
    CHECK(__SameText(text, L"not mapped at level 1"));
    __Walk(&walk, 0x80400000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkNotMapped && result.Level == 2);
    __Walk(&walk, 0x80201000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkNotMapped && result.Level == 3);
    __Walk(&walk, 0x80202000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkNotMapped && result.Level == 3 && result.Entry == g_tables[3][2]);
    CHECK(__SameText(text, L"not mapped at level 3"));

    // A table in reserved memory, a root outside the map, and an address
    // above the input range.
    __Walk(&walk, 0x100000000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkTableNotRead && result.Level == 2);
    CHECK(__SameText(text, L"level 2 entry at 0xf0000000 not read: not RAM the loader may read"));
    outside = walk;
    outside.Root = 0x70000000ULL;
    __Walk(&outside, 0x80000000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkTableNotRead && result.Level == 1);
    CHECK(result.EntryAddress == 0x70000010ULL);
    __Walk(&walk, 1ULL << 40, &result, text);
    CHECK(result.Answer == DiagnosticsWalkOutsideInput);
    CHECK(__SameText(text, L"outside the 40-bit input range, DMA there faults"));

    // Stage 1, 39-bit input from level 1 on page 4. A table entry with
    // APTable[1] makes the block below it read only, and so does AP[2].
    g_tables[4][2] = 0x80005000ULL | 3U | (1ULL << 62);
    g_tables[5][0] = 0x80000000ULL | 1U | 0x400U;
    g_tables[4][1] = 0x40000000ULL | 1U | 0x400U;
    g_tables[4][3] = 0xc0000000ULL | 1U | 0x80U | 0x400U;
    bank.Cbar = 0x10000;
    bank.Tcr = 25U;
    bank.Ttbr0 = (5ULL << 48) | 0x80004000ULL;
    DiagnosticsMmu500WalkSetup(&bank, &walk);
    CHECK(walk.Setup == DiagnosticsWalkReady);
    __Walk(&walk, 0x80000000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkMapped && result.Level == 2 && result.Access == DiagnosticsWalkReadOnly);
    __Walk(&walk, 0x40000000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkMapped && result.Access == DiagnosticsWalkReadWrite);
    __Walk(&walk, 0xc0000000ULL, &result, text);
    CHECK(result.Answer == DiagnosticsWalkMapped && result.Access == DiagnosticsWalkReadOnly);
    __Walk(&walk, 1ULL << 39, &result, text);
    CHECK(result.Answer == DiagnosticsWalkOutsideInput);
}

// The input addresses the walk looks up, picked from a memory map.
static void
__TestWalkProbes(void)
{
    struct DiagnosticsMemoryMap  map;
    struct DiagnosticsWalkProbes probes;

    g_mapCount = 0;
    __AddDescriptor(EfiLoaderData, 0x70000000, 16, 0xf);
    __AddDescriptor(EfiConventionalMemory, 0x80000000, 16, 0xf);
    __AddDescriptor(EfiConventionalMemory, 0x81000000, 0x101, 0xf);
    __AddDescriptor(EfiConventionalMemory, 0xffff0000, 0x20, 0xf);
    __AddDescriptor(EfiReservedMemoryType, 0x100010000, 0x10, 0xf);
    __AddDescriptor(EfiLoaderData, 0x880000000, 0x100, 0xf);
    __AddDescriptor(EfiReservedMemoryType, 0x900000000, 0x100, 0xf);
    map = __Map();

    DiagnosticsPickWalkProbes(&map, 0x80200000, &probes);
    CHECK(probes.Present[DiagnosticsProbeLowestConventional]);
    CHECK(probes.Address[DiagnosticsProbeLowestConventional] == 0x80000000);
    CHECK(probes.Address[DiagnosticsProbeMiddleOfLargest] == 0x81080000);
    CHECK(probes.Address[DiagnosticsProbeKernelImage] == 0x80200000);
    CHECK(probes.Present[DiagnosticsProbeFirstAbove4G]);
    CHECK(probes.Address[DiagnosticsProbeFirstAbove4G] == 0x100000000ULL);
    CHECK(probes.Address[DiagnosticsProbeHighestPage] == 0x8800ff000ULL);
    CHECK(__SameText(DiagnosticsWalkProbeName(DiagnosticsProbeFirstAbove4G), L"first above 4G"));

    // Without RAM above 4 GiB and without a kernel address.
    g_mapCount = 0;
    __AddDescriptor(EfiConventionalMemory, 0x80000000, 16, 0xf);
    __AddDescriptor(EfiReservedMemoryType, 0x100000000, 16, 0xf);
    map = __Map();
    DiagnosticsPickWalkProbes(&map, 0, &probes);
    CHECK(!probes.Present[DiagnosticsProbeFirstAbove4G] && !probes.Present[DiagnosticsProbeKernelImage]);
    CHECK(probes.Address[DiagnosticsProbeHighestPage] == 0x8000f000);

    // RAM that starts above 4 GiB.
    g_mapCount = 0;
    __AddDescriptor(EfiBootServicesData, 0x180000000, 16, 0xf);
    __AddDescriptor(EfiConventionalMemory, 0x140000000, 16, 0xf);
    map = __Map();
    DiagnosticsPickWalkProbes(&map, 0, &probes);
    CHECK(probes.Address[DiagnosticsProbeFirstAbove4G] == 0x140000000ULL);
    CHECK(probes.Address[DiagnosticsProbeLowestConventional] == 0x140000000ULL);

    map.Stride = 0;
    DiagnosticsPickWalkProbes(&map, 0x80200000, &probes);
    CHECK(!probes.Present[DiagnosticsProbeKernelImage] && !probes.Present[DiagnosticsProbeHighestPage]);
}

static UINTN
__TextLength(
    CONST CHAR16* Text)
{
    UINTN length = 0;

    while (Text[length]) {
        length++;
    }
    return length;
}

static UINT32
__CountCharacter(
    CONST CHAR16* Text,
    CHAR16        Character)
{
    UINT32 count = 0;

    while (*Text) {
        count += *Text++ == Character;
    }
    return count;
}

// The survey of the whole MMU-500 and the lists it prints.
static void
__TestMmu500Survey(void)
{
    struct DiagnosticsMmu500Survey survey;
    CHAR16                         text[DIAGNOSTICS_DECODE_LENGTH];
    UINT32                         cursor;
    UINT32                         lines;
    UINT32                         entries;
    UINT32                         slot;

    // The Zenbook: five valid slots, all through context bank 2.
    __ZenbookSlots();
    DiagnosticsSurveyMmu500(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, ZENBOOK_SLOTS, &survey);
    CHECK(survey.Valid == 5 && survey.Translate == 5 && survey.Bypass == 0 && survey.Fault == 0);
    CHECK(survey.BanksUsed == 1 && survey.BankStreams[2] == 5);
    cursor = 0;
    CHECK(DiagnosticsMmu500SurveyLine(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, ZENBOOK_SLOTS, &cursor, text));
    CHECK(__SameText(text, L"  1420/0 T2      1460/0 T2      420/0 T2       da0/0 T2       ce0/0 T2"));
    CHECK(!DiagnosticsMmu500SurveyLine(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, ZENBOOK_SLOTS, &cursor,
        text));
    CHECK(cursor == ZENBOOK_SLOTS);
    cursor = 0;
    CHECK(DiagnosticsMmu500BankLine(&survey, &cursor, text));
    CHECK(__SameText(text, L"  bank 2: 5 streams"));
    CHECK(!DiagnosticsMmu500BankLine(&survey, &cursor, text));

    // All 186 slots valid, with every type: 38 lines of at most five
    // entries, each line within 79 characters, every slot listed once.
    for (slot = 0; slot < ZENBOOK_SLOTS; slot++) {
        g_smrs[slot] = (1U << 31) | (0x7fffU << 16) | (0x7000U + slot);
        g_s2crs[slot] = slot % 4 == 0 ? (slot % 7) : slot % 4 == 1 ? (1U << 16) :
            slot % 4 == 2 ? (2U << 16) : (3U << 16);
    }
    DiagnosticsSurveyMmu500(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, ZENBOOK_SLOTS, &survey);
    CHECK(survey.Valid == 186 && survey.Translate == 47 && survey.Bypass == 47);
    CHECK(survey.Fault == 46 && survey.Reserved == 46 && survey.BanksUsed == 7);
    cursor = 0;
    lines = 0;
    entries = 0;
    while (DiagnosticsMmu500SurveyLine(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, ZENBOOK_SLOTS, &cursor,
        text)) {
        lines++;
        entries += __CountCharacter(text, L'/');
        CHECK(__TextLength(text) <= 79);
        CHECK(__CountCharacter(text, L'/') == (lines == 38 ? 1 : 5));
        if (lines == 1) {
            CHECK(__SameText(text, L"  7000/7fff T0   7001/7fff B    7002/7fff F    7003/7fff R    7004/7fff T4"));
        }
    }
    CHECK(lines == 38 && entries == 186 && cursor == ZENBOOK_SLOTS);

    // Seven banks in use go on three lines.
    cursor = 0;
    lines = 0;
    while (DiagnosticsMmu500BankLine(&survey, &cursor, text)) {
        lines++;
        CHECK(__TextLength(text) <= 79);
        if (lines == 1) {
            CHECK(__SameText(text, L"  bank 0: 7 streams, bank 1: 7 streams, bank 2: 7 streams"));
        }
    }
    CHECK(lines == 3);

    // Invalid slots are left out. More slots than an SMMUv2 can have are cut.
    memset(g_smrs, 0, sizeof(g_smrs));
    memset(g_s2crs, 0, sizeof(g_s2crs));
    g_smrs[0] = 0x00000da0U;
    g_smrs[255] = 0x80000420U;
    g_s2crs[255] = 1U << 16;
    DiagnosticsSurveyMmu500(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, 1000, &survey);
    CHECK(survey.Valid == 1 && survey.Bypass == 1 && survey.BanksUsed == 0);
    cursor = 0;
    CHECK(DiagnosticsMmu500SurveyLine(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, 1000, &cursor, text));
    CHECK(__SameText(text, L"  420/0 B"));
    CHECK(cursor == DIAGNOSTICS_MMU500_MAX_SLOTS);
    cursor = 0;
    CHECK(!DiagnosticsMmu500BankLine(&survey, &cursor, text));

    // With extended IDs, S2CR.EXIDVALID marks a valid slot and the ID and
    // mask are 16 bits.
    g_smrs[255] = 0;
    g_smrs[3] = (0xfU << 16) | 0x8da0U;
    g_s2crs[3] = (1U << 10) | 3U;
    DiagnosticsSurveyMmu500(ZENBOOK_SCR0, ZENBOOK_SIDR0, g_smrs, g_s2crs, 64, &survey);
    CHECK(survey.Valid == 0);
    DiagnosticsSurveyMmu500(ZENBOOK_SCR0 | (1U << 3), ZENBOOK_SIDR0 | (1U << 8), g_smrs, g_s2crs, 64, &survey);
    CHECK(survey.Valid == 1 && survey.BankStreams[3] == 1);
    cursor = 0;
    CHECK(DiagnosticsMmu500SurveyLine(ZENBOOK_SCR0 | (1U << 3), ZENBOOK_SIDR0 | (1U << 8), g_smrs, g_s2crs, 64,
        &cursor, text));
    CHECK(__SameText(text, L"  8da0/f T3"));
}

// The input pages (stage N0). The expected addresses are written out in full
// from docs/acpi-input-design.md ("The first diagnostic step") and the
// Linux files it names, so a typo in gDiagnosticsInputRegisters fails here.
static const struct {
    enum DiagnosticsInputKind Kind;
    UINT32                    Subject;
    UINT64                    Address;
} g_inputExpected[DIAGNOSTICS_INPUT_REGISTERS] = {
    { DiagnosticsInputPinControl, 3, 0xF103000 },
    { DiagnosticsInputPinLevel, 3, 0xF103004 },
    { DiagnosticsInputPinInterrupt, 3, 0xF103008 },
    { DiagnosticsInputPinControl, 43, 0xF12B000 },
    { DiagnosticsInputPinLevel, 43, 0xF12B004 },
    { DiagnosticsInputPinInterrupt, 43, 0xF12B008 },
    { DiagnosticsInputPinControl, 67, 0xF143000 },
    { DiagnosticsInputPinLevel, 67, 0xF143004 },
    { DiagnosticsInputPinInterrupt, 67, 0xF143008 },
    { DiagnosticsInputPinControl, 92, 0xF15C000 },
    { DiagnosticsInputPinLevel, 92, 0xF15C004 },
    { DiagnosticsInputPinInterrupt, 92, 0xF15C008 },
    { DiagnosticsInputPinControl, 0, 0xF100000 },
    { DiagnosticsInputPinControl, 1, 0xF101000 },
    { DiagnosticsInputPinControl, 40, 0xF128000 },
    { DiagnosticsInputPinControl, 41, 0xF129000 },
    { DiagnosticsInputPinControl, 76, 0xF14C000 },
    { DiagnosticsInputPinControl, 77, 0xF14D000 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineI2c1, 0x128004 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc11, 0x1B327C },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc20, 0x1B4290 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineI2c1, 0x1C542C },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineI2c1, 0x1C5430 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineI2c1, 0x1C5434 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineI2c1, 0x1C5448 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc11, 0x1C517C },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc11, 0x1C5180 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc11, 0x1C5184 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc11, 0x1C5198 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc20, 0x1C52D4 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc20, 0x1C52D8 },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc20, 0x1C52DC },
    { DiagnosticsInputClockBranch, DiagnosticsInputEngineIc20, 0x1C52F0 },
    { DiagnosticsInputPdcVersion, 0, 0xB221000 },
    { DiagnosticsInputPdcParameters, 0, 0xB22100C },
    { DiagnosticsInputPdcConfig, 132, 0xB220320 },
    { DiagnosticsInputPdcConfig, 115, 0xB2202DC },
    { DiagnosticsInputPdcConfig, 192, 0xB220410 },
    { DiagnosticsInputPdcConfig, 182, 0xB2203E8 },
    { DiagnosticsInputPdcConfig, 186, 0xB2203F8 },
    { DiagnosticsInputEngineFirmware, DiagnosticsInputEngineIc20, 0x88C068 },
    { DiagnosticsInputEngineInterface, DiagnosticsInputEngineIc20, 0x88C064 },
    { DiagnosticsInputEngineTxFifo, DiagnosticsInputEngineIc20, 0x88CE24 },
    { DiagnosticsInputEngineRxFifo, DiagnosticsInputEngineIc20, 0x88CE28 },
    { DiagnosticsInputEngineStatus, DiagnosticsInputEngineIc20, 0x88C040 },
    { DiagnosticsInputEngineFirmware, DiagnosticsInputEngineI2c1, 0xB80068 },
    { DiagnosticsInputEngineInterface, DiagnosticsInputEngineI2c1, 0xB80064 },
    { DiagnosticsInputEngineTxFifo, DiagnosticsInputEngineI2c1, 0xB80E24 },
    { DiagnosticsInputEngineRxFifo, DiagnosticsInputEngineI2c1, 0xB80E28 },
    { DiagnosticsInputEngineStatus, DiagnosticsInputEngineI2c1, 0xB80040 },
    { DiagnosticsInputEngineFirmware, DiagnosticsInputEngineIc11, 0xA88068 },
    { DiagnosticsInputEngineInterface, DiagnosticsInputEngineIc11, 0xA88064 },
    { DiagnosticsInputEngineTxFifo, DiagnosticsInputEngineIc11, 0xA88E24 },
    { DiagnosticsInputEngineRxFifo, DiagnosticsInputEngineIc11, 0xA88E28 },
    { DiagnosticsInputEngineStatus, DiagnosticsInputEngineIc11, 0xA88040 }
};

#define TEST_INPUT_EVENTS 256

// One call the read plan made: an announce or a read of a table row.
enum __InputEventType {
    __InputEventAnnounce,
    __InputEventRead
};

static struct {
    enum __InputEventType                  Type;
    const struct DiagnosticsInputRegister* Register;
} g_inputEvents[TEST_INPUT_EVENTS];
static UINT32 g_inputEventCount;

// Register values the fake read returns, by address. Any other address reads
// g_inputDefault.
static struct {
    UINT64 Address;
    UINT32 Value;
} g_inputValues[16];
static UINT32 g_inputValueCount;
static UINT32 g_inputDefault;

static VOID
__InputTestAnnounce(
    VOID*                                  Context,
    const struct DiagnosticsInputRegister* Register)
{
    CHECK(Context == (VOID*)g_inputEvents);
    CHECK(g_inputEventCount < TEST_INPUT_EVENTS);
    g_inputEvents[g_inputEventCount].Type = __InputEventAnnounce;
    g_inputEvents[g_inputEventCount].Register = Register;
    g_inputEventCount++;
}

static UINT32
__InputTestRead(
    VOID*                                  Context,
    const struct DiagnosticsInputRegister* Register)
{
    UINT32 index;

    CHECK(Context == (VOID*)g_inputEvents);
    CHECK(g_inputEventCount < TEST_INPUT_EVENTS);
    g_inputEvents[g_inputEventCount].Type = __InputEventRead;
    g_inputEvents[g_inputEventCount].Register = Register;
    g_inputEventCount++;
    for (index = 0; index < g_inputValueCount; index++) {
        if (g_inputValues[index].Address == Register->Address) {
            return g_inputValues[index].Value;
        }
    }
    return g_inputDefault;
}

static void
__InputSetValue(
    UINT64 address,
    UINT32 value)
{
    CHECK(g_inputValueCount < sizeof(g_inputValues) / sizeof(g_inputValues[0]));
    g_inputValues[g_inputValueCount].Address = address;
    g_inputValues[g_inputValueCount].Value = value;
    g_inputValueCount++;
}

static void
__InputResetFake(
    UINT32 value)
{
    g_inputEventCount = 0;
    g_inputValueCount = 0;
    g_inputDefault = value;
}

// Reads one block of a table through the fake and checks the order: every
// read comes right after the announce of the same row, and every announce
// is followed by its read. Returns the number of registers read.
static UINT32
__InputReadChecked(
    const struct DiagnosticsInputRegister* table,
    UINT32                                 count,
    enum DiagnosticsInputBlock             block,
    const struct DiagnosticsInputReads*    clocks,
    struct DiagnosticsInputReads*          reads)
{
    UINT32 index;

    g_inputEventCount = 0;
    DiagnosticsReadInputBlock(table, count, block, clocks, __InputTestAnnounce, __InputTestRead,
        (VOID*)g_inputEvents, reads);
    CHECK(g_inputEventCount % 2 == 0);
    for (index = 0; index < g_inputEventCount; index += 2) {
        CHECK(g_inputEvents[index].Type == __InputEventAnnounce);
        CHECK(g_inputEvents[index + 1].Type == __InputEventRead);
        CHECK(g_inputEvents[index].Register == g_inputEvents[index + 1].Register);
        CHECK(DiagnosticsInputBlockOf(g_inputEvents[index].Register->Kind) == block);
    }
    return g_inputEventCount / 2;
}

// The address table against the design, the block order and the reserved
// pins.
static void
__TestInputTable(void)
{
    const struct DiagnosticsInputRegister* row;
    UINT32                                 index;
    UINT32                                 gpio;
    UINT32                                 engine;
    UINT32                                 clocks;
    enum DiagnosticsInputBlock             previous = DiagnosticsInputPins;

    for (index = 0; index < DIAGNOSTICS_INPUT_REGISTERS; index++) {
        row = &gDiagnosticsInputRegisters[index];
        CHECK(row->Kind == g_inputExpected[index].Kind);
        CHECK(row->Subject == g_inputExpected[index].Subject);
        CHECK(row->Address == g_inputExpected[index].Address);
        CHECK(row->Name && __TextLength(row->Name) <= 16 && row->User);

        // Blocks are read in order and each block is one stretch of rows.
        CHECK(DiagnosticsInputBlockOf(row->Kind) >= previous);
        previous = DiagnosticsInputBlockOf(row->Kind);
        if (previous == DiagnosticsInputPins) {
            CHECK(!DiagnosticsInputPinReserved(row->Subject));
            CHECK((row->Address - 0xF100000ULL) / 0x1000U == row->Subject);
        }
    }

    // The summary shows the first four pins: the four interrupt lines.
    for (index = 0; index < 12; index++) {
        CHECK(index % 3 != 0 || gDiagnosticsInputRegisters[index].Kind == DiagnosticsInputPinControl);
        CHECK(index % 3 != 2 || gDiagnosticsInputRegisters[index].Kind == DiagnosticsInputPinInterrupt);
    }

    // Five clocks per engine: its own and four of its wrapper.
    for (engine = 0; engine < DiagnosticsInputEngineCount; engine++) {
        clocks = 0;
        for (index = 0; index < DIAGNOSTICS_INPUT_REGISTERS; index++) {
            clocks += gDiagnosticsInputRegisters[index].Kind == DiagnosticsInputClockBranch &&
                gDiagnosticsInputRegisters[index].Subject == engine;
        }
        CHECK(clocks == 5);
    }

    // The reserved pins of Linux's device tree for the laptop.
    for (gpio = 0; gpio < 251; gpio++) {
        CHECK(DiagnosticsInputPinReserved(gpio) == ((gpio >= 4 && gpio <= 7) || gpio == 10 || gpio == 11 ||
            (gpio >= 44 && gpio <= 47) || gpio == 65 || gpio == 90));
    }
    CHECK(__SameText(DiagnosticsInputEngineName(DiagnosticsInputEngineIc20), L"IC20"));
    CHECK(__SameText(DiagnosticsInputEngineName(DiagnosticsInputEngineI2c1), L"I2C1"));
    CHECK(__SameText(DiagnosticsInputEngineName(DiagnosticsInputEngineIc11), L"IC11"));
}

// The read plan: the announce before every read, reserved pins, the clock
// rule of the engines and the PDC version rule.
static void
__TestInputReadPlan(void)
{
    static const struct DiagnosticsInputRegister reserved[] = {
        { DiagnosticsInputPinControl, 5,  L"reserved", L"", 0xF105000 },
        { DiagnosticsInputPinControl, 3,  L"page 44",  L"", 0xF12C000 },
        { DiagnosticsInputPinLevel,   90, L"tpm",      L"", 0xF15A004 },
        { DiagnosticsInputPinControl, 3,  L"outside",  L"", 0x10000000 },
        { DiagnosticsInputPinControl, 3,  L"below",    L"", 0x0F0FF000 },
        { DiagnosticsInputPinControl, 3,  L"fine",     L"", 0xF103000 }
    };
    struct DiagnosticsInputReads clocks;
    struct DiagnosticsInputReads reads;
    UINT32                       index;
    UINT32                       count;

    // The pins: 18 registers, all of the pin block and nothing else.
    memset(&reads, 0, sizeof(reads));
    reads.State[DIAGNOSTICS_INPUT_REGISTERS - 1] = DiagnosticsInputRead;
    __InputResetFake(0x3);
    count = __InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputPins,
        NULL, &reads);
    CHECK(count == 18);
    for (index = 0; index < 18; index++) {
        CHECK(reads.State[index] == DiagnosticsInputRead && reads.Value[index] == 0x3);
    }
    CHECK(reads.State[18] == DiagnosticsInputNotRead);
    CHECK(reads.State[DIAGNOSTICS_INPUT_REGISTERS - 1] == DiagnosticsInputRead);

    // A reserved pin by number or by address page, and addresses outside the
    // TLMM, are never announced or read.
    memset(&reads, 0, sizeof(reads));
    count = __InputReadChecked(reserved, 6, DiagnosticsInputPins, NULL, &reads);
    CHECK(count == 1 && g_inputEvents[0].Register == &reserved[5]);
    for (index = 0; index < 5; index++) {
        CHECK(reads.State[index] == DiagnosticsInputReservedPin);
    }

    // The clocks, all on. Then every engine is read.
    memset(&clocks, 0, sizeof(clocks));
    __InputResetFake(0x1);
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputClocks,
        NULL, &clocks) == 15);
    for (index = 0; index < DiagnosticsInputEngineCount; index++) {
        CHECK(DiagnosticsInputEngineClocking(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &clocks,
            index) == DiagnosticsInputClocked);
    }
    memset(&reads, 0, sizeof(reads));
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputEngines,
        &clocks, &reads) == 15);

    // Without the clock answers no engine is read.
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputEngines,
        NULL, &reads) == 0);
    CHECK(reads.State[40] == DiagnosticsInputClockOff);

    // IC20's core_2x off: IC20 is not read, I2C1 and IC11 are.
    __InputResetFake(0x1);
    __InputSetValue(0x1C52F0, 0x80000001U);
    __InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputClocks, NULL,
        &clocks);
    CHECK(DiagnosticsInputEngineClocking(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &clocks,
        DiagnosticsInputEngineIc20) == DiagnosticsInputClockIsOff);
    count = __InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputEngines,
        &clocks, &reads);
    CHECK(count == 10);
    for (index = 0; index < g_inputEventCount; index++) {
        CHECK(g_inputEvents[index].Register->Subject != DiagnosticsInputEngineIc20);
    }
    for (index = 40; index < 45; index++) {
        CHECK(reads.State[index] == DiagnosticsInputClockOff);
    }
    CHECK(reads.State[45] == DiagnosticsInputRead && reads.State[54] == DiagnosticsInputRead);

    // The engine's own clock off, or all bits set (no answer): not read.
    __InputResetFake(0x1);
    __InputSetValue(0x128004, 0x80000000U);
    __InputSetValue(0x1C5180, MAX_UINT32);
    __InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputClocks, NULL,
        &clocks);
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputEngines,
        &clocks, &reads) == 5);
    CHECK(reads.State[40] == DiagnosticsInputRead && reads.State[45] == DiagnosticsInputClockOff);
    CHECK(reads.State[50] == DiagnosticsInputClockOff);

    // A clock that was not read keeps its engine unread, even when the
    // others are on.
    __InputResetFake(0x1);
    __InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputClocks, NULL,
        &clocks);
    clocks.State[32] = DiagnosticsInputNotRead;
    clocks.Value[32] = 0;
    CHECK(DiagnosticsInputEngineClocking(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &clocks,
        DiagnosticsInputEngineIc20) == DiagnosticsInputClockNotRead);
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputEngines,
        &clocks, &reads) == 10);
    CHECK(reads.State[40] == DiagnosticsInputClockOff);

    // An engine without any clock row is never read.
    CHECK(DiagnosticsInputEngineClocking(gDiagnosticsInputRegisters, 18, &clocks, DiagnosticsInputEngineIc20) ==
        DiagnosticsInputNoClocks);
    CHECK(DiagnosticsInputEngineClocking(&gDiagnosticsInputRegisters[40], 15, &clocks,
        DiagnosticsInputEngineIc20) == DiagnosticsInputNoClocks);

    // The PDC: version 3.2 reads the five pins, an older version or no
    // answer reads only the version and IRQ_PARAM.
    memset(&reads, 0, sizeof(reads));
    __InputResetFake(0x8);
    __InputSetValue(0xB221000, 0x30200);
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputPdc, NULL,
        &reads) == 7);
    __InputResetFake(0x8);
    __InputSetValue(0xB221000, 0x30100);
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputPdc, NULL,
        &reads) == 2);
    CHECK(reads.State[35] == DiagnosticsInputOldPdc && reads.State[39] == DiagnosticsInputOldPdc);
    __InputResetFake(0x8);
    __InputSetValue(0xB221000, MAX_UINT32);
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputPdc, NULL,
        &reads) == 2);
    __InputResetFake(0x8);
    __InputSetValue(0xB221000, 0x40000);
    CHECK(__InputReadChecked(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, DiagnosticsInputPdc, NULL,
        &reads) == 7);
}

static void
__CheckInputText(
    enum DiagnosticsInputKind kind,
    UINT32                    value,
    CONST CHAR16*             expected)
{
    struct DiagnosticsInputRegister row = { kind, 0, L"test", L"", 0 };
    CHAR16                          text[DIAGNOSTICS_DECODE_LENGTH];

    DiagnosticsDescribeInputRegister(&row, value, text);
    CHECK(__TextLength(text) <= 79);
    CHECK(__SameText(text, expected));
}

// The register decoders, one value for each state of each field.
static void
__TestInputDecoders(void)
{
    __CheckInputText(DiagnosticsInputPinControl, 0x3, L"func 0 (GPIO), input, pull up, 2 mA");
    __CheckInputText(DiagnosticsInputPinControl, 0x2C7, L"func 1, output, pull up, 8 mA");
    __CheckInputText(DiagnosticsInputPinControl, 0x1C0, L"func 0 (GPIO), input, no pull, 16 mA");
    __CheckInputText(DiagnosticsInputPinControl, 0x3D, L"func 15, input, pull down, 2 mA");
    __CheckInputText(DiagnosticsInputPinControl, 0x2, L"func 0 (GPIO), input, keeper, 2 mA");
    __CheckInputText(DiagnosticsInputPinControl, 0x1803, L"func 0 (GPIO), input, pull up, 2 mA, eGPIO: apps");
    __CheckInputText(DiagnosticsInputPinControl, 0x0803, L"func 0 (GPIO), input, pull up, 2 mA, eGPIO: island");
    __CheckInputText(DiagnosticsInputPinControl, 0x1003, L"func 0 (GPIO), input, pull up, 2 mA");
    __CheckInputText(DiagnosticsInputPinLevel, 0x1, L"reads 1 (high), output value 0");
    __CheckInputText(DiagnosticsInputPinLevel, 0x2, L"reads 0 (low), output value 1");
    __CheckInputText(DiagnosticsInputPinInterrupt, 0x61, L"enabled, level low, to apps");
    __CheckInputText(DiagnosticsInputPinInterrupt, 0x73, L"enabled, level high, raw status on, to apps");
    __CheckInputText(DiagnosticsInputPinInterrupt, 0x0A, L"disabled, falling edge, target 0");
    __CheckInputText(DiagnosticsInputPinInterrupt, 0x26, L"disabled, rising edge, target 1");
    __CheckInputText(DiagnosticsInputPinInterrupt, 0xED, L"enabled, both edges, target 7");
    __CheckInputText(DiagnosticsInputClockBranch, 0x80000000U, L"OFF (CLK_OFF 1)");
    __CheckInputText(DiagnosticsInputClockBranch, 0x1, L"on (CLK_OFF 0), enable bit 1");
    __CheckInputText(DiagnosticsInputClockBranch, 0x80000002U, L"OFF (CLK_OFF 1), hardware gating (HW_CTL 1)");
    __CheckInputText(DiagnosticsInputPdcVersion, 0x30200, L"version 3.2.0, 3.2 layout");
    __CheckInputText(DiagnosticsInputPdcVersion, 0x30101, L"version 3.1.1, older layout: IRQ_CFG not read");
    __CheckInputText(DiagnosticsInputPdcParameters, 0x2898, L"152 SPI lines, 40 GPIO lines");
    __CheckInputText(DiagnosticsInputPdcConfig, 0x8, L"level low, enabled");
    __CheckInputText(DiagnosticsInputPdcConfig, 0x2, L"falling edge, disabled");
    __CheckInputText(DiagnosticsInputPdcConfig, 0x1C, L"level high, enabled, GPIO masked");
    __CheckInputText(DiagnosticsInputPdcConfig, 0x2E, L"rising edge, enabled, GPIO status set");
    __CheckInputText(DiagnosticsInputPdcConfig, 0x7, L"both edges, disabled");
    __CheckInputText(DiagnosticsInputPdcConfig, 0x9, L"reserved type, enabled");
    __CheckInputText(DiagnosticsInputEngineFirmware, 0x0312, L"protocol 3 (I2C), firmware 0x12");
    __CheckInputText(DiagnosticsInputEngineFirmware, 0x0205, L"protocol 2 (UART), firmware 0x5");
    __CheckInputText(DiagnosticsInputEngineFirmware, 0x0900, L"protocol 9 (unknown), firmware 0x0");
    __CheckInputText(DiagnosticsInputEngineInterface, 0x0, L"FIFOs on");
    __CheckInputText(DiagnosticsInputEngineInterface, 0x1, L"FIFOs OFF: only GPI DMA moves data");
    __CheckInputText(DiagnosticsInputEngineTxFifo, 0x20100000U, L"TX FIFO 16 words of 32 bits");
    __CheckInputText(DiagnosticsInputEngineTxFifo, 0x20C00000U, L"TX FIFO 0 (192 on QUP 3.10+) words of 32 bits");
    __CheckInputText(DiagnosticsInputEngineRxFifo, 0x08400000U, L"RX FIFO 0 (64 on QUP 3.10+) words of 8 bits");
    __CheckInputText(DiagnosticsInputEngineStatus, 0x0, L"main idle, second idle");
    __CheckInputText(DiagnosticsInputEngineStatus, 0x1001, L"main command running, second command running");
}

// Sets every register of the table as read with the value the fake returns
// for it, so the answer lines can be checked.
static void
__InputReadAll(
    struct DiagnosticsInputReads* reads)
{
    UINT32 index;

    for (index = 0; index < DIAGNOSTICS_INPUT_REGISTERS; index++) {
        reads->State[index] = DiagnosticsInputRead;
        reads->Value[index] = __InputTestRead((VOID*)g_inputEvents, &gDiagnosticsInputRegisters[index]);
    }
    g_inputEventCount = 0;
}

// The answer lines and the I9 answer.
static void
__TestInputAnswers(void)
{
    struct DiagnosticsInputReads reads;
    CHAR16                       text[DIAGNOSTICS_DECODE_LENGTH];
    UINT32                       cursor;
    UINT32                       lines;

    // Pins: the touchpad line as firmware should leave it, ECAP's pin in
    // function 1, the keyboard's pin as an output, the lid not read.
    __InputResetFake(0x7);
    __InputSetValue(0xF103000, 0x3);
    __InputSetValue(0xF103004, 0x1);
    __InputSetValue(0xF103008, 0x61);
    __InputSetValue(0xF12B000, 0x7);
    __InputSetValue(0xF12B004, 0x0);
    __InputSetValue(0xF12B008, 0x0A);
    __InputSetValue(0xF143000, 0x203);
    __InputSetValue(0xF101000, 0x3);
    __InputSetValue(0xF128000, MAX_UINT32);
    __InputSetValue(0xF129000, 0xB);
    __InputReadAll(&reads);
    reads.State[9] = DiagnosticsInputNotRead;
    reads.State[16] = DiagnosticsInputReservedPin;
    cursor = 0;
    lines = 0;
    while (DiagnosticsInputPinLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads, &cursor,
        text)) {
        lines++;
        CHECK(__TextLength(text) <= 79);
        switch (lines) {
            case 1:
                CHECK(__SameText(text, L"GPIO 3 TCPD int: GPIO input, reads 1, pull up, int on, level low"));
                break;
            case 2:
                CHECK(__SameText(text, L"GPIO 43 ECAP int: func 1, NOT GPIO, reads 0, pull up, int off, falling edge"));
                break;
            case 3:
                CHECK(__SameText(text, L"GPIO 67 ECKB int: GPIO OUTPUT, reads 1, pull up, int on, rising edge"));
                break;
            case 4:
                CHECK(__SameText(text, L"GPIO 92 lid int: not read"));
                break;
            case 5:
                CHECK(__SameText(text, L"GPIO 0 I2C1 SDA: func 1 (I2C), pull up"));
                break;
            case 6:
                CHECK(__SameText(text, L"GPIO 1 I2C1 SCL: NOT I2C: func 0, pull up"));
                break;
            case 7:
                CHECK(__SameText(text, L"GPIO 40 IC11 SDA: all bits set, no answer"));
                break;
            case 8:
                CHECK(__SameText(text, L"GPIO 41 IC11 SCL: NOT I2C: func 2, pull up"));
                break;
            case 9:
                CHECK(__SameText(text, L"GPIO 76 IC20 SDA: not read, reserved pin"));
                break;
            default:
                break;
        }
    }
    CHECK(lines == 10 && cursor == DIAGNOSTICS_INPUT_REGISTERS);

    // Clocks: all on, two off (one under hardware gating), one not read.
    __InputResetFake(0x1);
    __InputReadAll(&reads);
    DiagnosticsInputClockLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineIc20, text);
    CHECK(__SameText(text, L"IC20: all 5 clocks on"));
    reads.Value[30] = 0x80000002U;
    reads.Value[32] = 0x80000000U;
    DiagnosticsInputClockLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineIc20, text);
    CHECK(__SameText(text, L"IC20: OFF: s_ahb (HW_CTL), core_2x"));
    reads.State[20] = DiagnosticsInputNotRead;
    DiagnosticsInputClockLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineIc20, text);
    CHECK(__SameText(text, L"IC20: OFF: s_ahb (HW_CTL), core_2x, 1 of 5 clocks not read"));
    DiagnosticsInputClockLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineI2c1, text);
    CHECK(__SameText(text, L"I2C1: all 5 clocks on"));
    reads.State[21] = DiagnosticsInputNotRead;
    DiagnosticsInputClockLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineI2c1, text);
    CHECK(__SameText(text, L"I2C1: 1 of 5 clocks not read"));
    DiagnosticsInputClockLine(gDiagnosticsInputRegisters, 18, &reads, DiagnosticsInputEngineI2c1, text);
    CHECK(__SameText(text, L"I2C1: no clock in the table"));

    // The PDC: the I9 answer and the line of each pin.
    __InputResetFake(0x8);
    __InputReadAll(&reads);
    CHECK(DiagnosticsInputPdcUsability(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads) ==
        DiagnosticsInputPdcUsable);
    reads.Value[36] = 0xA;
    reads.Value[37] = 0xF;
    CHECK(DiagnosticsInputPdcUsability(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads) ==
        DiagnosticsInputPdcUsable);
    reads.Value[38] = 0xE;
    CHECK(DiagnosticsInputPdcUsability(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads) ==
        DiagnosticsInputPdcNotUsable);
    reads.Value[38] = 0x0;
    CHECK(DiagnosticsInputPdcUsability(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads) ==
        DiagnosticsInputPdcNotUsable);
    reads.Value[38] = 0xC;
    CHECK(DiagnosticsInputPdcUsability(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads) ==
        DiagnosticsInputPdcNotUsable);
    reads.Value[38] = MAX_UINT32;
    CHECK(DiagnosticsInputPdcUsability(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads) ==
        DiagnosticsInputPdcNotUsable);
    reads.State[39] = DiagnosticsInputOldPdc;
    CHECK(DiagnosticsInputPdcUsability(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads) ==
        DiagnosticsInputPdcNotKnown);
    CHECK(DiagnosticsInputPdcUsability(gDiagnosticsInputRegisters, 18, &reads) == DiagnosticsInputPdcNotKnown);
    cursor = 0;
    lines = 0;
    while (DiagnosticsInputPdcLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads, &cursor,
        text)) {
        lines++;
        CHECK(__TextLength(text) <= 79);
        switch (lines) {
            case 1:
                CHECK(__SameText(text, L"ECKB GPIO 67 PDC 132: level low, enabled, usable, GIC level high"));
                break;
            case 2:
                CHECK(__SameText(text, L"TCPD GPIO 3 PDC 115: falling edge, enabled, usable, GIC rising edge"));
                break;
            case 3:
                CHECK(__SameText(text, L"ECAP GPIO 43 PDC 192: both edges, enabled, usable, GIC rising edge"));
                break;
            case 4:
                CHECK(__SameText(text, L"lid GPIO 92 PDC 182: all bits set, no answer"));
                break;
            default:
                CHECK(__SameText(text, L"ECGE GPIO 66 PDC 186: not read, PDC older than 3.2 or no answer"));
                break;
        }
    }
    CHECK(lines == 5);
    reads.Value[35] = 0xE;
    reads.Value[36] = 0x4;
    cursor = 0;
    CHECK(DiagnosticsInputPdcLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads, &cursor, text));
    CHECK(__SameText(text, L"ECKB GPIO 67 PDC 132: rising edge, enabled, NOT usable, GIC rising edge"));
    CHECK(DiagnosticsInputPdcLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads, &cursor, text));
    CHECK(__SameText(text, L"TCPD GPIO 3 PDC 115: level high, DISABLED, NOT usable, GIC level high"));

    // The engines: I2C with FIFOs, another protocol with FIFOs off, and one
    // not read.
    __InputResetFake(0x0);
    __InputSetValue(0x88C068, 0x0312);
    __InputSetValue(0x88CE24, 0x20100000U);
    __InputSetValue(0x88CE28, 0x20100000U);
    __InputSetValue(0xB80068, 0x0205);
    __InputSetValue(0xB80064, 0x1);
    __InputSetValue(0xB80E24, 0x08400000U);
    __InputSetValue(0xB80E28, 0x08400000U);
    __InputSetValue(0xB80040, 0x1);
    __InputReadAll(&reads);
    DiagnosticsInputEngineLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineIc20, text);
    CHECK(__SameText(text, L"IC20: I2C, FIFOs on, TX 16, RX 16 words of 32 bits, idle"));
    DiagnosticsInputEngineLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineI2c1, text);
    CHECK(__TextLength(text) <= 79);
    CHECK(__SameText(text, L"I2C1: NOT I2C (UART), FIFOs OFF, TX 0 or 64, RX 0 or 64 words of 8 bits, busy"));
    reads.State[50] = DiagnosticsInputClockOff;
    DiagnosticsInputEngineLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineIc11, text);
    CHECK(__SameText(text, L"IC11: not read, a clock is off or was not read"));
    reads.State[50] = DiagnosticsInputRead;
    reads.Value[50] = MAX_UINT32;
    DiagnosticsInputEngineLine(gDiagnosticsInputRegisters, DIAGNOSTICS_INPUT_REGISTERS, &reads,
        DiagnosticsInputEngineIc11, text);
    CHECK(__SameText(text, L"IC11: all bits set, no answer"));
    DiagnosticsInputEngineLine(gDiagnosticsInputRegisters, 40, &reads, DiagnosticsInputEngineIc11, text);
    CHECK(__SameText(text, L"IC11: not in the table"));
}

// The PMIC pages (stage 0 of docs/x2-pmic-design.md). The test builds a
// model of a version 8 arbiter with made-up values: the core registers, bus
// 0's APID table and owner table, EE 0's observer channels and a PMIC at SID
// 0 behind them, plus any other register by address. The model checks the
// rules as the code uses it: a write channel is only read for an APID whose
// owner register says EE 0, a command is only written to the CMD register of
// one of EE 0's observer channels and only as a one-byte read, commands run
// at TPL_HIGH_LEVEL, and STATUS is read at most 1000 times per command.
#define TEST_PMIC_EVENTS      2304U
#define TEST_PMIC_GICD        0x17000000ULL
#define TEST_PMIC_EE_OBSERVER 0x40000U
#define TEST_PMIC_READ        0x08000000U

// One call that the code under test made on the model.
enum __PmicEventType {
    __PmicEventRead,
    __PmicEventTable,
    __PmicEventQuiet,
    __PmicEventWrite,
    __PmicEventStall,
    __PmicEventRaise,
    __PmicEventRestore
};

static struct {
    enum __PmicEventType Type;
    UINT64               Address;
    UINT32               Value;
} g_pmicEvents[TEST_PMIC_EVENTS];
static UINT32 g_pmicEventCount;

// The model. Status is the STATUS value once a command is done, which
// happens at poll DoneAt (counted from 1). A DoneAt of 0 never finishes.
// RDATA0 may only be read after a STATUS of exactly DataStatus, the value
// the test expects to complete the read.
static struct {
    UINT32  Version;
    UINT32  Counts[DIAGNOSTICS_PMIC_BUSES];
    UINT32  Map[DIAGNOSTICS_PMIC_APID_LIMIT];
    UINT32  Owners[DIAGNOSTICS_PMIC_APID_LIMIT];
    UINT8   Pmic[0x10000];
    UINT32  Status;
    UINT32  DataStatus;
    UINT32  DoneAt;
    UINT32  Polls;
    UINT64  Channel;
    UINT32  Command;
    BOOLEAN RefuseWrite;
    EFI_TPL Level;
    UINT64  OtherAddress[16];
    UINT32  OtherValue[16];
    UINT32  OtherCount;
} g_pmic;

static VOID
__PmicEvent(
    enum __PmicEventType type,
    UINT64               address,
    UINT32               value)
{
    CHECK(g_pmicEventCount < TEST_PMIC_EVENTS);
    g_pmicEvents[g_pmicEventCount].Type = type;
    g_pmicEvents[g_pmicEventCount].Address = address;
    g_pmicEvents[g_pmicEventCount].Value = value;
    g_pmicEventCount++;
}

static void
__PmicSetOther(
    UINT64 address,
    UINT32 value)
{
    CHECK(g_pmic.OtherCount < 16);
    g_pmic.OtherAddress[g_pmic.OtherCount] = address;
    g_pmic.OtherValue[g_pmic.OtherCount] = value;
    g_pmic.OtherCount++;
}

static UINT32
__PmicModelValue(
    UINT64 address)
{
    UINT32 index;

    if (address >= DIAGNOSTICS_PMIC_CORE && address < DIAGNOSTICS_PMIC_CORE + 0x14U) {
        return address == DIAGNOSTICS_PMIC_CORE ? g_pmic.Version :
            g_pmic.Counts[(address - DIAGNOSTICS_PMIC_CORE - 4U) / 4U];
    }
    if (address >= DIAGNOSTICS_PMIC_OWNERS && address < DIAGNOSTICS_PMIC_OWNERS + 4U * DIAGNOSTICS_PMIC_APID_LIMIT) {
        return g_pmic.Owners[(address - DIAGNOSTICS_PMIC_OWNERS) / 4U];
    }
    for (index = 0; index < g_pmic.OtherCount; index++) {
        if (g_pmic.OtherAddress[index] == address) {
            return g_pmic.OtherValue[index];
        }
    }
    return 0;
}

// An announced read. Never while the priority is raised, never of an
// observer channel, and a write channel only for an APID of EE 0.
static UINT32
__PmicTestRead(
    VOID*         Context,
    CONST CHAR16* Name,
    UINT64        Address)
{
    UINT32 apid;

    CHECK(Context == (VOID*)&g_pmic);
    CHECK(Name && __TextLength(Name) <= 24);
    CHECK(g_pmic.Level == TPL_APPLICATION);
    CHECK(Address < DIAGNOSTICS_PMIC_OBSERVER || Address >= DIAGNOSTICS_PMIC_OBSERVER + 0x400000U);
    if (Address >= DIAGNOSTICS_PMIC_CHANNELS && Address < DIAGNOSTICS_PMIC_CHANNELS + 0x400000U) {
        apid = (UINT32)((Address - DIAGNOSTICS_PMIC_CHANNELS) / DIAGNOSTICS_PMIC_WRITE_CHANNEL_SIZE);
        CHECK(apid < DIAGNOSTICS_PMIC_APID_LIMIT && (g_pmic.Owners[apid] & 7U) == 0);
    }
    __PmicEvent(__PmicEventRead, Address, 0);
    return __PmicModelValue(Address);
}

static VOID
__PmicTestReadTable(
    VOID*         Context,
    CONST CHAR16* Name,
    UINT64        Address,
    UINT32        Count,
    UINT32*       Values)
{
    UINT32 index;

    CHECK(Context == (VOID*)&g_pmic && Name);
    CHECK(g_pmic.Level == TPL_APPLICATION);
    CHECK(Address == DIAGNOSTICS_PMIC_MAP && Count && Count <= DIAGNOSTICS_PMIC_APID_LIMIT);
    __PmicEvent(__PmicEventTable, Address, Count);
    for (index = 0; index < Count; index++) {
        Values[index] = g_pmic.Map[index];
    }
}

// STATUS and RDATA0 of the channel of the last command, only while raised.
// RDATA0 answers with the PMIC byte that the channel's APID and the
// command's address byte select, as the arbiter does.
static UINT32
__PmicTestReadQuiet(
    VOID*  Context,
    UINT64 Address)
{
    UINT32 apid;
    UINT32 ppid;

    CHECK(Context == (VOID*)&g_pmic);
    CHECK(g_pmic.Level == TPL_HIGH_LEVEL);
    __PmicEvent(__PmicEventQuiet, Address, 0);
    if (Address == g_pmic.Channel + 0x8U) {
        g_pmic.Polls++;
        CHECK(g_pmic.Polls <= DIAGNOSTICS_PMIC_POLL_LIMIT);
        if (g_pmic.DoneAt && g_pmic.Polls >= g_pmic.DoneAt) {
            return g_pmic.Status;
        }
        return 0;
    }
    CHECK(Address == g_pmic.Channel + 0x18U);
    CHECK(g_pmic.DoneAt && g_pmic.Polls >= g_pmic.DoneAt && g_pmic.Status == g_pmic.DataStatus);
    apid = (UINT32)((g_pmic.Channel - DIAGNOSTICS_PMIC_OBSERVER) / 0x20U);
    ppid = g_pmic.Map[apid] & 0x1FFFU;
    return 0xA5A5A500U | g_pmic.Pmic[(ppid << 8) | ((g_pmic.Command >> 4) & 0xFFU)];
}

static BOOLEAN
__PmicTestWriteCommand(
    VOID*  Context,
    UINT64 Address,
    UINT32 Command)
{
    CHECK(Context == (VOID*)&g_pmic);
    CHECK(g_pmic.Level == TPL_HIGH_LEVEL);
    CHECK(Address >= DIAGNOSTICS_PMIC_OBSERVER && Address < DIAGNOSTICS_PMIC_OBSERVER + TEST_PMIC_EE_OBSERVER);
    CHECK((Address - DIAGNOSTICS_PMIC_OBSERVER) % 0x20U == 0);
    CHECK((Command & ~0xFF0U) == TEST_PMIC_READ);
    __PmicEvent(__PmicEventWrite, Address, Command);
    if (g_pmic.RefuseWrite) {
        return FALSE;
    }
    g_pmic.Channel = Address;
    g_pmic.Command = Command;
    g_pmic.Polls = 0;
    return TRUE;
}

static VOID
__PmicTestStall(
    VOID*  Context,
    UINT32 Microseconds)
{
    CHECK(Context == (VOID*)&g_pmic && Microseconds == 1);
    CHECK(g_pmic.Level == TPL_HIGH_LEVEL);
    __PmicEvent(__PmicEventStall, 0, Microseconds);
}

static EFI_TPL
__PmicTestRaise(
    VOID*   Context,
    EFI_TPL Level)
{
    CHECK(Context == (VOID*)&g_pmic);
    CHECK(Level == TPL_HIGH_LEVEL && g_pmic.Level == TPL_APPLICATION);
    __PmicEvent(__PmicEventRaise, 0, (UINT32)Level);
    g_pmic.Level = Level;
    return TPL_APPLICATION;
}

static VOID
__PmicTestRestore(
    VOID*   Context,
    EFI_TPL Previous)
{
    CHECK(Context == (VOID*)&g_pmic);
    CHECK(Previous == TPL_APPLICATION && g_pmic.Level == TPL_HIGH_LEVEL);
    __PmicEvent(__PmicEventRestore, 0, (UINT32)Previous);
    g_pmic.Level = Previous;
}

static const struct DiagnosticsPmicAccess g_pmicAccess = {
    (VOID*)&g_pmic, __PmicTestRead, __PmicTestReadTable, __PmicTestReadQuiet, __PmicTestWriteCommand,
    __PmicTestStall, __PmicTestRaise, __PmicTestRestore
};

static struct DiagnosticsPmicCore g_pmicCore;
static struct DiagnosticsPmicMap  g_pmicMap;
static struct DiagnosticsPmicCore g_pmicCoreAgain;
static struct DiagnosticsPmicMap  g_pmicMapAgain;

// A version 8 arbiter with 300 APIDs on bus 0. The PON block (PPID 0x013)
// has APID 5 (an EE 3 write owner, the interrupt owner) and APID 9 (EE 0;
// its owner register reads 0x8, and bits above 2 are not the EE). The PBS
// block (PPID 0x008) has APID 20 of EE 0. APID 30 is PPID 0x113 (SID 1), and
// APID 31 is PPID 0x1013 (SID 16, peripheral 0x13), which is not PON.
static void
__PmicResetModel(void)
{
    UINT32 apid;

    memset(&g_pmic, 0, sizeof(g_pmic));
    g_pmic.Level = TPL_APPLICATION;
    g_pmic.Version = 0x80000000U;
    g_pmic.Counts[0] = 0xE12CU;
    g_pmic.Counts[1] = 0x1050U;
    g_pmic.Counts[2] = 0x20U;
    g_pmic.Counts[3] = 0;
    for (apid = 40; apid < 60; apid++) {
        g_pmic.Map[apid] = 0x200U + apid;
    }
    g_pmic.Map[5] = 0x80000013U;
    g_pmic.Map[9] = 0x00000013U;
    g_pmic.Map[20] = 0x80000008U;
    g_pmic.Map[30] = 0x80000113U;
    g_pmic.Map[31] = 0x00001013U;
    g_pmic.Owners[5] = 3;
    g_pmic.Owners[9] = 0x8;
    g_pmic.Owners[20] = 0;
    g_pmic.Pmic[0x1304] = 0x21;
    g_pmic.Pmic[0x1305] = 0x09;
    g_pmic.Pmic[0x1310] = 0x80;
    g_pmic.Pmic[0x1315] = 0xC0;
    g_pmic.Pmic[0x0871] = 0x07;
    g_pmic.Status = 1;
    g_pmic.DataStatus = 1;
    g_pmic.DoneAt = 3;
    g_pmicEventCount = 0;
}

// Runs steps 1, 4 and 5 against the model.
static void
__PmicPartA(void)
{
    DiagnosticsPmicReadCore(&g_pmicAccess, &g_pmicCore);
    DiagnosticsPmicReadMap(&g_pmicAccess, &g_pmicCore, &g_pmicMap);
    DiagnosticsPmicReadOwners(&g_pmicAccess, &g_pmicMap);
}

// The addresses against the design and Linux's sources, written out in full.
static void
__TestPmicTable(void)
{
    static const struct {
        enum DiagnosticsPmicRegisterKind Kind;
        UINT32                           Step;
        UINT32                           Address;
    } expected[DiagnosticsPmicRegisterCount] = {
        { DiagnosticsPmicPonType, 7, 0x1304 },
        { DiagnosticsPmicPonSubtype, 7, 0x1305 },
        { DiagnosticsPmicPonSetType, 8, 0x1311 },
        { DiagnosticsPmicPonPolarityHigh, 8, 0x1312 },
        { DiagnosticsPmicPonPolarityLow, 8, 0x1313 },
        { DiagnosticsPmicPonEnableSet, 8, 0x1315 },
        { DiagnosticsPmicPonLatchedStatus, 8, 0x1318 },
        { DiagnosticsPmicPbsDebounce, 9, 0x0871 },
        { DiagnosticsPmicPonRealTimeStatus, 10, 0x1310 }
    };
    UINT32 index;

    CHECK(DIAGNOSTICS_PMIC_CORE == 0x0C400000ULL && DIAGNOSTICS_PMIC_MAP == 0x0C403000ULL);
    CHECK(DIAGNOSTICS_PMIC_OBSERVER == 0x0C4C0000ULL && DIAGNOSTICS_PMIC_CHANNELS == 0x0C900000ULL);
    CHECK(DIAGNOSTICS_PMIC_OWNERS == 0x0C42A000ULL && DIAGNOSTICS_PMIC_INTERRUPTS == 0x0C8C0000ULL);
    CHECK(DIAGNOSTICS_PMIC_PDC == 0x0B220000ULL);
    CHECK(DIAGNOSTICS_PMIC_PON_PPID == 0x013 && DIAGNOSTICS_PMIC_PBS_PPID == 0x008);
    CHECK(DIAGNOSTICS_PMIC_POLL_LIMIT == 1000 && DIAGNOSTICS_PMIC_APID_LIMIT == 2048);
    for (index = 0; index < DiagnosticsPmicRegisterCount; index++) {
        CHECK(gDiagnosticsPmicRegisters[index].Kind == expected[index].Kind);
        CHECK(gDiagnosticsPmicRegisters[index].Step == expected[index].Step);
        CHECK(gDiagnosticsPmicRegisters[index].Address == expected[index].Address);
        CHECK(__TextLength(gDiagnosticsPmicRegisters[index].Name) <= 16);
    }
    CHECK(gDiagnosticsPmicLines[0].Bus == 0 && gDiagnosticsPmicLines[0].PdcPin == 1 &&
        gDiagnosticsPmicLines[0].Gsiv == 778);
    CHECK(gDiagnosticsPmicLines[1].Bus == 1 && gDiagnosticsPmicLines[1].PdcPin == 3 &&
        gDiagnosticsPmicLines[1].Gsiv == 780);
    CHECK(gDiagnosticsPmicLines[2].Bus == 2 && gDiagnosticsPmicLines[2].PdcPin == 72 &&
        gDiagnosticsPmicLines[2].Gsiv == 580);
}

// Step 1 and the version rule.
static void
__TestPmicCore(void)
{
    CHAR16 text[DIAGNOSTICS_DECODE_LENGTH];
    UINT32 index;

    CHECK(DiagnosticsPmicArbiterOf(0x80000000U) == DiagnosticsPmicArbiterV8);
    CHECK(DiagnosticsPmicArbiterOf(0x8004FFFFU) == DiagnosticsPmicArbiterV8);
    CHECK(DiagnosticsPmicArbiterOf(0x80050000U) == DiagnosticsPmicArbiterV8p5);
    CHECK(DiagnosticsPmicArbiterOf(0x8FFFFFFFU) == DiagnosticsPmicArbiterV8p5);
    CHECK(DiagnosticsPmicArbiterOf(0x7FFFFFFFU) == DiagnosticsPmicArbiterOther);
    CHECK(DiagnosticsPmicArbiterOf(0x90000000U) == DiagnosticsPmicArbiterOther);
    CHECK(DiagnosticsPmicArbiterOf(MAX_UINT32) == DiagnosticsPmicArbiterOther);

    __PmicResetModel();
    memset(&g_pmicCore, 0, sizeof(g_pmicCore));
    DiagnosticsPmicVersionLine(&g_pmicCore, text);
    CHECK(__SameText(text, L"Arbiter version: not read"));
    CHECK(DiagnosticsPmicApidCount(&g_pmicCore, 0) == 0);
    DiagnosticsPmicReadCore(&g_pmicAccess, &g_pmicCore);
    CHECK(g_pmicEventCount == 5);
    for (index = 0; index < 5; index++) {
        CHECK(g_pmicEvents[index].Type == __PmicEventRead);
        CHECK(g_pmicEvents[index].Address == 0x0C400000ULL + 4U * index);
    }
    CHECK(DiagnosticsPmicApidCount(&g_pmicCore, 0) == 0x12C);
    CHECK(DiagnosticsPmicApidCount(&g_pmicCore, 1) == 0x1050);
    CHECK(DiagnosticsPmicApidCount(&g_pmicCore, 4) == 0);
    DiagnosticsPmicVersionLine(&g_pmicCore, text);
    CHECK(__SameText(text, L"Arbiter version 0x80000000: v8"));
    DiagnosticsPmicCountsLine(&g_pmicCore, text);
    CHECK(__SameText(text, L"APIDs: bus 0 300, bus 1 4176, bus 2 32, bus 3 0"));
    g_pmicCore.Version = 0x80050001U;
    DiagnosticsPmicVersionLine(&g_pmicCore, text);
    CHECK(__SameText(text, L"Arbiter version 0x80050001: v8.5"));
    g_pmicCore.Version = MAX_UINT32;
    DiagnosticsPmicVersionLine(&g_pmicCore, text);
    CHECK(__TextLength(text) <= 79);
    CHECK(__SameText(text, L"Arbiter version 0xffffffff: NOT v8 or v8.5, steps 4 to 10 do not run"));
}

// Steps 2 and 3: the GIC words and the PDC rule.
static void
__TestPmicLines(void)
{
    static const UINT64 gic[] = { 0x160, 0x148, 0x260, 0x248, 0xCC0, 0xC90 };
    struct DiagnosticsPmicLines lines;
    CHAR16                      text[DIAGNOSTICS_DECODE_LENGTH];
    UINT32                      index;

    __PmicResetModel();
    memset(&lines, 0, sizeof(lines));
    DiagnosticsPmicGicLine(&lines, 0, text);
    CHECK(__SameText(text, L"GSIV 778 (bus 0): GIC not read"));

    // 778 is bit 10 of word 24 and its edge bit is 21 of ICFGR48, 780 bit 12
    // and edge bit 25, 580 bit 4 of word 18 and edge bit 9 of ICFGR36.
    __PmicSetOther(TEST_PMIC_GICD + 0x160, 1U << 10);
    __PmicSetOther(TEST_PMIC_GICD + 0x148, 1U << 4);
    __PmicSetOther(TEST_PMIC_GICD + 0x260, 1U << 12);
    __PmicSetOther(TEST_PMIC_GICD + 0xCC0, 1U << 25);
    __PmicSetOther(TEST_PMIC_GICD + 0xC90, 1U << 9);
    DiagnosticsPmicReadGic(&g_pmicAccess, TEST_PMIC_GICD, &lines);
    CHECK(g_pmicEventCount == 6);
    for (index = 0; index < 6; index++) {
        CHECK(g_pmicEvents[index].Address == TEST_PMIC_GICD + gic[index]);
    }
    DiagnosticsPmicGicLine(&lines, 0, text);
    CHECK(__SameText(text, L"GSIV 778 (bus 0): GIC enabled, not pending, level"));
    DiagnosticsPmicGicLine(&lines, 1, text);
    CHECK(__SameText(text, L"GSIV 780 (bus 1): GIC disabled, PENDING, edge"));
    DiagnosticsPmicGicLine(&lines, 2, text);
    CHECK(__SameText(text, L"GSIV 580 (bus 2): GIC enabled, not pending, edge"));

    // PDC 3.2: the version, then pins 1, 3 and 72.
    __PmicResetModel();
    __PmicSetOther(0x0B221000, 0x30200);
    __PmicSetOther(0x0B220114, 0xC);
    __PmicSetOther(0x0B22011C, 0x4);
    __PmicSetOther(0x0B220230, 0xA);
    DiagnosticsPmicReadPdc(&g_pmicAccess, &lines);
    CHECK(g_pmicEventCount == 4 && lines.PdcState == DiagnosticsPmicStepDone);
    CHECK(g_pmicEvents[0].Address == 0x0B221000 && g_pmicEvents[1].Address == 0x0B220114);
    CHECK(g_pmicEvents[2].Address == 0x0B22011C && g_pmicEvents[3].Address == 0x0B220230);
    DiagnosticsPmicPdcLine(&lines, 0, text);
    CHECK(__SameText(text, L"PDC pin 1 (bus 0): level high, enabled, as Linux sets it up"));
    DiagnosticsPmicPdcLine(&lines, 1, text);
    CHECK(__SameText(text, L"PDC pin 3 (bus 1): level high, DISABLED, NOT as Linux sets it up"));
    DiagnosticsPmicPdcLine(&lines, 2, text);
    CHECK(__SameText(text, L"PDC pin 72 (bus 2): falling edge, enabled, NOT as Linux sets it up"));

    // Older than 3.2, or no answer: only the version.
    __PmicResetModel();
    __PmicSetOther(0x0B221000, 0x30100);
    DiagnosticsPmicReadPdc(&g_pmicAccess, &lines);
    CHECK(g_pmicEventCount == 1 && lines.PdcState == DiagnosticsPmicStepRefused);
    DiagnosticsPmicPdcLine(&lines, 0, text);
    CHECK(__SameText(text, L"PDC pin 1 (bus 0): not read, PDC older than 3.2 or no answer"));
    __PmicResetModel();
    __PmicSetOther(0x0B221000, MAX_UINT32);
    DiagnosticsPmicReadPdc(&g_pmicAccess, &lines);
    CHECK(g_pmicEventCount == 1 && lines.PdcState == DiagnosticsPmicStepRefused);
}

// Steps 4 and 5, Linux's choice of APID, and step 6 with the write channel
// rule.
static void
__TestPmicMap(void)
{
    struct DiagnosticsPmicArbiterInterrupt interrupt;
    CHAR16                                 text[DIAGNOSTICS_DECODE_LENGTH];
    UINT32                                 apid;

    __PmicResetModel();
    __PmicPartA();
    CHECK(g_pmicMap.State == DiagnosticsPmicStepDone && g_pmicMap.Count == 300);
    CHECK(g_pmicEvents[5].Type == __PmicEventTable && g_pmicEvents[5].Value == 300);
    CHECK(g_pmicMap.Valid == 25 && g_pmicMap.Sid0 == 3);
    CHECK(g_pmicMap.Pon.Found == 2 && g_pmicMap.Pon.Apid[0] == 5 && g_pmicMap.Pon.Apid[1] == 9);
    CHECK(g_pmicMap.Pbs.Found == 1 && g_pmicMap.Pbs.Apid[0] == 20);

    // Owners: 0x0C42A000 + 4 * apid, in the order PON then PBS.
    CHECK(g_pmicEventCount == 9);
    CHECK(g_pmicEvents[6].Address == 0x0C42A014 && g_pmicEvents[7].Address == 0x0C42A024);
    CHECK(g_pmicEvents[8].Address == 0x0C42A050);
    CHECK(g_pmicMap.Pon.Owner[0] == 3 && g_pmicMap.Pon.Owner[1] == 0 && g_pmicMap.Pbs.Owner[0] == 0);
    CHECK(DiagnosticsPmicChannel(&g_pmicMap.Pon) == 1 && DiagnosticsPmicChannel(&g_pmicMap.Pbs) == 0);

    DiagnosticsPmicBlockLine(&g_pmicMap, &g_pmicMap.Pon, L"PON", text);
    CHECK(__SameText(text, L"PON (PPID 0x013): 2 APIDs"));
    DiagnosticsPmicApidLine(&g_pmicMap.Pon, 0, text);
    CHECK(__SameText(text, L"  APID 5: write owner EE 3, interrupt owner"));
    DiagnosticsPmicApidLine(&g_pmicMap.Pon, 1, text);
    CHECK(__SameText(text, L"  APID 9: write owner EE 0, not interrupt owner, used for reads"));
    DiagnosticsPmicBlockLine(&g_pmicMap, &g_pmicMap.Pbs, L"PBS", text);
    CHECK(__SameText(text, L"PBS (PPID 0x008): 1 APID"));

    // Linux's choice: the last APID of EE 0, otherwise the first.
    g_pmicMap.Pon.Owner[0] = 0;
    CHECK(DiagnosticsPmicChannel(&g_pmicMap.Pon) == 1);
    g_pmicMap.Pon.Owner[1] = 2;
    CHECK(DiagnosticsPmicChannel(&g_pmicMap.Pon) == 0);
    g_pmicMap.Pon.Owner[0] = 1;
    CHECK(DiagnosticsPmicChannel(&g_pmicMap.Pon) == 0);
    g_pmicMap.Pon.OwnerState[0] = DiagnosticsPmicStepNotRun;
    g_pmicMap.Pon.Owner[0] = 0;
    CHECK(DiagnosticsPmicChannel(&g_pmicMap.Pon) == 0);

    // Step 6 for APID 9 (EE 0): ACC_ENABLE, IRQ_STATUS, the summary word.
    __PmicResetModel();
    __PmicSetOther(0x0C901300, 1);
    __PmicSetOther(0x0C901304, 0x80);
    __PmicSetOther(0x0C8C0000, 1U << 9);
    __PmicPartA();
    CHECK(DiagnosticsPmicWriteChannelReadable(&g_pmicMap, &apid) && apid == 9);
    g_pmicEventCount = 0;
    DiagnosticsPmicReadArbiterInterrupt(&g_pmicAccess, &g_pmicMap, &interrupt);
    CHECK(interrupt.State == DiagnosticsPmicStepDone && interrupt.Apid == 9 && g_pmicEventCount == 3);
    CHECK(g_pmicEvents[0].Address == 0x0C901300 && g_pmicEvents[1].Address == 0x0C901304);
    CHECK(g_pmicEvents[2].Address == 0x0C8C0000);
    DiagnosticsPmicInterruptLine(&interrupt, text);
    CHECK(__SameText(text, L"PON at the arbiter: APID 9, ACC_ENABLE on, IRQ_STATUS 0x80, summary bit SET"));

    // A PON APID of EE 0 past the first 32 uses the next summary word.
    __PmicResetModel();
    g_pmic.Map[9] = 0;
    g_pmic.Map[40] = 0x13;
    __PmicPartA();
    g_pmicEventCount = 0;
    DiagnosticsPmicReadArbiterInterrupt(&g_pmicAccess, &g_pmicMap, &interrupt);
    CHECK(interrupt.Apid == 40 && g_pmicEvents[0].Address == 0x0C900000 + 0x200U * 40 + 0x100);
    CHECK(g_pmicEvents[2].Address == 0x0C8C0004);

    // No PON APID of EE 0: nothing is read.
    __PmicResetModel();
    g_pmic.Owners[9] = 2;
    __PmicPartA();
    CHECK(!DiagnosticsPmicWriteChannelReadable(&g_pmicMap, &apid));
    g_pmicEventCount = 0;
    DiagnosticsPmicReadArbiterInterrupt(&g_pmicAccess, &g_pmicMap, &interrupt);
    CHECK(interrupt.State == DiagnosticsPmicStepRefused && g_pmicEventCount == 0);
    DiagnosticsPmicInterruptLine(&interrupt, text);
    CHECK(__SameText(text, L"PON at the arbiter: not read, no PON APID whose write owner is EE 0"));

    // Owners not read: nothing is read either.
    __PmicResetModel();
    DiagnosticsPmicReadCore(&g_pmicAccess, &g_pmicCore);
    DiagnosticsPmicReadMap(&g_pmicAccess, &g_pmicCore, &g_pmicMap);
    g_pmicEventCount = 0;
    DiagnosticsPmicReadArbiterInterrupt(&g_pmicAccess, &g_pmicMap, &interrupt);
    CHECK(interrupt.State == DiagnosticsPmicStepRefused && g_pmicEventCount == 0);

    // An arbiter that is not version 8 or 8.5, or no APIDs on bus 0: the
    // table is not read.
    __PmicResetModel();
    g_pmic.Version = 0x70000000U;
    __PmicPartA();
    CHECK(g_pmicMap.State == DiagnosticsPmicStepRefused && g_pmicEventCount == 5);
    DiagnosticsPmicBlockLine(&g_pmicMap, &g_pmicMap.Pon, L"PON", text);
    CHECK(__SameText(text, L"PON (PPID 0x013): table not read"));
    __PmicResetModel();
    g_pmic.Counts[0] = 0xE000U;
    __PmicPartA();
    CHECK(g_pmicMap.State == DiagnosticsPmicStepRefused && g_pmicEventCount == 5);

    // A count above the limit reads only the first 2048 entries.
    __PmicResetModel();
    g_pmic.Counts[0] = 0x1FFFU;
    __PmicPartA();
    CHECK(g_pmicMap.Count == DIAGNOSTICS_PMIC_APID_LIMIT && g_pmicEvents[5].Value == DIAGNOSTICS_PMIC_APID_LIMIT);

    // No PON APID at all.
    __PmicResetModel();
    g_pmic.Map[5] = 0;
    g_pmic.Map[9] = 0;
    __PmicPartA();
    DiagnosticsPmicBlockLine(&g_pmicMap, &g_pmicMap.Pon, L"PON", text);
    CHECK(__SameText(text, L"PON (PPID 0x013): NO APID in bus 0's table"));
    CHECK(DiagnosticsPmicChannel(&g_pmicMap.Pon) == DIAGNOSTICS_PMIC_KEPT);
}

// The command rules.
static void
__TestPmicCommand(void)
{
    UINT64 address;

    CHECK(DiagnosticsPmicReadCommand(0x1310) == 0x08000100U);
    CHECK(DiagnosticsPmicReadCommand(0x1304) == 0x08000040U);
    CHECK(DiagnosticsPmicReadCommand(0x0871) == 0x08000710U);
    CHECK(DiagnosticsPmicCommandAllowed(0x0C4C0120, 0x08000100U));
    CHECK(DiagnosticsPmicCommandAllowed(0x0C4FFFE0, 0x08000FF0U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C4C0128, 0x08000100U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C4C0138, 0x08000100U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C500120, 0x08000100U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C4BFFE0, 0x08000100U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C901300, 0x08000100U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C4C0120, 0x00000100U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C4C0120, 0x10000100U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C4C0120, 0x08000101U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C4C0120, 0x08100100U));
    CHECK(!DiagnosticsPmicCommandAllowed(0x0C4C0120, 0x28000100U));

    __PmicResetModel();
    __PmicPartA();
    CHECK(DiagnosticsPmicObserverCommand(&g_pmicMap, 0x1310, &address) && address == 0x0C4C0120);
    CHECK(DiagnosticsPmicObserverCommand(&g_pmicMap, 0x0871, &address) && address == 0x0C4C0280);
    CHECK(!DiagnosticsPmicObserverCommand(&g_pmicMap, 0x1410, &address));
    CHECK(!DiagnosticsPmicObserverCommand(&g_pmicMap, 0x11310, &address));
}

// Checks that one transfer went: raise, one write, polls with a stall
// between, the RDATA0 read when done, restore. Returns the STATUS reads.
static UINT32
__PmicCheckTransfer(
    UINT64  command,
    BOOLEAN done)
{
    UINT32 index = 2;
    UINT32 polls = 0;

    CHECK(g_pmicEventCount >= 3);
    CHECK(g_pmicEvents[0].Type == __PmicEventRaise);
    CHECK(g_pmicEvents[1].Type == __PmicEventWrite && g_pmicEvents[1].Address == command);
    while (index < g_pmicEventCount && g_pmicEvents[index].Type == __PmicEventQuiet &&
        g_pmicEvents[index].Address == command + 8U) {
        polls++;
        index++;
        if (index < g_pmicEventCount && g_pmicEvents[index].Type == __PmicEventStall) {
            index++;
        }
    }
    if (done) {
        CHECK(g_pmicEvents[index].Type == __PmicEventQuiet && g_pmicEvents[index].Address == command + 0x18U);
        index++;
    }
    CHECK(index == g_pmicEventCount - 1 && g_pmicEvents[index].Type == __PmicEventRestore);
    CHECK(g_pmic.Level == TPL_APPLICATION);
    return polls;
}

// Part B: the rule, the transfer and each STATUS answer.
static void
__TestPmicTransfer(void)
{
    UINT32 status;
    UINT32 value;
    UINT32 index;

    // A read of PON_RT_STS through APID 9: done at the third poll.
    __PmicResetModel();
    __PmicPartA();
    CHECK(DiagnosticsPmicPartBCheck(&g_pmicCore, &g_pmicMap) == DiagnosticsPmicPartBAllowed);
    g_pmicEventCount = 0;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1310, &status, &value) ==
        DiagnosticsPmicDone);
    CHECK(value == 0x80 && status == 1);
    CHECK(g_pmicEvents[1].Value == 0x08000100U);
    CHECK(__PmicCheckTransfer(0x0C4C0120, TRUE) == 3);
    for (index = 0; index < g_pmicEventCount; index++) {
        CHECK(g_pmicEvents[index].Type != __PmicEventRead && g_pmicEvents[index].Type != __PmicEventTable);
    }

    // The PBS block goes through its own APID.
    g_pmicEventCount = 0;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x0871, &status, &value) ==
        DiagnosticsPmicDone);
    CHECK(value == 0x07 && g_pmicEvents[1].Value == 0x08000710U);
    __PmicCheckTransfer(0x0C4C0280, TRUE);

    // Never done: exactly 1000 polls, then a time out, no data read.
    g_pmic.DoneAt = 0;
    g_pmicEventCount = 0;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicTimedOut);
    CHECK(value == 0 && status == 0);
    CHECK(__PmicCheckTransfer(0x0C4C0120, FALSE) == DIAGNOSTICS_PMIC_POLL_LIMIT);

    // Version 8 errors.
    g_pmic.DoneAt = 1;
    g_pmic.Status = 0x5;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicDenied);
    CHECK(status == 0x5 && value == 0);
    g_pmic.Status = 0x3;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicFailed);
    g_pmic.Status = 0x9;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicDropped);
    g_pmic.Status = 0x21;
    g_pmic.DataStatus = 0x21;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicDone);
    g_pmic.DataStatus = 1;

    // Version 8.5 errors.
    g_pmicCore.Version = 0x80050000U;
    g_pmic.Status = 0x21;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicDenied);
    g_pmic.Status = 0x5;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicCrcError);
    g_pmic.Status = 0x9;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicParityError);
    g_pmic.Status = 0x11;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicNack);
    g_pmic.Status = 0x41;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicDropped);
    g_pmic.Status = 0x3;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicFailed);

    // A write refused at the last moment: no poll, the priority restored.
    g_pmic.Status = 1;
    g_pmic.RefuseWrite = TRUE;
    g_pmicEventCount = 0;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1304, &status, &value) ==
        DiagnosticsPmicWriteRefused);
    CHECK(g_pmicEventCount == 3 && g_pmicEvents[2].Type == __PmicEventRestore);
    g_pmic.RefuseWrite = FALSE;

    // Another block, or no PBS APID: nothing happens.
    g_pmicEventCount = 0;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1410, &status, &value) ==
        DiagnosticsPmicNoChannel);
    g_pmicMap.Pbs.Found = 0;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x0871, &status, &value) ==
        DiagnosticsPmicNoChannel);
    CHECK(g_pmicEventCount == 0);

    // Part B needs version 8 or 8.5 and a PON APID, checked in the transfer
    // itself too.
    __PmicResetModel();
    __PmicPartA();
    g_pmicCore.Version = 0x70000000U;
    CHECK(DiagnosticsPmicPartBCheck(&g_pmicCore, &g_pmicMap) == DiagnosticsPmicPartBNoVersion);
    g_pmicEventCount = 0;
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1310, &status, &value) ==
        DiagnosticsPmicNotAllowed);
    g_pmicCore.State = DiagnosticsPmicStepNotRun;
    g_pmicCore.Version = 0x80000000U;
    CHECK(DiagnosticsPmicPartBCheck(&g_pmicCore, &g_pmicMap) == DiagnosticsPmicPartBNoVersion);
    g_pmicCore.State = DiagnosticsPmicStepDone;
    g_pmicMap.Pon.Found = 0;
    CHECK(DiagnosticsPmicPartBCheck(&g_pmicCore, &g_pmicMap) == DiagnosticsPmicPartBNoPon);
    CHECK(DiagnosticsPmicTransfer(&g_pmicAccess, &g_pmicCore, &g_pmicMap, 0x1310, &status, &value) ==
        DiagnosticsPmicNotAllowed);
    g_pmicMap.Pon.Found = 2;
    g_pmicMap.State = DiagnosticsPmicStepRefused;
    CHECK(DiagnosticsPmicPartBCheck(&g_pmicCore, &g_pmicMap) == DiagnosticsPmicPartBNoPon);
    CHECK(g_pmicEventCount == 0);
    CHECK(__SameText(DiagnosticsPmicResultText(DiagnosticsPmicTimedOut), L"TIMED OUT after 1000 polls"));
}

static void
__CheckPmicText(
    enum DiagnosticsPmicRegisterKind kind,
    UINT32                           value,
    UINT32                           subtype,
    CONST CHAR16*                    expected)
{
    CHAR16 text[DIAGNOSTICS_DECODE_LENGTH];

    DiagnosticsDescribePmicRegister(&gDiagnosticsPmicRegisters[kind], value, subtype, text);
    CHECK(__TextLength(text) <= 79);
    CHECK(__SameText(text, expected));
}

// The PMIC decoders, the key watch and the comparison of two passes.
static void
__TestPmicAnswers(void)
{
    struct DiagnosticsPmicKeyWatch watch;
    CHAR16                         text[DIAGNOSTICS_DECODE_LENGTH];
    UINT32                         index;

    __CheckPmicText(DiagnosticsPmicPonType, 0x21, MAX_UINT32, L"type 0x21");
    __CheckPmicText(DiagnosticsPmicPonSubtype, 0x09, MAX_UINT32, L"subtype 0x9 (GEN3_HLOS)");
    __CheckPmicText(DiagnosticsPmicPonSubtype, 0x0A, MAX_UINT32, L"subtype 0xa (not named by Linux)");
    __CheckPmicText(DiagnosticsPmicPonSetType, 0x80, MAX_UINT32, L"power key edge, RESIN level");
    __CheckPmicText(DiagnosticsPmicPonPolarityHigh, 0x40, MAX_UINT32, L"power key off, RESIN high or rising");
    __CheckPmicText(DiagnosticsPmicPonPolarityLow, 0xC0, MAX_UINT32,
        L"power key low or falling, RESIN low or falling");
    __CheckPmicText(DiagnosticsPmicPonEnableSet, 0x80, MAX_UINT32, L"power key enabled, RESIN disabled");
    __CheckPmicText(DiagnosticsPmicPonLatchedStatus, 0x00, MAX_UINT32, L"power key not latched, RESIN not latched");
    __CheckPmicText(DiagnosticsPmicPonRealTimeStatus, 0x80, MAX_UINT32, L"power key DOWN, RESIN up");
    __CheckPmicText(DiagnosticsPmicPonRealTimeStatus, 0xC3, MAX_UINT32,
        L"power key DOWN, RESIN DOWN, other bits 0x3");
    __CheckPmicText(DiagnosticsPmicPbsDebounce, 0x07, 0x09, L"debounce 7812 us by Linux's rule");
    __CheckPmicText(DiagnosticsPmicPbsDebounce, 0x0F, MAX_UINT32, L"debounce 2000000 us by Linux's rule");
    __CheckPmicText(DiagnosticsPmicPbsDebounce, 0x07, 0x02, L"debounce 2000000 us by Linux's rule");
    CHECK(DiagnosticsPmicDebounceMicroseconds(0x0, 0x09) == 61);
    CHECK(DiagnosticsPmicDebounceMicroseconds(0x37, 0x04) == 7812);
    CHECK(DiagnosticsPmicDebounceMicroseconds(0x37, 0x03) == 2000000);

    // A press and a release: two change lines, confirmed.
    DiagnosticsPmicKeyStart(&watch, 0x00);
    CHECK(!DiagnosticsPmicKeySample(&watch, 0x00, 100, text));
    CHECK(!DiagnosticsPmicKeySample(&watch, 0x01, 200, text));
    CHECK(DiagnosticsPmicKeySample(&watch, 0x80, 300, text));
    CHECK(__SameText(text, L"0.3 s: RT_STS 0x80, power key DOWN, RESIN up"));
    CHECK(!DiagnosticsPmicKeySample(&watch, 0x80, 400, text));
    CHECK(DiagnosticsPmicKeySample(&watch, 0x00, 1500, text));
    CHECK(__SameText(text, L"1.5 s: RT_STS 0x0, power key up, RESIN up"));
    CHECK(watch.Samples == 5 && watch.PressedSamples == 2 && watch.Releases == 1 && watch.Held == 0x80);
    CHECK(DiagnosticsPmicKeyResult(&watch) == DiagnosticsPmicKeyConfirmed);

    // RESIN alone gives a line and no press.
    DiagnosticsPmicKeyStart(&watch, 0x00);
    CHECK(DiagnosticsPmicKeySample(&watch, 0x40, 100, text));
    CHECK(DiagnosticsPmicKeyResult(&watch) == DiagnosticsPmicKeyNeverDown);

    // Still down at the end, down before the watch, not watched.
    DiagnosticsPmicKeyStart(&watch, 0x00);
    DiagnosticsPmicKeySample(&watch, 0x80, 100, text);
    CHECK(DiagnosticsPmicKeyResult(&watch) == DiagnosticsPmicKeyStillDown);
    DiagnosticsPmicKeyStart(&watch, 0x80);
    DiagnosticsPmicKeySample(&watch, 0x00, 100, text);
    CHECK(DiagnosticsPmicKeyResult(&watch) == DiagnosticsPmicKeyDownBefore);
    memset(&watch, 0, sizeof(watch));
    CHECK(DiagnosticsPmicKeyResult(&watch) == DiagnosticsPmicKeyNotWatched);

    // Two passes of steps 1, 4 and 5.
    __PmicResetModel();
    __PmicPartA();
    DiagnosticsPmicReadCore(&g_pmicAccess, &g_pmicCoreAgain);
    DiagnosticsPmicReadMap(&g_pmicAccess, &g_pmicCoreAgain, &g_pmicMapAgain);
    DiagnosticsPmicReadOwners(&g_pmicAccess, &g_pmicMapAgain);
    CHECK(DiagnosticsPmicChanges(&g_pmicCore, &g_pmicMap, &g_pmicCoreAgain, &g_pmicMapAgain) == 0);
    g_pmicMapAgain.Entries[100] = 0x77;
    CHECK(DiagnosticsPmicChanges(&g_pmicCore, &g_pmicMap, &g_pmicCoreAgain, &g_pmicMapAgain) == 1);
    g_pmicMapAgain.Entries[100] = 0;
    g_pmicMapAgain.Pon.Owner[1] = 4;
    CHECK(DiagnosticsPmicChanges(&g_pmicCore, &g_pmicMap, &g_pmicCoreAgain, &g_pmicMapAgain) == 1);
    g_pmicMapAgain.Pon.Owner[1] = 0;
    g_pmicCoreAgain.Version = 0x80000001U;
    CHECK(DiagnosticsPmicChanges(&g_pmicCore, &g_pmicMap, &g_pmicCoreAgain, &g_pmicMapAgain) == 1);
    g_pmicCoreAgain.Version = 0x80000000U;
    g_pmicMapAgain.Pbs.Found = 2;
    CHECK(DiagnosticsPmicChanges(&g_pmicCore, &g_pmicMap, &g_pmicCoreAgain, &g_pmicMapAgain) == 1);

    // Every line fits the screen.
    for (index = 0; index < DIAGNOSTICS_PMIC_LINES; index++) {
        struct DiagnosticsPmicLines lines;

        memset(&lines, 0, sizeof(lines));
        lines.GicState = DiagnosticsPmicStepDone;
        lines.PdcState = DiagnosticsPmicStepDone;
        lines.Enable[index] = MAX_UINT32;
        lines.Pending[index] = MAX_UINT32;
        lines.Trigger[index] = MAX_UINT32;
        lines.PdcConfig[index] = 0x3E;
        DiagnosticsPmicGicLine(&lines, index, text);
        CHECK(__TextLength(text) <= 79);
        DiagnosticsPmicPdcLine(&lines, index, text);
        CHECK(__TextLength(text) <= 79);
    }
}

void
_start(void)
{
    static const char message[] = "UEFI loader diagnostics decoding (memory map, MADT, IORT, SMMUv3 fields, "
                                  "MCFG, Zenbook check, USB and MMU-500 fields, xHCI capabilities, "
                                  "context banks, table walk, MMU-500 survey, input pages, PMIC pages): PASS\n";

    __TestSummary();
    __TestRanges();
    __TestTypes();
    __TestMadt();
    __TestIort();
    __TestSmmuDecoders();
    __TestItsDecoders();
    __TestMemoryAttributes();
    __TestMcfg();
    __TestZenbookGate();
    __TestUsbDecoders();
    __TestXhciCapabilities();
    __TestMmu500();
    __TestMmu500Zenbook();
    __TestMmu500Bank();
    __TestWalkSetup();
    __TestTableWalk();
    __TestWalkProbes();
    __TestMmu500Survey();
    __TestInputTable();
    __TestInputReadPlan();
    __TestInputDecoders();
    __TestInputAnswers();
    __TestPmicTable();
    __TestPmicCore();
    __TestPmicLines();
    __TestPmicMap();
    __TestPmicCommand();
    __TestPmicTransfer();
    __TestPmicAnswers();

    __Syscall(SYSCALL_WRITE, STANDARD_OUTPUT, (long)message, sizeof(message) - 1);
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
