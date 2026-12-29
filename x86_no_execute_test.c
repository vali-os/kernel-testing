/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test of the x86 page table code with the no-execute bit.
 *
 * x86_no_execute_test.py links this file with the production components/memory.c,
 * vmem_api.c and vmem_boot.c. The tables lie in memory of this program. A made-up CPU
 * walks them by physical address, as a real one does. A table that the kernel got from its
 * heap has another physical address than its virtual one, so a mix-up is noticed.
 *
 * On AMD64 bit 63 of an entry is the no-execute bit. The kernel does not set it yet, so the
 * test puts it into entries by hand. The runner also builds the files with one added line in
 * each place that makes attributes (TEST_SETS_BIT). It asks TestNoExecuteBit below for the
 * bit, so that the bit takes the way through the code that it will take later.
 *
 * Each rule has a name. A broken rule prints one line, "FAIL <name>: ...".
 */
#include <x86/layout.h>
#include <arch/mmu.h>
#include <arch/x86/arch.h>
#include <x86/cpu.h>
#include <x86/memory.h>
#include <x86/memory-map.h>
#include <component/cpu.h>
#include <debug.h>
#include <handles/global.h>
#include <heap.h>
#include <machine.h>
#include <memoryspace.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NX         ((uintptr_t)PAGE_NX) // 0 on i386, whose entries have no such bit
#define COUNT(a)   ((int)(sizeof(a) / sizeof((a)[0])))
#define CHUNK      8192
#define CHUNKS     512
#define PAGES      6

#if defined(__amd64__)
// Bits 12 to 51 of an entry are the frame address. The last frame has all of them.
#define HEAP_PHYSICAL_OFFSET 0x0004000010000000ULL
#define FRAME_BITS           0x000FFFFFFFFFF000ULL
static const paddr_t g_frames[PAGES] = {
    0x1000, 0x00000000FFFFF000, 0x0000000100000000, 0x0000012345678000, 0x0008000000000000, 0x000FFFFFFFFFF000
};
#else
#define HEAP_PHYSICAL_OFFSET 0x40000000U
#define FRAME_BITS           0xFFFFF000U
static const paddr_t g_frames[PAGES] = { 0x1000, 0x00400000, 0x12345000, 0x7FFFF000, 0x80000000, 0xFFFFF000 };
#endif

// Two pages before the end of a page table, so that every range uses two tables.
#define USER_RANGE   (MEMORY_LOCATION_RING3_HEAP + TABLE_SPACE_SIZE - 2 * PAGE_SIZE)
#define KERNEL_RANGE (MEMORY_LOCATION_SHARED_START + 9 * TABLE_SPACE_SIZE - 2 * PAGE_SIZE)

// The bits that the test puts into entries by hand. For the CPU bits 52 to 58 of an entry are
// ignored, and 59 to 62 are a protection key that is ignored too while CR4.PKE is off (SDM
// volume 3A, section 4.5). None of them is a part of the frame address.
#if defined(__amd64__)
#define BIT_52      (1ULL << 52)
#define BITS_52_62  (0x7FFULL << 52)
static const uintptr_t g_byHand[] = { 0, NX, BIT_52, BITS_52_62 };
#else
static const uintptr_t g_byHand[] = { 0 };
#endif

static uint8_t         g_pool[CHUNKS][CHUNK] __attribute__((aligned(CHUNK)));
static int             g_poolUsed[CHUNKS];
static SystemMachine_t g_machine;
static MemorySpace_t   g_kernel, g_parent, g_child;
static MemorySpace_t*  g_current = &g_kernel;
static paddr_t         g_freed[64];
static int             g_freedCount;
static uintptr_t       g_loadedCr3;
static int       g_smepCalls;
static vaddr_t         g_nextGlobal = MEMORY_LOCATION_SHARED_START;
static const char*     g_case = "start";
static int             g_failures;

// What the test puts into the tables above a page table during the boot.
static uintptr_t g_upperLevelBits;

#define EXPECT(rule, condition) do { \
    if (!(condition)) { \
        g_failures++; \
        printf("FAIL %s: line %d, %s: %s\n", rule, __LINE__, g_case, #condition); \
    } \
} while (0)

static void
ExpectEntry(
    const char* rule,
    int         line,
    uintptr_t   entry,
    uintptr_t   wanted)
{
    if (entry != wanted) {
        g_failures++;
        printf("FAIL %s: line %d, %s: the entry is 0x%llx and not 0x%llx\n", rule, line, g_case,
               (unsigned long long)entry, (unsigned long long)wanted);
    }
}
#define EXPECT_ENTRY(rule, entry, wanted) ExpectEntry(rule, __LINE__, entry, wanted)

// ---- What the runner's added lines ask ----

uintptr_t
TestNoExecuteBit(
    unsigned int executable)
{
    return executable ? 0 : NX;
}

// The bit that an entry with these MAPPING_ flags gets from the code itself.
static uintptr_t
__BitFor(
    unsigned int flags)
{
#ifdef TEST_SETS_BIT
    return (flags & MAPPING_EXECUTABLE) ? 0 : NX;
#else
    (void)flags;
    return 0;
#endif
}

// ---- The made-up CPU ----

