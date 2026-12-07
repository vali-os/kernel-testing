// Check where the ARM64 UEFI loader asks firmware for memory the kernel must
// reach: LibraryAllocateKernelPages and LibraryAllocateKernelData must use
// AllocateMaxAddress with ARM64_BOOT_IDENTITY_LIMIT - 1, and
// LibraryFreeKernelPages must free the same pages. The production
// boot/uefi/arm64/library.c is included as it is, with a fake boot services
// table. Built as a freestanding AArch64 program and run under qemu-aarch64.
#include "../../boot/uefi/arm64/library.c"

// Linux AArch64 system call numbers used by this freestanding program.
#define SYSCALL_WRITE   64
#define SYSCALL_EXIT    93
#define STANDARD_OUTPUT 1

EFI_HANDLE         gImageHandle;
EFI_SYSTEM_TABLE*  gST;
EFI_BOOT_SERVICES* gBS;

static EFI_BOOT_SERVICES    g_services;
static EFI_ALLOCATE_TYPE    g_allocateType;
static EFI_MEMORY_TYPE      g_memoryType;
static UINTN                g_pages;
static EFI_PHYSICAL_ADDRESS g_maxAddress;
static EFI_PHYSICAL_ADDRESS g_freedBase;
static UINTN                g_freedPages;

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

// Referenced by LibraryCleanup, which this test does not call.
BOOLEAN
Arm64Identity(
    IN UINT64 Base,
    IN UINT64 Length)
{
    (void)Base;
    (void)Length;
    return FALSE;
}

void
ConsoleDisable(void)
{
}

VOID
EFIAPI
CpuDeadLoop(VOID)
{
    for (;;) { }
}

// Records the request and hands out the highest page the request allows.
static EFI_STATUS EFIAPI
__AllocatePages(
    IN     EFI_ALLOCATE_TYPE     Type,
    IN     EFI_MEMORY_TYPE       MemoryType,
    IN     UINTN                 Pages,
    IN OUT EFI_PHYSICAL_ADDRESS* Memory)
{
    g_allocateType = Type;
    g_memoryType = MemoryType;
    g_pages = Pages;
    g_maxAddress = *Memory;
    *Memory = ((*Memory + 1) - Pages * EFI_PAGE_SIZE);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI
__FreePages(
    IN EFI_PHYSICAL_ADDRESS Memory,
    IN UINTN                Pages)
{
    g_freedBase = Memory;
    g_freedPages = Pages;
    return EFI_SUCCESS;
}

void
_start(void)
{
    static const char message[] = "UEFI loader kernel memory allocation: PASS\n";
    VOID*             memory = NULL;

    g_services.AllocatePages = __AllocatePages;
    g_services.FreePages = __FreePages;
    gBS = &g_services;

    // Pages: below the limit, as loader data, rounded up to whole pages.
    CHECK(LibraryAllocateKernelPages(0x2001, &memory) == EFI_SUCCESS);
    CHECK(g_allocateType == AllocateMaxAddress && g_memoryType == EfiLoaderData);
    CHECK(g_maxAddress == ARM64_BOOT_IDENTITY_LIMIT - 1 && g_pages == 3);
    CHECK((UINT64)(UINTN)memory + 3 * EFI_PAGE_SIZE == ARM64_BOOT_IDENTITY_LIMIT);
    CHECK(LibraryFreeKernelPages(memory, 0x2001) == EFI_SUCCESS);
    CHECK(g_freedBase == (UINT64)(UINTN)memory && g_freedPages == 3);

    // Small objects such as the VBoot descriptor take the same path.
    g_allocateType = AllocateAnyPages;
    CHECK(LibraryAllocateKernelData(64, &memory) == EFI_SUCCESS);
    CHECK(g_allocateType == AllocateMaxAddress && g_maxAddress == ARM64_BOOT_IDENTITY_LIMIT - 1);
    CHECK(g_pages == 1);

    // A zero size is refused before firmware is asked.
    g_pages = 99;
    CHECK(LibraryAllocateKernelPages(0, &memory) == EFI_INVALID_PARAMETER && g_pages == 99);

    // The loader's own limit is the kernel's: 64 TiB, the start of user space.
    CHECK(ARM64_KERNEL_LIMIT == ARM64_BOOT_IDENTITY_LIMIT);
    CHECK(ARM64_KERNEL_LIMIT == 0x400000000000ULL);

    __Syscall(SYSCALL_WRITE, STANDARD_OUTPUT, (long)message, sizeof(message) - 1);
    __Syscall(SYSCALL_EXIT, 0, 0, 0);
    __builtin_unreachable();
}
