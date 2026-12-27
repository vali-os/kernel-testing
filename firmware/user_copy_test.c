#ifndef MEMORY_UTILS_SOURCE
#define MEMORY_UTILS_SOURCE "../../kernel/memory/space/utils.c"
#endif
#include MEMORY_UTILS_SOURCE
#ifndef USER_COPY_SOURCE
#define USER_COPY_SOURCE "../../kernel/memory/space/usercopy.c"
#endif
#include USER_COPY_SOURCE
#include "../../kernel/api/priv.c"
#undef __MODULE
#ifndef SYSTEM_CALL_SOURCE
#define SYSTEM_CALL_SOURCE "../../kernel/api/misc.c"
#endif
#include SYSTEM_CALL_SOURCE
#include <os/mollenos.h>
#include <stdio.h>
#include <stdlib.h>

// Pages of the test buffer. The array is the user heap, and g_attributes is its page table.
#define PAGE_BYTES 4096
#define PAGE_COUNT 8

// What the page table holds for a page that a user copy can read and write.
#define USED_PAGE (MAPPING_USERSPACE | MAPPING_COMMIT)

// Marks a page whose lookup fails with OS_ENOENT, as on x86 without a page table. A
// page with no attributes is what AArch64 reports for the same thing.
#define NO_TABLE 0x80000000U

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); exit(1); } } while (0)

static SystemMachine_t g_machine = { .MemoryGranularity = 4096 };
static struct MSContext g_context;
static MemorySpace_t g_space = { .GroupGlobalHandleID = 1 };
static _Alignas(4096) uint8_t g_bytes[PAGE_COUNT * PAGE_BYTES];
#define USER_BASE ((uintptr_t)g_bytes)
#define USER_END (USER_BASE + sizeof(g_bytes))
#define USER(offset) ((void*)(g_bytes + (offset)))
static unsigned int g_attributes[PAGE_COUNT];
static int g_failAlloc;
static unsigned int g_copyCalls;
static unsigned int g_toUserCalls; // The part of g_copyCalls that wrote to user memory
static unsigned int g_attributeCalls;
static unsigned int g_syncCalls;
static int g_addressOnly;
static int g_userMappings;
static int g_locked;
static int g_lockBusy;
static unsigned int g_logCalls;
static unsigned int g_lockCalls;
static unsigned int g_tryCalls;
static unsigned int g_unlockCalls;
static int g_mustNotSleep; // Set while a caller runs that must not block
static oserr_t g_attributeStatus;
static unsigned int g_codeSyncCalls;
static uintptr_t g_codeSyncAddress;
static size_t g_codeSyncLength;
static uint8_t g_table[] = { 1, 2, 3, 4 };

SystemMachine_t* GetMachine(void) { return &g_machine; }
SystemDomain_t* GetCurrentDomain(void) { return NULL; }
uuid_t ArchGetProcessorCoreId(void) { return 0; }
Thread_t* ThreadCurrentForCore(uuid_t core) { (void)core; return (Thread_t*)1; }
MemorySpace_t* ThreadMemorySpace(Thread_t* thread) { (void)thread; return &g_space; }

void* kmalloc(size_t length)
{
    CHECK(!g_mustNotSleep);
    return g_failAlloc ? NULL : malloc(length);
}

void kfree(void* memory) { free(memory); }

void*
LookupGlobalHandle(
    _In_ uuid_t       globalHandleID,
    _In_ HandleType_t type)
{
    CHECK(globalHandleID == g_space.GroupGlobalHandleID && type == HandleTypeMSContext);
    return &g_context;
}

oserr_t
CapabilityVerify(
    _In_ Capabilities_t capabilities)
{
    CHECK(capabilities == CAPABILITY_FIRMWARE_ACCESS);
    return OS_EOK;
}

void MutexLock(Mutex_t* mutex)
{
    // The lock of the allocation list is refused here too.
    CHECK(mutex == &g_context.UserCopyLock && !g_locked && !g_mustNotSleep);
    g_lockCalls++;
    g_locked = 1;
}

oserr_t MutexTryLock(Mutex_t* mutex)
{
    CHECK(mutex == &g_context.UserCopyLock && !g_locked);
    g_tryCalls++;
    if (g_lockBusy) {
        return OS_EBUSY;
    }
    g_locked = 1;
    return OS_EOK;
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    (void)level;
    (void)format;
    g_logCalls++;
}

void MutexUnlock(Mutex_t* mutex)
{
    CHECK(mutex == &g_context.UserCopyLock && g_locked);
    g_unlockCalls++;
    g_locked = 0;
}