// The host address of a table, from its physical address.
static void*
__TableAt(
    uintptr_t physical)
{
    uintptr_t start = (uintptr_t)&g_pool[0][0];

    if (physical >= start && physical < start + sizeof(g_pool)) {
        return (void*)physical;
    }
    if (physical >= start + HEAP_PHYSICAL_OFFSET && physical < start + sizeof(g_pool) + HEAP_PHYSICAL_OFFSET) {
        return (void*)(physical - HEAP_PHYSICAL_OFFSET);
    }
    g_failures++;
    printf("FAIL table: %s: there is no table at the physical address 0x%llx\n", g_case, (unsigned long long)physical);
    exit(1);
}

enum Access { ACCESS_READ, ACCESS_WRITE, ACCESS_FETCH };
#define ACCESS_DONE 0xFFFFFFFFU

struct Walk {
    uintptr_t* Entry;    // the entry of the page, or NULL when a table is missing
    int        HighBit;  // a level has bit 63
    int        Writable;
    int        User;
};

static struct Walk
__WalkTables(
    MemorySpace_t* space,
    uintptr_t      address)
{
#if defined(__amd64__)
    static const int shifts[] = { 39, 30, 21, 12 };
#else
    static const int shifts[] = { 22, 12 };
#endif
    struct Walk walk = { NULL, 0, 1, 1 };
    uintptr_t   table = space->PlatformData.Cr3PhysicalAddress;

    for (int i = 0; i < COUNT(shifts); i++) {
        uintptr_t* entry = (uintptr_t*)__TableAt(table) + ((address >> shifts[i]) & (ENTRIES_PER_PAGE - 1));

        walk.HighBit  |= (*entry & NX) != 0;
        walk.Writable &= (*entry & 0x2) != 0;
        walk.User     &= (*entry & 0x4) != 0;
        if (i == COUNT(shifts) - 1) {
            walk.Entry = entry;
        } else if (!(*entry & 0x1)) {
            return walk;
        }
        table = *entry & FRAME_BITS;
    }
    return walk;
}

// Makes an access. Returns ACCESS_DONE, or the error code of the page fault.
static unsigned int
__Access(
    MemorySpace_t* space,
    uintptr_t      address,
    enum Access    access,
    int            user,
    int            nxe)
{
    struct Walk  walk = __WalkTables(space, address);
    unsigned int error = (access == ACCESS_WRITE ? 0x2 : 0) | (user ? 0x4 : 0) | (access == ACCESS_FETCH && nxe ? 0x10 : 0);

    if (walk.Entry == NULL || !(*walk.Entry & 0x1)) {
        return error;
    }
    if (walk.HighBit && !nxe) {
        return error | 0x9; // Bit 63 is reserved while EFER.NXE is off.
    }
    if ((user && !walk.User) || (access == ACCESS_WRITE && !walk.Writable) || (access == ACCESS_FETCH && walk.HighBit)) {
        return error | 0x1;
    }
    return ACCESS_DONE;
}

static uintptr_t
__EntryOf(
    MemorySpace_t* space,
    uintptr_t      address)
{
    struct Walk walk = __WalkTables(space, address);
    return walk.Entry != NULL ? *walk.Entry : 0;
}

static void
__SetEntry(
    MemorySpace_t* space,
    uintptr_t      address,
    uintptr_t      value)
{
    struct Walk walk = __WalkTables(space, address);
    if (walk.Entry == NULL) {
        printf("no table for 0x%llx\n", (unsigned long long)address);
        exit(3);
    }
    *walk.Entry = value;
}

// ---- The rest of the kernel ----

static void*
__TakeChunk(
    size_t size)
{
    if (size > CHUNK) {
        printf("a block of %zu bytes is too large for the test\n", size);
        exit(3);
    }
    for (int i = 0; i < CHUNKS; i++) {
        if (!g_poolUsed[i]) {
            g_poolUsed[i] = 1;
            memset(g_pool[i], 0x5C, CHUNK); // the heap does not clear memory
            return g_pool[i];
        }
    }
    printf("the pool of the test is empty\n");
    exit(3);
}

void*
kmalloc(size_t size)
{
    return __TakeChunk(size);
}

void*
kmalloc_p(size_t size, uintptr_t* physical)
{
    void* block = __TakeChunk(size);
    *physical = (uintptr_t)block + HEAP_PHYSICAL_OFFSET;
    return block;
}

void
kfree(void* block)
{
    int index = (int)(((uintptr_t)block - (uintptr_t)&g_pool[0][0]) / CHUNK);
    if (block != (void*)&g_pool[index] || !g_poolUsed[index]) {
        g_failures++;
        printf("FAIL destroy: %s: %p is no block of the heap\n", g_case, block);
        exit(1);
    }
    g_poolUsed[index] = 0;
}

static int
__CountChunks(void)
{
    int count = 0;
    for (int i = 0; i < CHUNKS; i++) {
        count += g_poolUsed[i];
    }
    return count;
}

// The loader maps memory one to one, so a physical address is a pointer during the boot.
oserr_t
MachineAllocateBootMemory(size_t mask, size_t size, vaddr_t* virtualOut, paddr_t* physicalOut)
{
    void* block = __TakeChunk(size);
    (void)mask;

#if defined(__amd64__)
    // The first block is the uppermost table. The tables below it exist after a while.
    if (g_upperLevelBits != 0 && g_poolUsed[1]) {
        for (int i = 0; i < 2; i++) {
            uint64_t* entry = (uint64_t*)g_pool[i];
            *entry |= (*entry & 0x1) ? g_upperLevelBits : 0;
        }
    }
#endif
    *physicalOut = (paddr_t)block;
    if (virtualOut != NULL) {
        *virtualOut = (vaddr_t)block;
    }
    return OS_EOK;
}

