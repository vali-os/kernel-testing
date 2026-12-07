// Check the data decoding of the UEFI loader's diagnostics screen: the memory
// map summary, the merged range list, memory type lookup, the short names,
// the MADT GIC decoding, the IORT walk and SMMUv3 fields, and for the
// Zenbook checks the memory attribute names, the MCFG windows, the IORT check
// that guards them, and the USB and MMU-500 register decoders. The production boot/uefi/diagnostics-data.c is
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
    CHECK(__SameText(text, L"DWC_usb31 core (release not read)"));
    DiagnosticsDescribeDwc3Id(0x33320000U, text);
    CHECK(__SameText(text, L"DWC_usb32 core (release not read)"));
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

void
_start(void)
{
    static const char message[] = "UEFI loader diagnostics decoding (memory map, MADT, IORT, SMMUv3 fields, "
                                  "MCFG, Zenbook check, USB and MMU-500 fields): PASS\n";

    __TestSummary();
    __TestRanges();
    __TestTypes();
    __TestMadt();
    __TestIort();
    __TestSmmuDecoders();
    __TestMemoryAttributes();
    __TestMcfg();
    __TestZenbookGate();
    __TestUsbDecoders();
    __TestMmu500();

    __Syscall(SYSCALL_WRITE, STANDARD_OUTPUT, (long)message, sizeof(message) - 1);
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
