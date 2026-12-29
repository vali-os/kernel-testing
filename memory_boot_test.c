/** Exercise boot metadata sizing and contiguous allocation with the real stack. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#define PRIuIN "zu"
#define DEBUG(...) LogAppendMessage(OSSYSLOGLEVEL_DEBUG, __VA_ARGS__)
#include "../kernel/memory/memory.c"

#define PAGE 0x1000

static SystemMachine_t g_machine;
static uintptr_t g_virtualResult;
static int g_virtualFrees;
static size_t g_globalMetadataSize;
static PlatformDevicePool_t g_selectedPool;
static oserr_t g_poolStatus;
static size_t g_kmallocLimit = SIZE_MAX;
static size_t g_kmallocLastSize;
static int g_kmallocLive;
static oserr_t g_mapStatus = OS_EOK;
static int g_mapCalls;
static int g_unmapCalls;
static vaddr_t g_mappedAddress;
static size_t g_mappedLength;
static unsigned int g_mappedFlags;
static unsigned int g_mappedPlacement;
static vaddr_t g_unmappedAddress;
static size_t g_unmappedLength;
static oserr_t g_registerStatus = OS_EOK;
static int g_registerCalls;
static paddr_t g_registeredBase;
static size_t g_registeredLength;
static bool g_registeredCached;
static void* g_registeredStorage;
static size_t g_registeredStorageSize;

void*
kmalloc(
    _In_ size_t size)
{
    void* pointer;

    g_kmallocLastSize = size;
    if (size > g_kmallocLimit) {
        return NULL;
    }
    pointer = malloc(size);
    if (pointer != NULL) {
        g_kmallocLive++;
    }
    return pointer;
}

void
kfree(
    _In_ void* object)
{
    if (object != NULL) {
        g_kmallocLive--;
        free(object);
    }
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                memorySpace,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    void* backing;

    assert(memorySpace == &g_machine.SystemSpace);
    assert(options != NULL && options->Pages != NULL && mappingOut != NULL);
    g_mapCalls++;
    g_mappedLength = options->Length;
    g_mappedFlags = options->Flags;
    g_mappedPlacement = options->PlacementFlags;
    if (g_mapStatus != OS_EOK) {
        return g_mapStatus;
    }
    backing = calloc(1, options->Length);
    assert(backing != NULL);
    g_mappedAddress = (vaddr_t)(uintptr_t)backing;
    *mappingOut = g_mappedAddress;
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(
    _In_ MemorySpace_t* memorySpace,
    _In_ vaddr_t        address,
    _In_ size_t         size)
{
    assert(memorySpace == &g_machine.SystemSpace);
    g_unmapCalls++;
    g_unmappedAddress = address;
    g_unmappedLength = size;
    free((void*)(uintptr_t)address);
    return OS_EOK;
}

oserr_t
SystemMemoryInitializeDeviceRegion(
    _In_ SystemMemory_t* systemMemory,
    _In_ paddr_t         base,
    _In_ size_t          length,
    _In_ bool            cached,
    _In_ void*           storage,
    _In_ size_t          storageSize)
{
    assert(systemMemory == &g_machine.PhysicalMemory);
    g_registerCalls++;
    g_registeredBase = base;
    g_registeredLength = length;
    g_registeredCached = cached;
    g_registeredStorage = storage;
    g_registeredStorageSize = storageSize;
    return g_registerStatus;
}

oserr_t
ArchMmuGetDevicePool(
    _Out_ PlatformDevicePool_t* poolOut)
{
    if (g_poolStatus != OS_EOK) {
        return g_poolStatus;
    }
    *poolOut = g_selectedPool;
    return OS_EOK;
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char* format,
    ...)
{
    (void)level;
    (void)format;
}

void
SpinlockConstruct(
    _In_ Spinlock_t* lock)
{
    memset(lock, 0, sizeof(*lock));
}

uintptr_t
StaticMemoryPoolAllocate(
    _In_ StaticMemoryPool_t* pool,
    _In_ size_t length)
{
    (void)pool;
    (void)length;
    return g_virtualResult;
}

void
StaticMemoryPoolFree(
    _In_ StaticMemoryPool_t* pool,
    _In_ uintptr_t address)
{
    (void)pool;
    assert(address == g_virtualResult);
    g_virtualFrees++;
}

size_t
StaticMemoryPoolCalculateSize(
    _In_ size_t length,
    _In_ size_t chunkSize)
{
    (void)length;
    (void)chunkSize;
    return g_globalMetadataSize;
}

static void
__TestMetadataAndSeeding(void)
{
    struct VBootMemoryEntry entries[] = {
        { VBootMemoryType_Available, 0, 0, 0x1000000, 0 },
        // Firmware RAM is mapped but must never enter the free-page stack.
        { VBootMemoryType_Firmware, 0x1000000, 0, 0x1000000, 0 },
        { VBootMemoryType_Available, 0x2000000, 0, 3 * PAGE, 0 },
        { VBootMemoryType_Available, 0x3000000, 0, PAGE, 0 }
    };
    struct VBoot boot = { 0 };
    struct MemoryBootContext context = { 0 };
    PlatformMemoryConfiguration_t configuration = { 0 };
    SystemMemoryAllocator_t* allocator = &g_machine.PhysicalMemory.Allocator;
    uintptr_t pages[3];
    size_t total;
    size_t expected;
    void* storage;
    int count;

    memset(&g_machine, 0, sizeof(g_machine));
    g_machine.MemoryGranularity = PAGE;
    boot.Memory.NumberOfEntries = 4;
    boot.Memory.Entries = (uint64_t)(uintptr_t)entries;
    configuration.PageSize = PAGE;
    configuration.MemoryMaskCount = 3;
    configuration.MemoryMasks[0] = 0x7fffff;
    configuration.MemoryMasks[1] = 0x3ffffff;
    configuration.MemoryMasks[2] = UINTPTR_MAX;
    assert(__SizeAllocatorStorage(&context, &boot, &configuration) == OS_EOK);
    expected = MemoryStackCalculateSize(0x800000 / PAGE);
    assert(context.AllocatorStorageSize[0] == expected);
    expected += MemoryStackCalculateSize(3) + MemoryStackCalculateSize(1);
    expected = DIVUP(expected, PAGE) * PAGE;
    assert(context.AllocatorStorageSize[1] == expected);
    assert(context.AllocatorStorageSize[2] == PAGE);
    total = context.AllocatorStorageSize[0] + context.AllocatorStorageSize[1] + PAGE;
    storage = calloc(1, total);
    assert(storage != NULL);
    context.BootMemoryEnabled = 1;
    context.BootMemoryAddress = (uintptr_t)storage;
    assert(__InitializePhysicalMemory(&context, allocator, &configuration) == OS_EOK);
    assert(context.BootMemoryAddress == (uintptr_t)storage + total);
    for (int i = 0; i < 3; i++) {
        assert(context.IdentityMappings[i].Length == context.AllocatorStorageSize[i]);
        assert(allocator->Region[i].Stack.data_size == context.AllocatorStorageSize[i]);
    }

    // Use a physical boot arena and reserved device span within the same map.
    context.BootMemoryStart = 0;
    context.BootMemoryAddress = 3 * PAGE;
    g_selectedPool = (PlatformDevicePool_t) { .Base = 0x600000, .Length = 0x200000, .Cached = false };
    g_poolStatus = OS_EOK;
    __FindDevicePool(&context);
    assert(context.DevicePoolBase == g_selectedPool.Base);
    assert(context.DevicePoolLength == g_selectedPool.Length);
    assert(context.DevicePoolCached == g_selectedPool.Cached);
    assert(__FillPhysicalMemory(&context, &boot, allocator, PAGE) == OS_EOK);
    assert(MemoryStackFreeBlockCount(&allocator->Region[0].Stack) == 1533);
    assert(MemoryStackFreeBlockCount(&allocator->Region[1].Stack) == 2052);
    assert(MemoryStackFreeBlockCount(&allocator->Region[2].Stack) == 0);
    assert(g_machine.NumberOfFreeMemoryBlocks == 3585);
    count = 3;
    assert(MemoryStackPop(&allocator->Region[0].Stack, &count, pages) == OS_EOK);
    for (int i = 0; i < count; i++) {
        assert(pages[i] >= 3 * PAGE && pages[i] < context.DevicePoolBase);
    }

    // Inclusive upper-mask arithmetic must also handle base zero.
    allocator->Region[2].Stack.index = 0;
    allocator->MaskCount = 1;
    allocator->Masks[0] = UINTPTR_MAX;
    allocator->Region[0].Stack.index = 0;
    assert(__FillRange(allocator, 0, PAGE, PAGE) == OS_EOK);
    count = 1;
    assert(MemoryStackPop(&allocator->Region[0].Stack, &count, pages) == OS_EOK);
    assert(pages[0] == 0);
    free(storage);

    g_poolStatus = OS_ENOENT;
    __FindDevicePool(&context);
    assert(context.DevicePoolLength == 0);

    entries[0].PhysicalBase = UINT64_MAX - PAGE;
    entries[0].Length = 2 * PAGE;
    assert(__SizeAllocatorStorage(&context, &boot, &configuration) == OS_EINVALPARAMS);
}

static void
__TestIdentityReservation(void)
{
    struct VBootMemoryEntry entries[] = {
        { VBootMemoryType_Available, 0x100000, 0, 8 * PAGE, 0 },
        { VBootMemoryType_Available, 0x200000, 0, 16 * PAGE, 0 }
    };
    struct VBoot boot = { 0 };
    struct MemoryBootContext context = { 0 };
    PlatformMemoryConfiguration_t configuration = { 0 };

    boot.Memory.NumberOfEntries = 2;
    boot.Memory.Entries = (uint64_t)(uintptr_t)entries;
    configuration.PageSize = PAGE;
    configuration.MemoryMaskCount = 1;
    context.AllocatorStorageSize[0] = 6 * PAGE;
    g_globalMetadataSize = 1;
    // Six metadata pages, two mapping pages, and one rounded GA page.
    assert(__InitializeIdentityMemory(&context, &boot, &configuration) == OS_EOK);
    assert(context.BootMemoryStart == 0x200000);
    context.DevicePoolBase = 0x200000;
    context.DevicePoolLength = PAGE;
    assert(__InitializeIdentityMemory(&context, &boot, &configuration) == OS_EOOM);
    context.AllocatorStorageSize[0] = SIZE_MAX;
    assert(__InitializeIdentityMemory(&context, &boot, &configuration) == OS_EOOM);
    context.AllocatorStorageSize[0] = PAGE;
    g_globalMetadataSize = SIZE_MAX;
    assert(__InitializeIdentityMemory(&context, &boot, &configuration) == OS_EOOM);
}

// Available RAM below FirstAllocatableAddress (page 0 on x86) is neither used
// for boot memory nor given to the page allocator. An entry that lies wholly
// below it is skipped, and one that starts below it is used from it on.
static void
__TestFirstAllocatableAddress(void)
{
    struct VBootMemoryEntry entries[] = {
        { VBootMemoryType_Available, 0, 0, PAGE, 0 },
        { VBootMemoryType_Available, 0, 0, 0x9F000, 0 },
        { VBootMemoryType_Available, 0x100000, 0, 0x100000, 0 }
    };
    struct VBoot boot = { 0 };
    struct MemoryBootContext context = { 0 };
    PlatformMemoryConfiguration_t configuration = { 0 };
    SystemMemoryAllocator_t* allocator = &g_machine.PhysicalMemory.Allocator;
    uintptr_t pages[512];
    size_t freePages;
    void* storage;
    int count;

    memset(&g_machine, 0, sizeof(g_machine));
    g_machine.MemoryGranularity = PAGE;
    boot.Memory.NumberOfEntries = 3;
    boot.Memory.Entries = (uint64_t)(uintptr_t)entries;
    configuration.PageSize = PAGE;
    configuration.MemoryMaskCount = 1;
    configuration.MemoryMasks[0] = UINTPTR_MAX;
    configuration.FirstAllocatableAddress = PAGE;
    context.FirstAllocatableAddress = PAGE;
    g_poolStatus = OS_ENOENT;
    __FindDevicePool(&context);

    // Boot memory starts at page 1 of the low entry, not at page 0.
    assert(__SizeAllocatorStorage(&context, &boot, &configuration) == OS_EOK);
    g_globalMetadataSize = 1;
    assert(__InitializeIdentityMemory(&context, &boot, &configuration) == OS_EOK);
    assert(context.BootMemoryStart == PAGE);

    // The page stack gets every page but page 0 and the boot memory used.
    storage = calloc(1, context.AllocatorStorageSize[0]);
    assert(storage != NULL);
    context.BootMemoryEnabled = 1;
    context.BootMemoryAddress = (uintptr_t)storage;
    assert(__InitializePhysicalMemory(&context, allocator, &configuration) == OS_EOK);
    context.BootMemoryStart = PAGE;
    context.BootMemoryAddress = 3 * PAGE;
    assert(__FillPhysicalMemory(&context, &boot, allocator, PAGE) == OS_EOK);
    freePages = (0x9F000 - 3 * PAGE) / PAGE + 0x100000 / PAGE;
    assert(MemoryStackFreeBlockCount(&allocator->Region[0].Stack) == freePages);
    count = (int)freePages;
    assert(count <= (int)(sizeof(pages) / sizeof(pages[0])));
    assert(MemoryStackPop(&allocator->Region[0].Stack, &count, pages) == OS_EOK);
    for (int i = 0; i < count; i++) {
        assert(pages[i] >= 3 * PAGE);
    }
    free(storage);

    // Without a first address, page 0 is used as before.
    context.FirstAllocatableAddress = 0;
    context.BootMemoryEnabled = 0;
    assert(__InitializeIdentityMemory(&context, &boot, &configuration) == OS_EOK);
    assert(context.BootMemoryStart == 0);
}

static void
__TestContiguousBootAllocation(void)
{
    SystemMemoryAllocator_t* allocator = &g_machine.PhysicalMemory.Allocator;
    MemoryStack_t* stack = &allocator->Region[0].Stack;
    uintptr_t storage[64];
    PlatformMemoryMapping_t mappings[4] = { 0 };
    paddr_t physical = 0xfeed;
    vaddr_t virtual = 0xfeed;

    memset(&g_machine, 0, sizeof(g_machine));
    g_machine.MemoryGranularity = PAGE;
    allocator->MaskCount = 1;
    assert(MemoryStackConstruct(stack, PAGE, (uintptr_t)storage, sizeof(storage)) == OS_EOK);
    assert(MemoryStackPush(stack, 0x10000, 2) == OS_EOK);
    assert(MemoryStackPush(stack, 0x20000, 2) == OS_EOK);
    g_machine.NumberOfFreeMemoryBlocks = 4;
    assert(MachineAllocateBootMemory(0, 3 * PAGE, NULL, &physical) == OS_EOOM);
    assert(physical == 0xfeed && MemoryStackFreeBlockCount(stack) == 4);
    assert(g_machine.NumberOfFreeMemoryBlocks == 4);
    assert(MachineAllocateBootMemory(0, 0, NULL, &physical) == OS_EINVALPARAMS);
    assert(MachineAllocateBootMemory(0, SIZE_MAX, NULL, &physical) == OS_EINVALPARAMS);
    assert(MachineAllocateBootMemory(0, PAGE, NULL, NULL) == OS_EINVALPARAMS);

    // A fitting run must be returned intact on either virtual allocation or
    // mapping registration failure, including accounting and output values.
    assert(MemoryStackPush(stack, 0x30000, 4) == OS_EOK);
    g_machine.NumberOfFreeMemoryBlocks = 8;
    g_virtualResult = 0;
    assert(MachineAllocateBootMemory(0, 3 * PAGE, &virtual, &physical) == OS_EOOM);
    assert(MemoryStackFreeBlockCount(stack) == 8);
    g_virtualResult = 0x800000;
    g_kernelMappings = mappings;
    g_kernelMappingCapacity = 2;
    g_kernelMappingIndex = 1;
    g_virtualFrees = 0;
    assert(MachineAllocateBootMemory(0, 3 * PAGE, &virtual, &physical) == OS_EOOM);
    assert(g_virtualFrees == 1 && g_kernelMappingIndex == 1);
    assert(physical == 0xfeed && virtual == 0xfeed);
    assert(MemoryStackFreeBlockCount(stack) == 8);
    assert(g_machine.NumberOfFreeMemoryBlocks == 8);

    g_kernelMappingCapacity = 4;
    g_kernelMappingIndex = 0;
    assert(MachineAllocateBootMemory(0, 2 * PAGE + 1, &virtual, &physical) == OS_EOK);
    assert(physical == 0x30000 && virtual == g_virtualResult);
    assert(mappings[0].PhysicalBase == physical && mappings[0].VirtualBase == virtual);
    assert(mappings[0].Length == 2 * PAGE + 1);
    assert(g_machine.NumberOfFreeMemoryBlocks == 5 && MemoryStackFreeBlockCount(stack) == 5);
    assert(MachineAllocateBootMemory(0, 2 * PAGE, NULL, &physical) == OS_EOK);
    assert(physical == 0x10000);
    assert(g_machine.NumberOfFreeMemoryBlocks == 3 && g_kernelMappingIndex == 1);
}

static void
__TestAddressLimitedBootAllocation(void)
{
    SystemMemoryAllocator_t* allocator = &g_machine.PhysicalMemory.Allocator;
    MemoryStack_t*           lowStack = &allocator->Region[0].Stack;
    MemoryStack_t*           highStack = &allocator->Region[1].Stack;
    uintptr_t                lowStorage[64];
    uintptr_t                highStorage[64];
    PlatformMemoryMapping_t mappings[2] = { 0 };
    paddr_t                  physical = 0xfeed;
    vaddr_t                  virtual = 0xfeed;
    const uintptr_t          highBase = (uintptr_t)UINT32_MAX + 1;

    memset(&g_machine, 0, sizeof(g_machine));
    g_machine.MemoryGranularity = PAGE;
    allocator->MaskCount = 2;
    allocator->Masks[0] = UINT32_MAX;
    allocator->Masks[1] = UINTPTR_MAX;
    assert(MemoryStackConstruct(lowStack, PAGE, (uintptr_t)lowStorage, sizeof(lowStorage)) == OS_EOK);
    assert(MemoryStackConstruct(highStack, PAGE, (uintptr_t)highStorage, sizeof(highStorage)) == OS_EOK);
    assert(MemoryStackPush(lowStack, 0x200000, 2) == OS_EOK);
    assert(MemoryStackPush(highStack, highBase, 4) == OS_EOK);
    g_machine.NumberOfFreeMemoryBlocks = 6;

    // A mapping failure must return the constrained extent to its original region.
    g_virtualResult = 0x800000;
    g_kernelMappings = mappings;
    g_kernelMappingCapacity = 2;
    g_kernelMappingIndex = 1;
    g_virtualFrees = 0;
    assert(MachineAllocateBootMemory(UINT32_MAX, 2 * PAGE, &virtual, &physical) == OS_EOOM);
    assert(physical == 0xfeed && virtual == 0xfeed && g_virtualFrees == 1);
    assert(g_machine.NumberOfFreeMemoryBlocks == 6);
    assert(MemoryStackFreeBlockCount(lowStack) == 2);
    assert(MemoryStackFreeBlockCount(highStack) == 4);

    // The boot root fits below 4 GiB even when higher memory is available.
    g_kernelMappingIndex = 0;
    assert(MachineAllocateBootMemory(UINT32_MAX, 2 * PAGE, &virtual, &physical) == OS_EOK);
    assert(physical == 0x200000 && virtual == g_virtualResult);
    assert(mappings[0].PhysicalBase == physical && mappings[0].Length == 2 * PAGE);
    assert(g_machine.NumberOfFreeMemoryBlocks == 4);
    assert(MemoryStackFreeBlockCount(lowStack) == 0);
    assert(MemoryStackFreeBlockCount(highStack) == 4);

    // Exhausted low memory must not fall back to a root the AP cannot load.
    physical = 0xfeed;
    virtual = 0xfeed;
    assert(MachineAllocateBootMemory(UINT32_MAX, PAGE, &virtual, &physical) == OS_EOOM);
    assert(physical == 0xfeed && virtual == 0xfeed);
    assert(g_machine.NumberOfFreeMemoryBlocks == 4 && g_kernelMappingIndex == 1);
    assert(MemoryStackFreeBlockCount(highStack) == 4);

    // Unrestricted allocations still prefer high memory over an available low page.
    assert(MemoryStackPush(lowStack, 0x300000, 1) == OS_EOK);
    g_machine.NumberOfFreeMemoryBlocks++;
    assert(MachineAllocateBootMemory(0, PAGE, NULL, &physical) == OS_EOK);
    assert(physical == highBase);
    assert(g_machine.NumberOfFreeMemoryBlocks == 4);
    assert(MemoryStackFreeBlockCount(lowStack) == 1);
    assert(MemoryStackFreeBlockCount(highStack) == 3);
}

static void
__ResetDevicePoolStubs(void)
{
    g_kmallocLimit = 262144; // Real kernel heap ceiling (size262144_cache).
    g_kmallocLastSize = 0;
    g_kmallocLive = 0;
    g_mapStatus = OS_EOK;
    g_mapCalls = 0;
    g_unmapCalls = 0;
    g_mappedAddress = 0;
    g_mappedLength = 0;
    g_mappedFlags = 0;
    g_mappedPlacement = 0;
    g_unmappedAddress = 0;
    g_unmappedLength = 0;
    g_registerStatus = OS_EOK;
    g_registerCalls = 0;
    g_registeredBase = 0;
    g_registeredLength = 0;
    g_registeredCached = false;
    g_registeredStorage = NULL;
    g_registeredStorageSize = 0;
}

static void
__TestDevicePoolMetadataMapping(void)
{
    struct MemoryBootContext      context = { 0 };
    PlatformMemoryConfiguration_t configuration = { .PageSize = PAGE };
    size_t                        expectedStorage;

    memset(&g_machine, 0, sizeof(g_machine));
    g_machine.MemoryGranularity = PAGE;

    // Zero-length pool succeeds without allocating or mapping anything.
    __ResetDevicePoolStubs();
    assert(__InitializeDevicePool(&context, &configuration) == OS_EOK);
    assert(g_mapCalls == 0 && g_registerCalls == 0 && g_kmallocLive == 0);

    // A 256 MiB pool requires 512 KiB of MemoryStack metadata (> 256 KiB heap
    // slab limit). Mapping metadata directly succeeds with only a 1 KiB page list.
    __ResetDevicePoolStubs();
    context.DevicePoolBase = 0x20000000;
    context.DevicePoolLength = 0x10000000; // 256 MiB
    context.DevicePoolCached = false;
    expectedStorage = MemoryStackCalculateSize(context.DevicePoolLength / PAGE);
    assert(expectedStorage == 524288);
    assert(__InitializeDevicePool(&context, &configuration) == OS_EOK);
    assert(g_kmallocLastSize == (expectedStorage / PAGE) * sizeof(paddr_t));
    assert(g_kmallocLive == 0);
    assert(g_mapCalls == 1 && g_mappedLength == expectedStorage);
    assert(g_mappedFlags == (MAPPING_COMMIT | MAPPING_DOMAIN));
    assert(g_mappedPlacement == MAPPING_VIRTUAL_GLOBAL);
    assert(g_registerCalls == 1);
    assert(g_registeredBase == context.DevicePoolBase);
    assert(g_registeredLength == context.DevicePoolLength);
    assert(!g_registeredCached);
    assert(g_registeredStorage == (void*)(uintptr_t)g_mappedAddress);
    assert(g_registeredStorageSize == expectedStorage);
    free(g_registeredStorage);

    // Non-page-multiple metadata size rounds the mapping up to whole pages
    // while passing the exact storageSize to SystemMemoryInitializeDeviceRegion.
    __ResetDevicePoolStubs();
    context.DevicePoolBase = 0x100000;
    context.DevicePoolLength = 4 * PAGE;
    context.DevicePoolCached = true;
    expectedStorage = MemoryStackCalculateSize(4);
    assert(expectedStorage < PAGE);
    assert(__InitializeDevicePool(&context, &configuration) == OS_EOK);
    assert(g_mappedLength == PAGE);
    assert(g_registeredStorageSize == expectedStorage && g_registeredCached);
    free(g_registeredStorage);

    // kmalloc failure for the temporary page list aborts before mapping.
    __ResetDevicePoolStubs();
    g_kmallocLimit = 0;
    assert(__InitializeDevicePool(&context, &configuration) == OS_EOOM);
    assert(g_mapCalls == 0 && g_registerCalls == 0 && g_kmallocLive == 0);

    // MemorySpaceMap failure frees the page list and skips registration.
    __ResetDevicePoolStubs();
    g_mapStatus = OS_EOOM;
    assert(__InitializeDevicePool(&context, &configuration) == OS_EOOM);
    assert(g_mapCalls == 1 && g_registerCalls == 0 && g_kmallocLive == 0 && g_unmapCalls == 0);

    // Registration failure unmaps the metadata mapping cleanly.
    __ResetDevicePoolStubs();
    g_registerStatus = OS_EBUSY;
    assert(__InitializeDevicePool(&context, &configuration) == OS_EBUSY);
    assert(g_mapCalls == 1 && g_registerCalls == 1 && g_unmapCalls == 1);
    assert(g_unmappedAddress == g_mappedAddress && g_unmappedLength == PAGE);
    assert(g_kmallocLive == 0);
}

int
main(void)
{
    __TestMetadataAndSeeding();
    __TestIdentityReservation();
    __TestFirstAllocatableAddress();
    __TestContiguousBootAllocation();
    __TestAddressLimitedBootAllocation();
    __TestDevicePoolMetadataMapping();
    puts("Memory boot: metadata, exclusions, address limits, contiguous allocation, pool mapping and rollback passed");
    return 0;
}