void
FreePhysicalMemory(int count, const uintptr_t* pages)
{
    for (int i = 0; i < count; i++) {
        if (g_freedCount == COUNT(g_freed)) {
            printf("too many pages were freed\n");
            exit(3);
        }
        g_freed[g_freedCount++] = pages[i];
    }
}

// Maps the page of thread-local storage of a new memory space, as the kernel does.
#define TLS_FRAME 0x7000
oserr_t
MemorySpaceMap(MemorySpace_t* space, struct MemorySpaceMapOptions* options, vaddr_t* mapping)
{
    paddr_t frame = TLS_FRAME;
    int     updated;

    *options->Pages = frame;
    *mapping = options->VirtualStart;
    return ArchMmuSetVirtualPages(space, options->VirtualStart, &frame, 1, options->Flags, &updated);
}

SystemMachine_t* GetMachine(void) { return &g_machine; }
MemorySpace_t* GetCurrentMemorySpace(void) { return g_current; }
MemorySpace_t* GetDomainMemorySpace(void) { return &g_kernel; }
void* LookupGlobalHandle(uuid_t handle, HandleType_t type) { (void)handle; (void)type; return &g_parent; }
oserr_t CpuHasFeatures(unsigned int ecx, unsigned int edx) { (void)ecx; (void)edx; return OS_EOK; }
void memory_invalidate_addr(uintptr_t address) { (void)address; }
void memory_load_cr3(uintptr_t table) { g_loadedCr3 = table; }
void memory_reload_cr3(void) { }
void memory_paging_init(uintptr_t table, paddr_t physical, vaddr_t virtual) { (void)physical; (void)virtual; g_loadedCr3 = table; }
// The page tables of the loader may mark every page as one of a program. With SMEP on, the
// kernel could run no instruction there.
void CpuSmepInitialize(void)
{
    if (g_loadedCr3 == 0 || g_loadedCr3 != g_kernel.PlatformData.Cr3PhysicalAddress) {
        printf("FAIL smep-start: SMEP is set up on the page tables of the loader\n");
        g_failures++;
    }
    g_smepCalls++;
}
oserr_t X86MemoryMapSave(const struct VBoot* boot) { (void)boot; return OS_EOK; }
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }
void DebugPanic(int scope, Context_t* context, const char* message, ...)
{ (void)scope; (void)context; printf("the kernel stopped: %s\n", message); exit(3); }

// The boot core. ArchMmuLoadKernel sets the address aside where it zeroes pages.
static ArchCpuCoreBlock_t g_bootBlock;
uuid_t CpuCoreId(SystemCpuCore_t* core) { (void)core; return 0; }
ArchCpuCoreBlock_t* CpuCorePlatformBlock(SystemCpuCore_t* core)
{
    if (core != g_machine.Processor.Cores) {
        printf("FAIL boot: the block of another core is used\n");
        exit(1);
    }
    return &g_bootBlock;
}

uintptr_t
StaticMemoryPoolAllocate(StaticMemoryPool_t* pool, size_t size)
{
    vaddr_t address = g_nextGlobal;
    (void)pool;
    g_nextGlobal += size;
    return address;
}

// ---- The checks ----

// The bits of an entry for these flags, without the frame.
static uintptr_t
__BitsFor(
    uintptr_t    address,
    unsigned int flags)
{
    uintptr_t bits = (flags & MAPPING_COMMIT) ? 0x1 : 0x400;

    bits |= (flags & MAPPING_READONLY) ? 0 : 0x2;
    bits |= (flags & MAPPING_USERSPACE) ? 0x4 : 0;
    bits |= (flags & MAPPING_NOCACHE) ? 0x10 : 0;
    bits |= (flags & MAPPING_ISDIRTY) ? 0x40 : 0;
    bits |= (flags & MAPPING_PERSISTENT) ? 0x200 : 0;
    if (address >= MEMORY_LOCATION_SHARED_START && address < MEMORY_LOCATION_SHARED_END) {
        bits |= 0x100;
    }
    return bits | __BitFor(flags);
}

static const unsigned int g_flags[] = {
    MAPPING_USERSPACE, MAPPING_USERSPACE | MAPPING_READONLY, MAPPING_USERSPACE | MAPPING_EXECUTABLE,
    MAPPING_USERSPACE | MAPPING_READONLY | MAPPING_EXECUTABLE, MAPPING_USERSPACE | MAPPING_PERSISTENT | MAPPING_NOCACHE,
    MAPPING_USERSPACE | MAPPING_ISDIRTY, 0, MAPPING_READONLY, MAPPING_EXECUTABLE | MAPPING_READONLY,
    MAPPING_PERSISTENT | MAPPING_NOCACHE
};

static uintptr_t
__RangeFor(
    unsigned int flags)
{
    return (flags & MAPPING_USERSPACE) ? USER_RANGE : KERNEL_RANGE;
}

static MemorySpace_t*
__SpaceFor(
    unsigned int flags)
{
    return (flags & MAPPING_USERSPACE) ? &g_parent : &g_kernel;
}

