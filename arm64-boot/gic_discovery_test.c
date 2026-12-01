// Check the UEFI loader's reading of the MADT GIC distributor entry: which GIC
// interface (2 or 3) the trampoline prepares for each MADT GIC version. The
// production boot/uefi/arm64/platform.c is included as it is. Only its MADT
// walker is called, so none of its firmware or system register code runs.
// Built as a freestanding AArch64 program and run under qemu-aarch64.
#include "../../boot/uefi/arm64/platform.c"

// Linux AArch64 system call numbers used by this freestanding program.
#define SYSCALL_WRITE   64
#define SYSCALL_EXIT    93
#define STANDARD_OUTPUT 1

// MADT layout: a 44 byte table header, then entries of type, length, data.
#define MADT_HEADER_SIZE    44
#define MADT_TYPE_GICC      11
#define MADT_TYPE_GICD      12
#define MADT_GICC_LENGTH    80
#define MADT_GICD_VERSION   20

static UINT8 g_madt[512];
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

static void
__AppendEntry(
    UINT8 type,
    UINT8 length,
    UINT8 version)
{
    UINT8* entry = g_madt + g_madtSize;

    memset(entry, 0, length);
    entry[0] = type;
    entry[1] = length;
    if (type == MADT_TYPE_GICD && length > MADT_GICD_VERSION) {
        entry[MADT_GICD_VERSION] = version;
    }
    g_madtSize += length;
}

// Builds a MADT with one CPU entry and one distributor entry, then runs the
// loader's walker on it. Returns its status, and leaves the chosen interface
// in gArm64GicVersion.
static EFI_STATUS
__Discover(
    UINT8 version,
    UINT8 distributorLength,
    UINT8 distributors)
{
    UINT8 i;

    memset(g_madt, 0, sizeof(g_madt));
    g_madtSize = MADT_HEADER_SIZE;
    __AppendEntry(MADT_TYPE_GICC, MADT_GICC_LENGTH, 0);
    for (i = 0; i < distributors; i++) {
        __AppendEntry(MADT_TYPE_GICD, distributorLength, version);
    }
    gArm64GicVersion = 0;
    return __DiscoverGic((UINT64)(UINTN)g_madt, g_madtSize);
}

void
_start(void)
{
    static const char message[] = "UEFI loader MADT GIC versions: PASS\n";

    // GICv2 keeps the MMIO interface. GICv3 and GICv4 both get the ICC
    // system registers, so the trampoline sees 3 for both. The distributor
    // entry may be longer than its 24 byte structure.
    CHECK(__Discover(2, 24, 1) == EFI_SUCCESS && gArm64GicVersion == 2);
    CHECK(__Discover(3, 24, 1) == EFI_SUCCESS && gArm64GicVersion == 3);
    CHECK(__Discover(4, 24, 1) == EFI_SUCCESS && gArm64GicVersion == 3);
    CHECK(__Discover(4, 25, 1) == EFI_SUCCESS && gArm64GicVersion == 3);

    // Unknown versions, a short entry and a second distributor are refused.
    CHECK(__Discover(0, 24, 1) == EFI_UNSUPPORTED);
    CHECK(__Discover(1, 24, 1) == EFI_UNSUPPORTED);
    CHECK(__Discover(5, 24, 1) == EFI_UNSUPPORTED);
    CHECK(__Discover(4, 23, 1) == EFI_UNSUPPORTED);
    CHECK(__Discover(4, 24, 2) == EFI_UNSUPPORTED);

    __Syscall(SYSCALL_WRITE, STANDARD_OUTPUT, (long)message, sizeof(message) - 1);
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