// A copy decides by the page table alone. It must not ask for an allocation record, so
// each of these three calls fails the test.
struct MSAllocation*
MSAllocationAcquire(
    _In_ struct MSContext* context,
    _In_ vaddr_t           address)
{
    CHECK(!"a user copy does not reference an allocation record");
    return NULL;
}

struct MSAllocation*
MSAllocationLookup(
    _In_ struct MSContext* context,
    _In_ vaddr_t           address)
{
    CHECK(!"a user copy does not look up an allocation record");
    return NULL;
}

oserr_t
MSAllocationRelease(
    _In_ struct MSContext*    context,
    _In_ struct MSAllocation* allocation)
{
    CHECK(!"a user copy does not release an allocation record");
    return OS_EUNKNOWN;
}

oserr_t
ArchMmuGetPageAttributes(
        MemorySpace_t* space,
        vaddr_t address,
        int count,
        unsigned int* attributes,
        int* retrieved)
{
    CHECK(space == &g_space && count == 1 && g_locked);
    g_attributeCalls++;
    if (g_attributeStatus != OS_EOK) {
        return g_attributeStatus;
    }
    if (g_addressOnly) {
        *attributes = MAPPING_USERSPACE | MAPPING_COMMIT;
        *retrieved = 1;
        return OS_EOK;
    }
    if (address < USER_BASE || address >= USER_END) {
        *retrieved = 0;
        return OS_ENOENT;
    }
    if (g_attributes[(address - USER_BASE) / PAGE_BYTES] == NO_TABLE) {
        *retrieved = 0;
        return OS_ENOENT;
    }
    *attributes = g_attributes[(address - USER_BASE) / 4096];
    *retrieved = 1;
    return OS_EOK;
}

void
ArchCopyFromUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length)
{
    CHECK(g_locked);
    g_copyCalls++;
    if (!g_addressOnly) {
        memcpy(destination, source, length);
    }
}

void
ArchCopyToUser(
    _Out_ void*       destination,
    _In_  const void* source,
    _In_  size_t      length)
{
    // The kernel has two routines, as each one uses its own access checks.
    g_toUserCalls++;
    ArchCopyFromUser(destination, source, length);
}

// The real AArch64 hook looks up the frame of every page. It must only see
// checked pages, and the lock must keep them mapped until it is done.
void
ArchMmuSyncCode(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    unsigned int required = MAPPING_USERSPACE | MAPPING_COMMIT;
    uintptr_t    page;

    CHECK(g_locked && space == &g_space);
    CHECK(length != 0 && address >= USER_BASE && address < USER_END && length <= USER_END - address);
    for (page = (address - USER_BASE) / 4096; page <= (address + length - 1 - USER_BASE) / 4096; page++) {
        CHECK((g_attributes[page] & required) == required);
        CHECK(!(g_attributes[page] & (MAPPING_DEVICE | MAPPING_TRAPPAGE)));
    }
    g_codeSyncCalls++;
    g_codeSyncAddress = address;
    g_codeSyncLength = length;
}

void
CpuInvalidateMemoryCache(
    _In_ void*  start,
    _In_ size_t length)
{
    CHECK(!"a code sync does not flush translations");
}

oserr_t
MemorySpaceMap(
    _In_  MemorySpace_t*                space,
    _In_  struct MemorySpaceMapOptions* options,
    _Out_ vaddr_t*                      mappingOut)
{
    CHECK(!g_locked && space == &g_space);
    CHECK(options->Flags & MAPPING_USERSPACE);
    *mappingOut = USER_BASE + 4096;
    g_userMappings++;
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT;
    return OS_EOK;
}

oserr_t
MemorySpaceUnmap(
    _In_ MemorySpace_t* space,
    _In_ vaddr_t        address,
    _In_ size_t         length)
{
    CHECK(!g_locked && space == &g_space && address == USER_BASE + 4096);
    CHECK(length == sizeof(g_table));
    g_userMappings--;
    g_attributes[1] = 0;
    return OS_EOK;
}

oserr_t
MSAllocationFindSHM(
    _In_  struct MSContext*     context,
    _In_  vaddr_t               address,
    _In_  size_t                length,
    _In_  bool                  allowFreedPages,
    _Out_ struct MSAllocation** allocationOut)
{
    CHECK(context == &g_context && g_locked && !allowFreedPages);
    CHECK(address >= USER_BASE && length != 0);
    *allocationOut = NULL;
    return OS_EOK;
}