static void
__ClearRange(
    MemorySpace_t* space,
    uintptr_t      address,
    int            wanted)
{
    paddr_t freed[PAGES];
    int     freedCount = -1;
    int     cleared = -1;

    memset(freed, 0xEE, sizeof(freed));
    EXPECT("unmap", ArchMmuClearVirtualPages(space, address, PAGES, freed, &freedCount, &cleared) == OS_EOK);
    EXPECT("unmap", cleared == PAGES && freedCount == wanted);
    for (int i = 0; i < freedCount; i++) {
        EXPECT("unmap", freed[i] == g_frames[i]);
    }
    for (int i = 0; i < PAGES; i++) {
        EXPECT_ENTRY("unmap", __EntryOf(space, address + i * PAGE_SIZE), 0);
    }
}

// The attributes that the kernel reports, for each page of the range.
static void
__CheckReported(
    MemorySpace_t* space,
    uintptr_t      address,
    unsigned int   wanted)
{
    unsigned int attributes[PAGES] = { 0 };
    int          count = 0;

    EXPECT("attributes", ArchMmuGetPageAttributes(space, address, PAGES, attributes, &count) == OS_EOK && count == PAGES);
    for (int i = 0; i < PAGES; i++) {
        EXPECT("attributes", attributes[i] == wanted);
    }
}

// Without the bit a page can be executed, whatever the mapping asked for.
static unsigned int
__ReportedFor(
    unsigned int flags,
    int          bit)
{
    return (flags & ~MAPPING_EXECUTABLE) | (bit ? 0 : MAPPING_EXECUTABLE);
}

static void
__CheckFrames(
    MemorySpace_t* space,
    uintptr_t      address)
{
    paddr_t frames[PAGES] = { 0 };
    int     count = 0;

    EXPECT("physical", ArchMmuVirtualToPhysical(space, address, PAGES, frames, &count) == OS_EOK && count == PAGES);
    for (int i = 0; i < PAGES; i++) {
        EXPECT("physical", frames[i] == g_frames[i]);
    }
}

// Every kind of mapping, once with the bit that the code gives it and once with the bit set
// by hand in every entry.
static void
__TestMappings(void)
{
    char name[96];

    for (int kind = 0; kind < COUNT(g_flags); kind++) {
        for (int hand = 0; hand < COUNT(g_byHand); hand++) {
            unsigned int   flags = g_flags[kind] | MAPPING_COMMIT;
            MemorySpace_t* space = __SpaceFor(flags);
            uintptr_t      address = __RangeFor(flags);
            uintptr_t      byHand = g_byHand[hand];
            int            bit = ((byHand | __BitFor(flags)) & NX) != 0;
            int            updated = 0;

            snprintf(name, sizeof(name), "mapping with the flags 0x%x, by hand 0x%llx", flags, (unsigned long long)byHand);
            g_case = name;
            EXPECT("map", ArchMmuSetVirtualPages(space, address, g_frames, PAGES, flags, &updated) == OS_EOK);
            EXPECT("map", updated == PAGES);
            for (int i = 0; i < PAGES; i++) {
                uintptr_t page = address + i * PAGE_SIZE;

                EXPECT_ENTRY("map", __EntryOf(space, page), g_frames[i] | __BitsFor(page, flags));
                __SetEntry(space, page, __EntryOf(space, page) | byHand);
            }
            __CheckReported(space, address, __ReportedFor(flags, bit));
            __CheckFrames(space, address);
            EXPECT("access", __Access(space, address, ACCESS_FETCH, 0, NX != 0) == (bit ? 0x11 : ACCESS_DONE));
            EXPECT("access", __Access(space, address, ACCESS_READ, 0, NX != 0) == ACCESS_DONE);
            EXPECT("access", __Access(space, address, ACCESS_READ, 0, 0) == (bit ? 0x9 : ACCESS_DONE));
            __ClearRange(space, address, (flags & MAPPING_PERSISTENT) ? 0 : PAGES);
        }
    }
}

static void
__TestContiguous(void)
{
    for (int kind = 0; kind < COUNT(g_flags); kind++) {
        unsigned int   flags = g_flags[kind] | MAPPING_COMMIT;
        MemorySpace_t* space = __SpaceFor(flags);
        uintptr_t      address = __RangeFor(flags);
        paddr_t        first = g_frames[3];
        int            updated = 0, freed, cleared;

        g_case = "contiguous mapping";
        EXPECT("contiguous", ArchMmuSetContiguousVirtualPages(space, address, first, PAGES, flags, &updated) == OS_EOK);
        EXPECT("contiguous", updated == PAGES);
        for (int i = 0; i < PAGES; i++) {
            uintptr_t page = address + i * PAGE_SIZE;
            EXPECT_ENTRY("contiguous", __EntryOf(space, page), (first + i * PAGE_SIZE) | __BitsFor(page, flags));
        }
        EXPECT("contiguous", ArchMmuClearVirtualPages(space, address, PAGES, NULL, &freed, &cleared) == OS_EOK);
    }
}

