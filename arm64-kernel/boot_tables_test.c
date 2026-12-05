// Count the boot translation tables the production identity map code uses for
// a memory map shaped like the one of the Snapdragon X2 Elite laptop. The
// production kernel/arch/aarch64/common/memory.c is included as it is, and
// only its boot map path runs (Arm64LimitBootMemory, Arm64ValidateBootMemory
// and __MapBootMemory). The table arena is the real one inside memory.c. The
// tables are only written, never used for translation, so the high physical
// addresses in the map are never touched. memory.c holds AArch64 system
// instructions, so this is a freestanding AArch64 program run under
// qemu-aarch64, without a C library.
#include "../../kernel/arch/aarch64/common/memory.c"

// Linux AArch64 system call numbers used by this freestanding program.
#define SYSCALL_WRITE   64
#define SYSCALL_EXIT    93
#define STANDARD_OUTPUT 1

#define TEST_MAX_ENTRIES 512
#define TEST_IDENTITY_LIMIT 0x8000000000ULL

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

// Ends the program with a non-zero exit code taken from the failed line.
#define CHECK(value) do { if (!(value)) { __Syscall(SYSCALL_EXIT, 1 + __LINE__ % 250, 0, 0); } } while (0)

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

// Only the boot path runs. These are reached from code the linker keeps, but
// never called by it.
oserr_t
AllocatePhysicalMemory(
    _In_  uint64_t   mask,
    _In_  int        pageCount,
    _Out_ uintptr_t* pages)
{
    (void)mask;
    (void)pageCount;
    (void)pages;
    return OS_EOOM;
}

PlatformDevicePool_t
Arm64SelectedDevicePool(void)
{
    PlatformDevicePool_t pool = { 0 };
    return pool;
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

static void
__Add(
    _In_ enum VBootMemoryType type,
    _In_ uint64_t             base,
    _In_ uint64_t             end)
{
    CHECK(g_entryCount < TEST_MAX_ENTRIES && end > base);
    g_entries[g_entryCount++] = (struct VBootMemoryEntry){
        .Type = type, .PhysicalBase = base, .Length = end - base, .Attributes = 0x100f
    };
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
// a boundary at 0x8c0000000, and a 16 GiB bank above the identity limit.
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
    __Add(VBootMemoryType_Reserved, 0x81d20000, 0x81d30000);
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

    g_boot = (struct VBoot){ .Magic = VBOOT_MAGIC, .Version = VBOOT_VERSION,
        .Memory = { g_entryCount, sizeof(g_entries[0]), (uintptr_t)g_entries } };
}

void
_start(void)
{
    struct Arm64UnusedMemory unused;

    __BuildLaptopMap();
    CHECK(Arm64LimitBootMemory(&g_boot, TEST_IDENTITY_LIMIT, &unused) == OS_EOK);
    CHECK(unused.AvailableBytes == 0x400000000ULL);
    CHECK(unused.Base == 0x8800000000ULL && unused.End == 0x8c00000000ULL);
    CHECK(Arm64ValidateBootMemory(&g_boot, TEST_IDENTITY_LIMIT) == OS_EOK);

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
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