oserr_t
SHMViewValidateMapping(
    _In_ const struct SHMView* view,
    _In_ size_t          offset,
    _In_ size_t          length,
    _In_ unsigned int    flags)
{
    CHECK(0);
    return OS_ENOTSUPPORTED;
}

oserr_t
ArchMmuUpdatePageAttributes(
        MemorySpace_t* space,
        vaddr_t address,
        int count,
        unsigned int* attributes,
        int* updated)
{
    unsigned int previous;

    CHECK(space == &g_space && count == 1 && g_locked);
    CHECK(address >= USER_BASE && address < USER_END && address % 4096 == 0);
    previous = g_attributes[(address - USER_BASE) / 4096];
    g_attributes[(address - USER_BASE) / 4096] = *attributes;
    *attributes = previous;
    *updated = count;
    return OS_EOK;
}

void MSSync(MemorySpace_t* space, uintptr_t address, size_t length)
{
    CHECK(g_locked && space == &g_space && address >= USER_BASE && address < USER_END);
    CHECK(address % 4096 == 0 && length == 4096);
    g_syncCalls++;
}

oserr_t
FirmwareQuery(
        OSFirmwareInfo_t* info)
{
    memset(info, 0, sizeof(*info));
    info->Primary = OSFIRMWARE_DEVICETREE;
    return OS_EOK;
}

oserr_t
FirmwareLocate(
        const OSFirmwareTableKey_t* key,
        const void** data,
        OSFirmwareTable_t* table)
{
    CHECK(key->Source == OSFIRMWARE_DEVICETREE);
    memset(table, 0, sizeof(*table));
    table->Length = sizeof(g_table);
    *data = g_table;
    return OS_EOK;
}