// The rights come from the flags alone. A bit above the frame in an address changes none.
static void
__TestForeignBits(void)
{
#if defined(__amd64__)
    unsigned int flags = MAPPING_USERSPACE | MAPPING_EXECUTABLE;
    paddr_t      frame = g_frames[3] | NX;
    uintptr_t    wanted = g_frames[3] | __BitsFor(USER_RANGE, flags | MAPPING_COMMIT);
    int          updated, freed, cleared;

    g_case = "a physical address with bit 63";
    EXPECT("foreign", ArchMmuSetVirtualPages(&g_parent, USER_RANGE, &frame, 1, flags | MAPPING_COMMIT, &updated) == OS_EOK);
    EXPECT_ENTRY("foreign", __EntryOf(&g_parent, USER_RANGE), wanted);
    EXPECT("foreign", ArchMmuClearVirtualPages(&g_parent, USER_RANGE, 1, NULL, &freed, &cleared) == OS_EOK);
    EXPECT("foreign", ArchMmuSetContiguousVirtualPages(&g_parent, USER_RANGE, frame, 1, flags | MAPPING_COMMIT, &updated) == OS_EOK);
    EXPECT_ENTRY("foreign", __EntryOf(&g_parent, USER_RANGE), wanted);
    EXPECT("foreign", ArchMmuClearVirtualPages(&g_parent, USER_RANGE, 1, NULL, &freed, &cleared) == OS_EOK);
    EXPECT("foreign", ArchMmuReserveVirtualPages(&g_parent, USER_RANGE, 1, flags, &updated) == OS_EOK);
    EXPECT("foreign", ArchMmuCommitVirtualPage(&g_parent, USER_RANGE, &frame, 1, &updated) == OS_EOK);
    EXPECT_ENTRY("foreign", __EntryOf(&g_parent, USER_RANGE), wanted);
    EXPECT("foreign", ArchMmuClearVirtualPages(&g_parent, USER_RANGE, 1, NULL, &freed, &cleared) == OS_EOK);
#endif
}

static void
__TestReservations(void)
{
    char name[96];

    for (int kind = 0; kind < COUNT(g_flags); kind++) {
        for (int hand = 0; hand < COUNT(g_byHand); hand++) {
            unsigned int   flags = g_flags[kind];
            MemorySpace_t* space = __SpaceFor(flags);
            uintptr_t      address = __RangeFor(flags);
            uintptr_t      bits = g_byHand[hand] | __BitFor(flags);
            int            count = 0;

            snprintf(name, sizeof(name), "reservation with the flags 0x%x, by hand 0x%llx", flags,
                     (unsigned long long)g_byHand[hand]);
            g_case = name;
            EXPECT("reserve", ArchMmuReserveVirtualPages(space, address, PAGES, flags, &count) == OS_EOK && count == PAGES);
            for (int i = 0; i < PAGES; i++) {
                uintptr_t page = address + i * PAGE_SIZE;

                EXPECT_ENTRY("reserve", __EntryOf(space, page), __BitsFor(page, flags));
                __SetEntry(space, page, __EntryOf(space, page) | bits);
                EXPECT("reserve", __Access(space, page, ACCESS_READ, 0, 1) == 0);
            }
            __CheckReported(space, address, __ReportedFor(flags, (bits & NX) != 0));

            // The page gets the frame it was given and keeps every other bit.
            count = 0;
            EXPECT("commit", ArchMmuCommitVirtualPage(space, address, g_frames, PAGES, &count) == OS_EOK && count == PAGES);
            for (int i = 0; i < PAGES; i++) {
                uintptr_t page = address + i * PAGE_SIZE;
                EXPECT_ENTRY("commit", __EntryOf(space, page),
                             g_frames[i] | __BitsFor(page, flags | MAPPING_COMMIT) | bits);
            }
            __CheckReported(space, address, __ReportedFor(flags | MAPPING_COMMIT, (bits & NX) != 0));

            // A second commit changes nothing.
            count = -1;
            EXPECT("commit-twice", ArchMmuCommitVirtualPage(space, address, &g_frames[1], 1, &count) == OS_EEXISTS && count == 0);
            EXPECT_ENTRY("commit-twice", __EntryOf(space, address),
                         g_frames[0] | __BitsFor(address, flags | MAPPING_COMMIT) | bits);
            __ClearRange(space, address, (flags & MAPPING_PERSISTENT) ? 0 : PAGES);
            EXPECT("commit-twice", ArchMmuCommitVirtualPage(space, address, g_frames, 1, &count) == OS_ENOENT && count == 0);
            EXPECT_ENTRY("commit-twice", __EntryOf(space, address), 0);
        }
    }
}

// A reservation that has a frame already keeps it, also one above 4 GiB.
static void
__TestReservedFrame(void)
{
    int freed, cleared, count = 0;

    g_case = "reservation with a frame";
    for (int i = 0; i < PAGES; i++) {
        uintptr_t entry = g_frames[i] | 0x406 | NX;

        EXPECT("reserved-frame", ArchMmuReserveVirtualPages(&g_parent, USER_RANGE, 1, MAPPING_USERSPACE, &count) == OS_EOK);
        __SetEntry(&g_parent, USER_RANGE, entry);
        EXPECT("reserved-frame", ArchMmuCommitVirtualPage(&g_parent, USER_RANGE, &g_frames[(i + 1) % PAGES], 1, &count) == OS_EOK);
        EXPECT_ENTRY("reserved-frame", __EntryOf(&g_parent, USER_RANGE), g_frames[i] | 0x7 | NX);
        EXPECT("reserved-frame", ArchMmuClearVirtualPages(&g_parent, USER_RANGE, 1, NULL, &freed, &cleared) == OS_EOK);
    }
}

// Takes the write right away and gives execute, then turns it back, as a JIT does.
static void
__TestRights(void)
{
    static const unsigned int data = MAPPING_USERSPACE | MAPPING_COMMIT;
    static const unsigned int code = MAPPING_USERSPACE | MAPPING_COMMIT | MAPPING_READONLY | MAPPING_EXECUTABLE;
    int                       count;

    for (int hand = 0; hand < COUNT(g_byHand); hand++) {
        unsigned int attributes;
        char         name[96];
        int          bit = ((g_byHand[hand] | __BitFor(data)) & NX) != 0;

        snprintf(name, sizeof(name), "change of rights, by hand 0x%llx", (unsigned long long)g_byHand[hand]);
        g_case = name;
        EXPECT("rights", ArchMmuSetVirtualPages(&g_parent, USER_RANGE, g_frames, PAGES, data, &count) == OS_EOK);
        for (int i = 0; i < PAGES; i++) {
            __SetEntry(&g_parent, USER_RANGE + i * PAGE_SIZE, __EntryOf(&g_parent, USER_RANGE + i * PAGE_SIZE) | g_byHand[hand]);
        }

        attributes = code;
        EXPECT("rights", ArchMmuUpdatePageAttributes(&g_parent, USER_RANGE, PAGES, &attributes, &count) == OS_EOK && count == PAGES);
        EXPECT("rights-reported", attributes == __ReportedFor(data, bit));
        for (int i = 0; i < PAGES; i++) {
            uintptr_t page = USER_RANGE + i * PAGE_SIZE;
            EXPECT_ENTRY("rights", __EntryOf(&g_parent, page), g_frames[i] | __BitsFor(page, code));
        }
        EXPECT("rights", __Access(&g_parent, USER_RANGE, ACCESS_FETCH, 1, 1) == ACCESS_DONE);
        EXPECT("rights", __Access(&g_parent, USER_RANGE, ACCESS_WRITE, 1, 1) == 0x7);

        attributes = data;
        EXPECT("rights", ArchMmuUpdatePageAttributes(&g_parent, USER_RANGE, PAGES, &attributes, &count) == OS_EOK && count == PAGES);
        EXPECT("rights-reported", attributes == __ReportedFor(code, 0));
        for (int i = 0; i < PAGES; i++) {
            uintptr_t page = USER_RANGE + i * PAGE_SIZE;
            EXPECT_ENTRY("rights", __EntryOf(&g_parent, page), g_frames[i] | __BitsFor(page, data));
        }
        __CheckFrames(&g_parent, USER_RANGE);
        __ClearRange(&g_parent, USER_RANGE, PAGES);
    }
}

// The second thread of a process sees the same pages, and removing its memory space frees
// only what belongs to the thread.
static void
__TestClone(void)
{
    static const unsigned int flags = MAPPING_USERSPACE | MAPPING_COMMIT;
    static const paddr_t      own = 0x0000000042000000 & FRAME_BITS;
    uintptr_t                 ownPage = MEMORY_LOCATION_RING3_THREAD_START;
    int                       count, chunks = __CountChunks();

    g_case = "clone";
    EXPECT("clone", ArchMmuSetVirtualPages(&g_parent, USER_RANGE, g_frames, PAGES, flags, &count) == OS_EOK);
    for (int i = 0; i < PAGES; i++) {
        // The first two pages get no other bit, as the checks below look at the rights.
        __SetEntry(&g_parent, USER_RANGE + i * PAGE_SIZE,
                   __EntryOf(&g_parent, USER_RANGE + i * PAGE_SIZE) | NX | (i < 2 ? 0 : g_byHand[i % COUNT(g_byHand)]));
    }
    // Both page tables of the range exist from now on.
    chunks = __CountChunks();

    memset(&g_child, 0, sizeof(g_child));
    g_child.ParentHandle = 1;
    EXPECT("clone", ArchMmuCloneVirtualSpace(&g_parent, &g_child, 1) == OS_EOK);
    for (int i = 0; i < PAGES; i++) {
        uintptr_t page = USER_RANGE + i * PAGE_SIZE;
        EXPECT_ENTRY("clone", __EntryOf(&g_child, page), __EntryOf(&g_parent, page));
        EXPECT("clone", __WalkTables(&g_child, page).Entry == __WalkTables(&g_parent, page).Entry);
    }
    __CheckFrames(&g_child, USER_RANGE);
    __CheckReported(&g_child, USER_RANGE, __ReportedFor(flags, NX != 0));
    EXPECT("clone", __Access(&g_child, USER_RANGE, ACCESS_READ, 1, 1) == ACCESS_DONE);
    EXPECT("clone", __Access(&g_child, USER_RANGE, ACCESS_FETCH, 1, 1) == (NX ? 0x15 : ACCESS_DONE));
    EXPECT_ENTRY("clone", __EntryOf(&g_child, MEMORY_LOCATION_KERNEL), __EntryOf(&g_kernel, MEMORY_LOCATION_KERNEL));
    EXPECT_ENTRY("clone", __EntryOf(&g_child, MEMORY_LOCATION_TLS_START),
                 TLS_FRAME | __BitsFor(MEMORY_LOCATION_TLS_START, MAPPING_COMMIT));

    // A page of the thread alone, with the bit, and one that belongs to somebody else.
    EXPECT("clone", ArchMmuSetVirtualPages(&g_child, ownPage, &own, 1, flags, &count) == OS_EOK);
    __SetEntry(&g_child, ownPage, __EntryOf(&g_child, ownPage) | NX);
    EXPECT("clone", ArchMmuSetVirtualPages(&g_child, ownPage + PAGE_SIZE, &own, 1, flags | MAPPING_PERSISTENT, &count) == OS_EOK);
    EXPECT("clone", ArchMmuReserveVirtualPages(&g_child, ownPage + 2 * PAGE_SIZE, 1, MAPPING_USERSPACE, &count) == OS_EOK);
    __SetEntry(&g_child, ownPage + 2 * PAGE_SIZE, __EntryOf(&g_child, ownPage + 2 * PAGE_SIZE) | NX);

    g_case = "end of a clone";
    g_freedCount = 0;
    EXPECT("destroy", ArchMmuDestroyVirtualSpace(&g_child) == OS_EOK);
    EXPECT("destroy", g_freedCount == 2 && g_freed[0] == TLS_FRAME && g_freed[1] == own);
    EXPECT("destroy", __CountChunks() == chunks);
    __CheckFrames(&g_parent, USER_RANGE);

    // The end of the process frees the pages that it still has.
    g_case = "end of a process";
    g_freedCount = 0;
    EXPECT("destroy", ArchMmuDestroyVirtualSpace(&g_parent) == OS_EOK);
    EXPECT("destroy", g_freedCount == PAGES + 1 && g_freed[0] == TLS_FRAME);
    for (int i = 0; i < PAGES; i++) {
        EXPECT("destroy", g_freed[1 + i] == g_frames[i]);
    }
}