static void
__TestCopies(void)
{
    uint8_t      copy[32] = { 7 };
    unsigned int calls;
    size_t       length;

    CHECK(MemorySpaceCopyToUser(USER(4095), copy, sizeof(copy)) == OS_EOK);
    CHECK(g_bytes[4095] == 7);
    memset(copy, 0, sizeof(copy));
    CHECK(MemorySpaceCopyFromUser(copy, USER(4095), sizeof(copy)) == OS_EOK && copy[0] == 7);
    CHECK(MemorySpaceCopyToUser((void*)UINTPTR_MAX, copy, sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyToUser(copy, copy, sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyFromUser(copy, NULL, sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyToUser(NULL, copy, sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyToUser(USER(0), NULL, sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyFromUser(NULL, USER(0), sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyFromUser(copy, USER(0), 0) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyToUser(USER(0), copy, 0) == OS_EINVALPARAMS);
    g_attributeStatus = OS_EUNKNOWN;
    CHECK(MemorySpaceCopyToUser(USER(0), copy, sizeof(copy)) == OS_EUNKNOWN);
    g_attributeStatus = OS_ENOENT;
    CHECK(MemorySpaceCopyFromUser(copy, USER(0), sizeof(copy)) == OS_EINVALPARAMS);
    g_attributeStatus = OS_EOK;
    CHECK(MemorySpaceCopyToUser(USER(sizeof(g_bytes) - 1), copy, sizeof(copy)) == OS_EINVALPARAMS);

    // The second page is rejected before the valid first byte is changed.
    calls = g_copyCalls;
    g_bytes[4095] = 0x55;
    g_attributes[1] |= MAPPING_READONLY;
    CHECK(MemorySpaceCopyToUser(USER(4095), copy, sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(g_bytes[4095] == 0x55 && g_copyCalls == calls);
    CHECK(MemorySpaceCopyFromUser(copy, USER(4095), sizeof(copy)) == OS_EOK);
    g_attributes[1] = 0;
    CHECK(MemorySpaceCopyFromUser(copy, USER(4095), sizeof(copy)) == OS_EINVALPARAMS);
    g_attributes[1] = MAPPING_USERSPACE;
    CHECK(MemorySpaceCopyFromUser(copy, USER(4095), sizeof(copy)) == OS_EINVALPARAMS);
    g_attributes[1] = MAPPING_COMMIT;
    CHECK(MemorySpaceCopyFromUser(copy, USER(4095), sizeof(copy)) == OS_EINVALPARAMS);
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_TRAPPAGE;
    CHECK(MemorySpaceCopyFromUser(copy, USER(4095), sizeof(copy)) == OS_EINVALPARAMS);
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_DEVICE;
    CHECK(MemorySpaceCopyFromUser(copy, USER(4095), sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyToUser(USER(4095), copy, sizeof(copy)) == OS_EINVALPARAMS);
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE;
    CHECK(MemorySpaceCopyFromUser(copy, USER(4095), sizeof(copy)) == OS_EOK);
    CHECK(MemorySpaceCopyToUser(USER(4095), copy, sizeof(copy)) == OS_EOK);
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT;

    // Small and unaligned copies must work even when the heap cannot allocate.
    g_failAlloc = 1;
    for (length = 1; length <= sizeof(copy); length++) {
        CHECK(MemorySpaceCopyToUser(USER(4095), copy, length) == OS_EOK);
        CHECK(MemorySpaceCopyFromUser(copy, USER(4095), length) == OS_EOK);
    }
    g_failAlloc = 0;
    CHECK(!g_locked && g_syncCalls == 0);
}

static void
__ResetWork(void)
{
    g_lockCalls = 0;
    g_tryCalls = 0;
    g_unlockCalls = 0;
    g_attributeCalls = 0;
    g_copyCalls = 0;
    g_toUserCalls = 0;
}

// Checks the work of one copy: the lock is taken and given back once, and each page of
// the range is looked up once. The stand-ins refuse a call into the allocation records.
// The bytes go through the arch routine for the direction of the copy.
static void
__ExpectWork(
    _In_ size_t       offset,
    _In_ size_t       length,
    _In_ unsigned int lockCalls,
    _In_ unsigned int tryCalls,
    _In_ unsigned int toUserCalls)
{
    CHECK(g_lockCalls == lockCalls && g_tryCalls == tryCalls && g_unlockCalls == 1);
    CHECK(g_attributeCalls == (offset + length - 1) / PAGE_BYTES - offset / PAGE_BYTES + 1);
    CHECK(g_copyCalls == 1 && g_toUserCalls == toUserCalls && !g_locked);
}

static uint8_t g_kernelBytes[PAGE_COUNT * PAGE_BYTES];

static void
__FillKernelBytes(
    _In_ uint8_t seed)
{
    for (size_t i = 0; i < sizeof(g_kernelBytes); i++) {
        g_kernelBytes[i] = (uint8_t)(i * 7 + i / PAGE_BYTES + seed);
    }
}

// Checks that the range of the user buffer holds what was copied and that every byte
// around it still has the value 0xEE.
static void
__ExpectUserBytes(
    _In_ size_t offset,
    _In_ size_t length)
{
    for (size_t i = 0; i < sizeof(g_bytes); i++) {
        if (i >= offset && i < offset + length) {
            CHECK(g_bytes[i] == g_kernelBytes[i - offset]);
        } else {
            CHECK(g_bytes[i] == 0xEE);
        }
    }
}

// Copies a range to the user buffer, with and without waiting, and back again.
static void
__ExpectCopied(
    _In_ size_t offset,
    _In_ size_t length)
{
    static uint8_t copy[sizeof(g_kernelBytes)];

    memset(g_bytes, 0xEE, sizeof(g_bytes));
    __FillKernelBytes(1);
    __ResetWork();
    CHECK(MemorySpaceCopyToUser(USER(offset), g_kernelBytes, length) == OS_EOK);
    __ExpectWork(offset, length, 1, 0, 1);
    __ExpectUserBytes(offset, length);

    memset(g_bytes, 0xEE, sizeof(g_bytes));
    __FillKernelBytes(2);
    __ResetWork();
    g_mustNotSleep = 1;
    CHECK(MemorySpaceTryCopyToUser(USER(offset), g_kernelBytes, length) == OS_EOK);
    g_mustNotSleep = 0;
    __ExpectWork(offset, length, 0, 1, 1);
    __ExpectUserBytes(offset, length);

    memset(copy, 0, sizeof(copy));
    __ResetWork();
    CHECK(MemorySpaceCopyFromUser(copy, USER(offset), length) == OS_EOK);
    __ExpectWork(offset, length, 1, 0, 0);
    CHECK(memcmp(copy, g_kernelBytes, length) == 0);
    for (size_t i = length; i < sizeof(copy); i++) {
        CHECK(copy[i] == 0);
    }
}

// Expects both copies to user memory to refuse a range before they write a byte.
static void
__ExpectRefusedWrite(
    _In_ size_t offset,
    _In_ size_t length)
{
    memset(g_bytes, 0xEE, sizeof(g_bytes));
    __ResetWork();
    CHECK(MemorySpaceCopyToUser(USER(offset), g_kernelBytes, length) == OS_EINVALPARAMS);
    CHECK(g_copyCalls == 0 && !g_locked && g_lockCalls == 1 && g_unlockCalls == 1);

    __ResetWork();
    g_mustNotSleep = 1;
    CHECK(MemorySpaceTryCopyToUser(USER(offset), g_kernelBytes, length) == OS_EINVALPARAMS);
    g_mustNotSleep = 0;
    CHECK(g_copyCalls == 0 && !g_locked && g_tryCalls == 1 && g_unlockCalls == 1);
    __ExpectUserBytes(0, 0);
}

static void
__ExpectRefusedRead(
    _In_ size_t offset,
    _In_ size_t length)
{
    uint8_t copy[PAGE_COUNT * PAGE_BYTES];

    memset(copy, 0x33, sizeof(copy));
    __ResetWork();
    CHECK(MemorySpaceCopyFromUser(copy, USER(offset), length) == OS_EINVALPARAMS);
    CHECK(g_copyCalls == 0 && !g_locked && g_lockCalls == 1 && g_unlockCalls == 1);
    for (size_t i = 0; i < sizeof(copy); i++) {
        CHECK(copy[i] == 0x33);
    }
}

// Three mappings lie next to each other: pages 0 and 1, pages 2 to 4, and pages 5 and 6.
// Page 7 is not mapped. The mappings differ in attributes that do not matter to a copy.
static void
__SetNeighbours(void)
{
    static const unsigned int pages[PAGE_COUNT] = {
        USED_PAGE, USED_PAGE,
        USED_PAGE | MAPPING_NOCACHE, USED_PAGE | MAPPING_NOCACHE, USED_PAGE | MAPPING_NOCACHE,
        USED_PAGE | MAPPING_PERSISTENT, USED_PAGE | MAPPING_PERSISTENT,
        0
    };
    memcpy(g_attributes, pages, sizeof(g_attributes));
}

static void
__TestNeighbours(void)
{
    static const struct {
        size_t Offset;
        size_t Length;
    } ranges[] = {
        { 100, 16 },                                  // Inside one page
        { PAGE_BYTES - 1, 1 },                        // The last byte of a page
        { 0, PAGE_BYTES },                            // One whole page
        { PAGE_BYTES - 1, 2 },                        // Two pages of one mapping
        { 0, 2 * PAGE_BYTES },                        // One whole mapping
        { 2 * PAGE_BYTES - 1, 2 },                    // The border of two mappings
        { 2 * PAGE_BYTES - 40, 56 },                  // A small structure across the border
        { PAGE_BYTES + 5, 3 * PAGE_BYTES },           // Two mappings
        { 2 * PAGE_BYTES - 3, 3 * PAGE_BYTES + 6 },   // Three mappings, all of the middle one
        { 0, 7 * PAGE_BYTES }                         // Every mapped page
    };

    __SetNeighbours();
    for (size_t i = 0; i < sizeof(ranges) / sizeof(ranges[0]); i++) {
        __ExpectCopied(ranges[i].Offset, ranges[i].Length);
    }

    // The code sync checks its range in the same way.
    __ResetWork();
    CHECK(MemorySpaceSyncUserCode(USER(PAGE_BYTES + 5), 5 * PAGE_BYTES) == OS_EOK);
    CHECK(g_codeSyncAddress == USER_BASE + PAGE_BYTES + 5 && g_codeSyncLength == 5 * PAGE_BYTES);
    CHECK(g_lockCalls == 1 && g_unlockCalls == 1 && g_attributeCalls == 6 && !g_locked);
}

static void
__TestRefusedPages(void)
{
    static const unsigned int refused[] = {
        0,                             // A hole
        NO_TABLE,                      // A hole without a page table
        MAPPING_USERSPACE,             // Reserved, never touched
        MAPPING_COMMIT,                // Kernel page
        USED_PAGE | MAPPING_TRAPPAGE,  // Trap page
        USED_PAGE | MAPPING_DEVICE     // Device registers
    };
    static const size_t positions[] = { 1, 2, 3, 4, 5 };
    const size_t        offset = PAGE_BYTES + 9;
    const size_t        length = 4 * PAGE_BYTES;

    // The range covers pages 1 to 5, so this puts the bad page first, in the middle and
    // last, and on both sides of a border between two mappings.
    for (size_t i = 0; i < sizeof(positions) / sizeof(positions[0]); i++) {
        for (size_t j = 0; j < sizeof(refused) / sizeof(refused[0]); j++) {
            __SetNeighbours();
            g_attributes[positions[i]] = refused[j];
            __ExpectRefusedWrite(offset, length);
            __ExpectRefusedRead(offset, length);
        }

        // A read-only page can be the source of a copy and never its target.
        __SetNeighbours();
        g_attributes[positions[i]] |= MAPPING_READONLY;
        __ExpectRefusedWrite(offset, length);
        __ResetWork();
        CHECK(MemorySpaceCopyFromUser(g_kernelBytes, USER(offset), length) == OS_EOK);
        __ExpectWork(offset, length, 1, 0, 0);
    }

    // A bad page next to the range does not matter.
    __SetNeighbours();
    g_attributes[0] = 0;
    g_attributes[6] = 0;
    __ExpectCopied(offset, length);
    g_attributes[0] = USED_PAGE;
    g_attributes[1] = USED_PAGE;
    g_attributes[2] = 0;
}

static void
__TestTryCopy(void)
{
    uint8_t      copy[16] = { 9 };
    unsigned int calls;

    // A busy mapping lock is reported instead of waited on, and nothing is copied.
    g_bytes[100] = 0x11;
    g_lockBusy = 1;
    g_mustNotSleep = 1;
    __ResetWork();
    calls = g_copyCalls;
    CHECK(MemorySpaceTryCopyToUser(USER(100), copy, sizeof(copy)) == OS_EBUSY);
    CHECK(g_bytes[100] == 0x11 && g_copyCalls == calls && !g_locked);
    CHECK(g_tryCalls == 1 && g_lockCalls == 0 && g_unlockCalls == 0 && g_attributeCalls == 0);
    g_mustNotSleep = 0;
    g_lockBusy = 0;

    // Without contention it behaves like the blocking copy.
    CHECK(MemorySpaceTryCopyToUser(USER(100), copy, sizeof(copy)) == OS_EOK);
    CHECK(g_bytes[100] == 9 && !g_locked);
    CHECK(MemorySpaceTryCopyToUser((void*)UINTPTR_MAX, copy, sizeof(copy)) == OS_EINVALPARAMS);
    CHECK(MemorySpaceTryCopyToUser(copy, copy, sizeof(copy)) == OS_EINVALPARAMS);
    g_attributes[0] |= MAPPING_READONLY;
    CHECK(MemorySpaceTryCopyToUser(USER(100), copy, sizeof(copy)) == OS_EINVALPARAMS);
    g_attributes[0] &= ~MAPPING_READONLY;
    CHECK(!g_locked);
}

static void
__TestProtection(void)
{
    unsigned int previous = 0;
    unsigned int calls;
    unsigned int syncs = g_syncCalls;

    // Only read-only and executable change. Commit state, cache policy and
    // persistent backing stay on the page.
    g_attributes[0] = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT;
    g_attributes[1] = MAPPING_USERSPACE;
    CHECK(MemorySpaceChangeProtection(&g_space, USER_BASE + 10, 4096,
        MAPPING_READONLY | MAPPING_EXECUTABLE | MAPPING_COMMIT | MAPPING_DEVICE, &previous) == OS_EOK);
    CHECK(previous == (MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT));
    CHECK(g_attributes[0] == (MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT |
                              MAPPING_READONLY | MAPPING_EXECUTABLE));
    CHECK(g_attributes[1] == (MAPPING_USERSPACE | MAPPING_READONLY | MAPPING_EXECUTABLE));
    CHECK(g_syncCalls == syncs + 2);

    // Clearing both makes the pages writable and not executable again.
    CHECK(MemorySpaceChangeProtection(&g_space, USER_BASE, 8192, 0, &previous) == OS_EOK);
    CHECK(g_attributes[0] == (MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT));
    CHECK(g_attributes[1] == MAPPING_USERSPACE);

    // A kernel page anywhere in the range rejects the whole change before any
    // page is updated.
    g_attributes[1] = MAPPING_COMMIT;
    calls = g_logCalls;
    CHECK(MemorySpaceChangeProtection(&g_space, USER_BASE, 8192, MAPPING_READONLY, &previous) == OS_EINVALPARAMS);
    CHECK(g_attributes[0] == (MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_NOCACHE | MAPPING_PERSISTENT));
    CHECK(g_logCalls == calls + 1);

    // Missing pages are rejected the same way.
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT;
    g_attributeStatus = OS_ENOENT;
    CHECK(MemorySpaceChangeProtection(&g_space, USER_BASE, 4096, MAPPING_READONLY, &previous) == OS_EINVALPARAMS);
    g_attributeStatus = OS_EOK;

    // Device registers can never become executable.
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_DEVICE | MAPPING_NOCACHE;
    CHECK(MemorySpaceChangeProtection(&g_space, USER_BASE + 4096, 4096, MAPPING_EXECUTABLE, &previous) == OS_EINVALPARAMS);
    CHECK(MemorySpaceChangeProtection(&g_space, USER_BASE + 4096, 4096, MAPPING_READONLY, &previous) == OS_EOK);
    CHECK(g_attributes[1] == (MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_DEVICE | MAPPING_NOCACHE | MAPPING_READONLY));

    // Bad parameters and ranges that wrap around are rejected.
    CHECK(MemorySpaceChangeProtection(&g_space, USER_BASE, 0, 0, &previous) == OS_EINVALPARAMS);
    CHECK(MemorySpaceChangeProtection(&g_space, USER_BASE, 4096, 0, NULL) == OS_EINVALPARAMS);
    CHECK(MemorySpaceChangeProtection(NULL, USER_BASE, 4096, 0, &previous) == OS_EINVALPARAMS);
    CHECK(MemorySpaceChangeProtection(&g_space, UINTPTR_MAX - 10, 4096, 0, &previous) == OS_EINVALPARAMS);

    g_attributes[0] = MAPPING_USERSPACE | MAPPING_COMMIT;
    g_attributes[1] = 0;
    CHECK(!g_locked);
}

static void
__TestAddressRanges(void)
{
    SystemMemoryMap_t saved = g_machine.MemoryMap;
    uint8_t          byte = 7;
    unsigned int     calls;

    // These checks exercise range arithmetic without dereferencing synthetic addresses.
    g_addressOnly = 1;
    g_machine.MemoryMap.UserCode = (SystemMemoryRange_t) { 0x1000, 4096 };
    g_machine.MemoryMap.UserHeap = (SystemMemoryRange_t) { 0x2000, 4096 };
    g_machine.MemoryMap.ThreadLocal = (SystemMemoryRange_t) { UINTPTR_MAX - 4095, 4095 };
    CHECK(MemorySpaceCopyFromUser(&byte, (void*)0x1fff, 2) == OS_EOK);
    CHECK(MemorySpaceCopyToUser((void*)UINTPTR_MAX, &byte, 1) == OS_EOK);
    CHECK(MemorySpaceCopyFromUser(&byte, (void*)UINTPTR_MAX, 1) == OS_EOK);
    calls = g_attributeCalls;
    CHECK(MemorySpaceCopyToUser((void*)UINTPTR_MAX, &byte, 2) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyFromUser(&byte, (void*)0x3000, 1) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyFromUser(&byte, (void*)0x2fff, 2) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyFromUser(&byte, (void*)0x0000800000001000ULL, 1) == OS_EINVALPARAMS);
    CHECK(MemorySpaceCopyFromUser(&byte, (void*)0x1000, SIZE_MAX) == OS_EINVALPARAMS);
    CHECK(g_attributeCalls == calls);
    g_machine.MemoryMap.UserHeap.Start = 0x3000;
    CHECK(MemorySpaceCopyFromUser(&byte, (void*)0x1fff, 4098) == OS_EINVALPARAMS);
    g_addressOnly = 0;
    g_machine.MemoryMap = saved;
}

// Expects the system call to refuse a range, log it once and sync nothing.
static void
__ExpectRefusedSync(
    _In_ void*  start,
    _In_ size_t length)
{
    unsigned int calls = g_codeSyncCalls;
    unsigned int logs = g_logCalls;

    CHECK(ScFlushHardwareCache(CACHE_INSTRUCTION, start, length) == OS_EINVALPARAMS);
    CHECK(g_codeSyncCalls == calls && g_logCalls == logs + 1);
    CHECK(!g_locked);
}

// The flush of the instruction cache only accepts mapped memory of the caller.
static void
__TestCodeSync(void)
{
    const unsigned int refused[] = {
        0,                                                        // No mapping
        MAPPING_USERSPACE,                                        // Reserved, never touched
        MAPPING_COMMIT,                                           // Kernel page
        MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_DEVICE,      // Device registers
        MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_TRAPPAGE     // Guard page
    };
    uint8_t      kernelBytes[16];
    unsigned int copies = g_copyCalls;
    unsigned int calls = g_codeSyncCalls;

    // A good range over two pages is passed on as it is. Code is often mapped
    // read-only when it is synced.
    g_attributes[0] = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_EXECUTABLE;
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_EXECUTABLE | MAPPING_READONLY;
    CHECK(ScFlushHardwareCache(CACHE_INSTRUCTION, USER(4000), 200) == OS_EOK);
    CHECK(g_codeSyncCalls == calls + 1);
    CHECK(g_codeSyncAddress == USER_BASE + 4000 && g_codeSyncLength == 200);
    CHECK(!g_locked);

    // Two whole pages.
    CHECK(ScFlushHardwareCache(CACHE_INSTRUCTION, USER(0), 2 * PAGE_BYTES) == OS_EOK);
    CHECK(g_codeSyncCalls == calls + 2 && g_codeSyncLength == 2 * PAGE_BYTES);

    // Kernel memory, a missing address, an empty range, and ranges that leave
    // user memory at the end or wrap around.
    __ExpectRefusedSync(kernelBytes, sizeof(kernelBytes));
    __ExpectRefusedSync(NULL, 0);
    __ExpectRefusedSync(NULL, 16);
    __ExpectRefusedSync(USER(0), 0);
    __ExpectRefusedSync(USER(sizeof(g_bytes) - 1), 2);
    __ExpectRefusedSync(USER(0), SIZE_MAX);
    __ExpectRefusedSync((void*)UINTPTR_MAX, 16);

    // One bad page at the end refuses the whole range.
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        g_attributes[1] = refused[i];
        __ExpectRefusedSync(USER(0), 4097);
    }
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT;

    CHECK(ScFlushHardwareCache(3, USER(0), 16) == OS_EUNKNOWN);
    CHECK(g_copyCalls == copies && g_codeSyncCalls == calls + 2);
    g_attributes[0] = MAPPING_USERSPACE | MAPPING_COMMIT;
}

int
main(void)
{
    OSFirmwareTableKey_t key = { .Source = OSFIRMWARE_DEVICETREE };
    size_t              length;
    const void*         mapping;

    g_machine.MemoryMap.UserHeap = (SystemMemoryRange_t) { USER_BASE, sizeof(g_bytes) };
    g_attributes[0] = MAPPING_USERSPACE | MAPPING_COMMIT;
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT;
    __TestCopies();
    __TestNeighbours();
    __TestRefusedPages();
    __TestAddressRanges();
    __TestTryCopy();
    __TestProtection();
    __TestCodeSync();
    g_attributes[1] = MAPPING_USERSPACE | MAPPING_COMMIT;
    memcpy(g_bytes + 0x100, &key, sizeof(key));
    CHECK(ScFirmwareQuery(USER(0x200)) == OS_EOK);
    CHECK(ScFirmwareQuery((void*)&key) == OS_EINVALPARAMS);
    CHECK(ScFirmwareTableLocate((void*)&key, USER(0x200)) == OS_EINVALPARAMS);
    CHECK(ScFirmwareTableLocate(USER(0x100), (void*)&key) == OS_EINVALPARAMS);
    CHECK(ScFirmwareTableRead(USER(0x100), USER(0x300), 2, USER(0x200)) == OS_EBUFFER);
    memcpy(&length, g_bytes + 0x200, sizeof(length));
    CHECK(length == sizeof(g_table));
    CHECK(ScFirmwareTableRead(USER(0x100), &key, 4, USER(0x200)) == OS_EINVALPARAMS);
    CHECK(ScFirmwareTableRead(USER(0x100), USER(0x300), 4, (void*)&key) == OS_EINVALPARAMS);
    CHECK(ScFirmwareTableRead(USER(0x100), USER(0x300), 4, USER(0x200)) == OS_EOK);
    CHECK(memcmp(g_bytes + 0x300, g_table, sizeof(g_table)) == 0);
    CHECK(ScFirmwareTableMap(USER(0x100), (void*)&key, USER(0x250)) == OS_EINVALPARAMS);
    CHECK(g_userMappings == 0);
    CHECK(ScFirmwareTableMap(USER(0x100), USER(0x200), (void*)&key) == OS_EINVALPARAMS);
    CHECK(g_userMappings == 0);
    CHECK(ScFirmwareTableMap(USER(0x100), USER(0x200), USER(0x250)) == OS_EOK);
    memcpy(&mapping, g_bytes + 0x200, sizeof(mapping));
    memcpy(&length, g_bytes + 0x250, sizeof(length));
    CHECK(mapping == USER(0x1000) && length == sizeof(g_table));
    CHECK(memcmp(g_bytes + 4096, g_table, sizeof(g_table)) == 0);
    CHECK(g_attributes[1] & MAPPING_READONLY);
    CHECK(MemorySpaceUnmap(&g_space, USER_BASE + 4096, length) == OS_EOK && g_userMappings == 0);
    puts("Checked user copies and firmware syscall boundaries: passed");
    return 0;
}