// A range that an attribute of the boot describes. Everything in it is mapped in order.
static void
__CheckBootRange(
    uintptr_t virtual,
    uint64_t  physical,
    int       pages,
    uintptr_t bits)
{
    for (int i = 0; i < pages; i++) {
        EXPECT_ENTRY("boot", __EntryOf(&g_kernel, virtual + i * PAGE_SIZE),
                     ((uintptr_t)physical + i * PAGE_SIZE) | bits | 0x101 | __BitFor(0));
    }
}

static void
__TestBoot(void)
{
#if defined(__amd64__)
#define BOOT_BASE 0x0000000340000000ULL
#else
#define BOOT_BASE 0x40000000ULL
#endif
    static struct VBootMemoryEntry entries[] = {
        { .Type = VBootMemoryType_Firmware, .PhysicalBase = BOOT_BASE, .Length = 0x100000 },
        { .Type = VBootMemoryType_Firmware, .PhysicalBase = BOOT_BASE + 0x100000, .Length = 0x100000,
          .Attributes = VBOOT_MEMORY_RO }
    };
    static struct VBoot      boot;
    PlatformMemoryMapping_t  mappings[2];

    g_case = "boot";
    memset(mappings, 0, sizeof(mappings));
    mappings[0].VirtualBase  = MEMORY_LOCATION_SHARED_START + 0x800000;
    mappings[0].PhysicalBase = (paddr_t)(BOOT_BASE + 0x800000);
    mappings[0].Length       = 3 * PAGE_SIZE;
    boot.Memory.Entries         = (uintptr_t)&entries[0];
    boot.Memory.NumberOfEntries = COUNT(entries);
    boot.Stack.Base             = BOOT_BASE;
    boot.Stack.Length           = 2 * PAGE_SIZE;
    boot.ConfigurationTable     = BOOT_BASE + 0x5000;
    boot.ConfigurationTableCount = 1;
    boot.ConfigurationEntrySize  = 24;
    boot.Ramdisk.Data           = BOOT_BASE + 0x100000;
    boot.Ramdisk.Length         = 3 * PAGE_SIZE;
    EXPECT("boot", ArchMmuLoadKernel(&g_kernel, &boot, mappings) == OS_EOK);
    EXPECT("boot", g_loadedCr3 == g_kernel.PlatformData.Cr3PhysicalAddress);
    EXPECT("smep-start", g_smepCalls == 1);

    // The address where the boot core zeroes pages has a page table and an empty entry.
    EXPECT("zeroing-page", g_bootBlock.ZeroingPage >= MEMORY_LOCATION_SHARED_START &&
                           g_bootBlock.ZeroingPage < MEMORY_LOCATION_SHARED_END);
    EXPECT("zeroing-page", __WalkTables(&g_kernel, g_bootBlock.ZeroingPage).Entry != NULL);
    EXPECT_ENTRY("zeroing-page", __EntryOf(&g_kernel, g_bootBlock.ZeroingPage), 0);

    for (uintptr_t page = MEMORY_LOCATION_KERNEL; page < MEMORY_LOCATION_KERNEL + 0x100000; page += PAGE_SIZE) {
        EXPECT_ENTRY("boot-image", __EntryOf(&g_kernel, page), page | 0x103 | __BitFor(0));
    }
    __CheckBootRange((uintptr_t)boot.Stack.Base, BOOT_BASE, 2, 0x202);
    __CheckBootRange((uintptr_t)boot.ConfigurationTable, BOOT_BASE + 0x5000, 1, 0x202);
    __CheckBootRange((uintptr_t)boot.Ramdisk.Data, BOOT_BASE + 0x100000, 3, 0x200);
#ifndef TEST_SETS_BIT
    // The kernel mappings and the first TLS page get fixed bits, without a place for the bit yet.
    __CheckBootRange(MEMORY_LOCATION_SHARED_START + 0x800000, BOOT_BASE + 0x800000, 3, 0x2);
#endif
    EXPECT("boot", __Access(&g_kernel, MEMORY_LOCATION_TLS_START, ACCESS_WRITE, 0, 1) == ACCESS_DONE);
    EXPECT("boot", __Access(&g_kernel, (uintptr_t)boot.Ramdisk.Data, ACCESS_WRITE, 0, 1) == 0x3);
}

// Builds the boot tables while the entries of the upper levels already have bits above the
// frame address.
static void
__TestBootUpperLevels(void)
{
#if defined(__amd64__)
    for (int hand = 1; hand < COUNT(g_byHand); hand++) {
        PageTable_t* table;
        uintptr_t    bits = g_byHand[hand];
        char         name[96];

        snprintf(name, sizeof(name), "boot tables with 0x%llx in the upper levels", (unsigned long long)bits);
        g_case = name;
        memset(g_poolUsed, 0, sizeof(g_poolUsed));
        g_upperLevelBits = bits;
        MmBootPrepareKernel();
        g_upperLevelBits = 0;
        EXPECT("boot-upper", (*(uint64_t*)g_pool[0] & bits) == bits && (*(uint64_t*)g_pool[1] & bits) == bits);

        table = MmBootGetPageTable((PAGE_MASTER_LEVEL*)g_pool[0], MEMORY_LOCATION_KERNEL);
        EXPECT("boot-upper", (void*)table == __TableAt((uintptr_t)table));
        EXPECT_ENTRY("boot-upper", ((uint64_t*)table)[PAGE_TABLE_INDEX(MEMORY_LOCATION_KERNEL)],
                     MEMORY_LOCATION_KERNEL | 0x103 | __BitFor(0));

        // The entry of the page table itself.
        ((PageDirectory_t*)g_pool[2])->pTables[0] |= bits;
        EXPECT("boot-upper", MmBootGetPageTable((PAGE_MASTER_LEVEL*)g_pool[0], MEMORY_LOCATION_KERNEL) == table);
    }
#endif
}

// Nothing turns the bit on yet, so no entry of any table has it.
static void
__CheckNoBit(void)
{
#if defined(__amd64__) && !defined(TEST_SETS_BIT)
    g_case = "tables after the use of every kind of mapping";
    for (int i = 0; i < CHUNKS; i++) {
        uint64_t* entries = (uint64_t*)g_pool[i];
        for (int j = 0; j < ENTRIES_PER_PAGE && g_poolUsed[i]; j++) {
            if (entries[j] != 0xFFFFFFFFFFFFFFFFULL && (entries[j] & NX)) {
                EXPECT_ENTRY("no-bit", entries[j], entries[j] & ~NX);
            }
        }
    }
#endif
}

// Leaves one mapping of each kind in the tables, and looks at all of them.
static void
__TestNothingSetsBit(void)
{
    int count;

    g_case = "every kind of mapping";
    for (int kind = 0; kind < COUNT(g_flags); kind++) {
        uintptr_t address = __RangeFor(g_flags[kind]) + kind * PAGE_SIZE;
        EXPECT("no-bit", ArchMmuReserveVirtualPages(__SpaceFor(g_flags[kind]), address, 1, g_flags[kind], &count) == OS_EOK);
        EXPECT("no-bit", ArchMmuCommitVirtualPage(__SpaceFor(g_flags[kind]), address, g_frames, 1, &count) == OS_EOK);
    }
    __CheckNoBit();
    for (int kind = 0; kind < COUNT(g_flags); kind++) {
        uintptr_t address = __RangeFor(g_flags[kind]) + kind * PAGE_SIZE;
        int       freed;
        EXPECT("no-bit", ArchMmuClearVirtualPages(__SpaceFor(g_flags[kind]), address, 1, NULL, &freed, &count) == OS_EOK);
    }
}

// A wrong table address gives a crash. That is a broken rule like any other.
static void
__OnCrash(
    int signal)
{
    (void)signal;
    printf("FAIL crash: %s\n", g_case);
    fflush(NULL);
    _Exit(1);
}

int
main(void)
{
    // The signal numbers of the host, as signal.h here is the one of Vali.
    signal(11, __OnCrash);
    signal(7, __OnCrash);

    g_kernel.ParentHandle = UUID_INVALID;
    __TestBoot();

    g_case = "first memory space of a process";
    g_parent.ParentHandle = UUID_INVALID;
    g_parent.Flags = MEMORY_SPACE_APPLICATION;
    EXPECT("clone", ArchMmuCloneVirtualSpace(NULL, &g_parent, 0) == OS_EOK);

    __TestNothingSetsBit();
    __TestMappings();
    __TestContiguous();
    __TestForeignBits();
    __TestReservations();
    __TestReservedFrame();
    __TestRights();
    __TestClone();

    // The last one, as it takes the whole pool, and as a wrong table address ends the test.
    __TestBootUpperLevels();

    printf("%d bits%s: %d failures\n", (int)(sizeof(void*) * 8),
#ifdef TEST_SETS_BIT
           ", the attributes ask for the bit",
#else
           "",
#endif
           g_failures);
    return g_failures == 0 ? 0 : 1;
}
