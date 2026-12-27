/**
 * Copyright, Philip Meulengracht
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
 *
 * How malloc of the C library (librt/libc/stdlib/malloc.c) gives memory back.
 *
 * malloc joins mappings that lie next to each other into one segment and later
 * frees a whole segment, or the end of one, in one step. The kernel keeps one
 * record per MemoryAllocate call and refuses a range that leaves its record.
 * The real malloc.c runs here against a fake kernel with these rules:
 *   - a range that leaves its record is refused and nothing changes,
 *   - a range that covers a part of a record returns OS_EINCOMPLETE. Its pages
 *     are gone, and their addresses stay reserved until the rest is freed,
 *   - the free of the last part returns OS_EOK and removes the record,
 *   - a record with a clone is refused with OS_ELINKS.
 * The memory is real host memory. A freed page loses its access, so malloc
 * cannot touch one without ending the test. Each scenario decides where a new
 * mapping is placed.
 *
 * The runner builds this with Vali's headers. The functions of malloc.c have
 * the prefix dl here, as the host has its own malloc.
 */

#include MALLOC_SOURCE
#include <os/memory.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { \
        if (!(x)) { \
            printf("line %d: %s\n", __LINE__, #x); \
            fflush(NULL); \
            abort(); \
        } \
    } while (0)

#define PAGE            4096UL
#define KB              1024UL
#define SLOT_SIZE       (8 * 1024 * KB)
#define SLOT_COUNT      16
#define RECORD_LIMIT    16
#define RECORD_PAGES    (SLOT_SIZE / PAGE)

// malloc asks for 256 KiB when it needs memory for one of these chunks. The size
// is below the 256 KiB from which a chunk gets a mapping of its own.
#define CHUNK_SIZE      (200 * KB)
#define MAPPING_SIZE    (256 * KB)
#define GRANULE         (64 * KB)
#define LARGE_SIZE      (1024 * KB)

// The most MemoryQueryAllocation calls for each mapping of a range. The check and
// the walk each look at the first and the last page of the range in a mapping.
#define QUERIES_PER_MAPPING 4

enum FakeRecordState {
    FAKE_RECORD_UNUSED,
    FAKE_RECORD_MAPPED
};

// One MemoryAllocate call. The addresses stay reserved until every page is freed.
struct FakeRecord {
    enum FakeRecordState State;
    uintptr_t            Address;
    size_t               Length;
    int                  Clones;
    bool                 Freed[RECORD_PAGES];
};

extern void* HostReserve(size_t length);
extern void  HostSetAccess(void* address, size_t length, int accessible);

static uintptr_t         g_memory;
static struct FakeRecord g_records[RECORD_LIMIT];
static uintptr_t         g_nextAddress;    // Address of the next mapping, or 0 for a free slot
static int               g_allocateCalls;
static int               g_freeCalls;
static int               g_queryCalls;
static int               g_failedQuery;    // Number of the query that fails, or 0 for none

errno_t*
__errno(void)
{
    static errno_t value;
    return &value;
}

static uintptr_t
__Slot(
    _In_ int index)
{
    return g_memory + (uintptr_t)index * SLOT_SIZE;
}

static struct FakeRecord*
__FindRecord(
    _In_ uintptr_t address)
{
    for (int i = 0; i < RECORD_LIMIT; i++) {
        struct FakeRecord* record = &g_records[i];
        if (record->State == FAKE_RECORD_MAPPED &&
            address >= record->Address && address - record->Address < record->Length) {
            return record;
        }
    }
    return NULL;
}

static bool
__IsRangeUnused(
    _In_ uintptr_t address,
    _In_ size_t    length)
{
    for (size_t offset = 0; offset < length; offset += PAGE) {
        if (__FindRecord(address + offset) != NULL) {
            return false;
        }
    }
    return true;
}

static int
__CountRecords(void)
{
    int count = 0;
    for (int i = 0; i < RECORD_LIMIT; i++) {
        count += g_records[i].State == FAKE_RECORD_MAPPED;
    }
    return count;
}

static size_t
__CountMappedPages(
    _In_ const struct FakeRecord* record)
{
    size_t count = 0;
    for (size_t i = 0; i < record->Length / PAGE; i++) {
        count += !record->Freed[i];
    }
    return count;
}

static size_t
__CountMappedBytes(void)
{
    size_t count = 0;
    for (int i = 0; i < RECORD_LIMIT; i++) {
        if (g_records[i].State == FAKE_RECORD_MAPPED) {
            count += __CountMappedPages(&g_records[i]);
        }
    }
    return count * PAGE;
}

oserr_t
MemoryAllocate(
    _In_  void*        Hint,
    _In_  size_t       Length,
    _In_  unsigned int Flags,
    _Out_ void**       MemoryOut)
{
    struct FakeRecord* record = NULL;
    uintptr_t          address = g_nextAddress;

    CHECK(Hint == NULL);
    CHECK(Flags == (MEMORY_COMMIT | MEMORY_CLEAN | MEMORY_READ | MEMORY_WRITE));
    CHECK(Length != 0 && Length % PAGE == 0 && Length <= SLOT_SIZE);

    g_allocateCalls++;
    g_nextAddress = 0;
    for (int i = 0; i < SLOT_COUNT && address == 0; i++) {
        if (__IsRangeUnused(__Slot(i), SLOT_SIZE)) {
            address = __Slot(i);
        }
    }
    CHECK(address != 0);
    CHECK(__IsRangeUnused(address, Length));

    for (int i = 0; i < RECORD_LIMIT && record == NULL; i++) {
        if (g_records[i].State == FAKE_RECORD_UNUSED) {
            record = &g_records[i];
        }
    }
    CHECK(record != NULL);

    memset(record, 0, sizeof(struct FakeRecord));
    record->State = FAKE_RECORD_MAPPED;
    record->Address = address;
    record->Length = Length;
    HostSetAccess((void*)address, Length, 1);
    memset((void*)address, 0, Length);
    *MemoryOut = (void*)address;
    return OS_EOK;
}

oserr_t
MemoryFree(
    _In_ void*  Memory,
    _In_ size_t Length)
{
    uintptr_t          address = (uintptr_t)Memory;
    struct FakeRecord* record;
    size_t             first;

    g_freeCalls++;
    if (Memory == NULL || Length == 0) {
        return OS_EINVALPARAMS;
    }

    CHECK(address % PAGE == 0 && Length % PAGE == 0);
    record = __FindRecord(address);
    if (record == NULL) {
        return OS_ENOENT;
    }
    if (Length > record->Length - (address - record->Address)) {
        return OS_EINVALPARAMS;
    }
    if (record->Clones != 0) {
        return OS_ELINKS;
    }

    first = (address - record->Address) / PAGE;
    for (size_t i = first; i < first + Length / PAGE; i++) {
        // The kernel stops at a page that has no page table entry.
        if (record->Freed[i]) {
            return OS_ENOENT;
        }
        record->Freed[i] = true;
        HostSetAccess((void*)(record->Address + i * PAGE), PAGE, 0);
    }
    if (__CountMappedPages(record) != 0) {
        return OS_EINCOMPLETE;
    }
    record->State = FAKE_RECORD_UNUSED;
    return OS_EOK;
}

oserr_t
MemoryQueryAllocation(
    _In_ void*                 Memory,
    _In_ OSMemoryDescriptor_t* DescriptorOut)
{
    uintptr_t          address = (uintptr_t)Memory;
    struct FakeRecord* record;

    g_queryCalls++;
    CHECK(Memory != NULL && DescriptorOut != NULL);
    record = __FindRecord(address);
    if (record == NULL) {
        // The kernel promises nothing about the descriptor of a failed query. Fill
        // in a mapping of one page, so that only the status tells the caller.
        DescriptorOut->SHMTag = UUID_INVALID;
        DescriptorOut->StartAddress = address - address % PAGE;
        DescriptorOut->AllocationSize = PAGE;
        DescriptorOut->Attributes = MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE;
        return OS_ENOENT;
    }

    DescriptorOut->SHMTag = UUID_INVALID;
    DescriptorOut->StartAddress = record->Address;
    DescriptorOut->AllocationSize = record->Length;
    DescriptorOut->Attributes = MEMORY_COMMIT | MEMORY_READ | MEMORY_WRITE;
    if (record->Freed[(address - record->Address) / PAGE]) {
        DescriptorOut->AllocationSize = 0;
    }
    // The descriptor of this failure is the one of the real mapping.
    if (g_queryCalls == g_failedQuery) {
        return OS_EUNKNOWN;
    }
    return OS_EOK;
}

// Allocates memory and writes all of it. A freed page in it ends the test.
static char*
__Allocate(
    _In_ size_t size)
{
    char* memory = dlmalloc(size);
    CHECK(memory != NULL);
    memset(memory, 0xA5, size);
    return memory;
}

// Allocates a chunk that malloc needs a new mapping for. The mapping is placed
// at the given address.
static char*
__AllocateAt(
    _In_ uintptr_t address)
{
    int   calls = g_allocateCalls;
    char* memory;

    g_nextAddress = address;
    memory = __Allocate(CHUNK_SIZE);
    CHECK(g_allocateCalls == calls + 1);
    CHECK(__FindRecord(address)->Address == address);
    CHECK(__FindRecord(address)->Length == MAPPING_SIZE);
    return memory;
}

// Maps memory at the given address through the function that malloc uses.
static char*
__MapAt(
    _In_ uintptr_t address,
    _In_ size_t    pages)
{
    void* memory;

    g_nextAddress = address;
    memory = mosmmap(pages * PAGE);
    CHECK(memory == (void*)address);
    return memory;
}

// Every page that malloc counts must be mapped, and no other page may be.
static void
__CheckFootprint(
    _In_ size_t expected)
{
    CHECK(dlmalloc_footprint() == expected);
    CHECK(__CountMappedBytes() == expected);
}

// malloc never gives its last segment back. Free it here, check that the kernel
// has nothing left, and let the next scenario start with an empty malloc.
static void
__EndScenario(void)
{
    if (gm->seg.size != 0) {
        CHECK(gm->seg.next == NULL);
        CHECK(mosmunmap(gm->seg.base, gm->seg.size) == 0);
    }
    CHECK(__CountRecords() == 0);
    CHECK(__CountMappedBytes() == 0);

    memset(gm, 0, sizeof(*gm));
    memset(&mparams, 0, sizeof(mparams));
    g_allocateCalls = 0;
    g_freeCalls = 0;
    g_queryCalls = 0;
    g_failedQuery = 0;
}

// A segment made of the given number of mappings goes back completely.
static void
__TestReleaseSegment(
    _In_ int mappings)
{
    char* chunks[3];
    char* last;

    for (int i = 0; i < mappings; i++) {
        chunks[i] = __AllocateAt(__Slot(0) + (uintptr_t)i * MAPPING_SIZE);
    }
    CHECK(gm->seg.base == (char*)__Slot(0));
    CHECK(gm->seg.size == (size_t)mappings * MAPPING_SIZE);

    // malloc only releases a segment that is not its newest one.
    last = __AllocateAt(__Slot(1));
    for (int i = 0; i < mappings; i++) {
        dlfree(chunks[i]);
    }
    CHECK(g_freeCalls == 0);
    CHECK(dlmalloc_trim(0) == 1);
    CHECK(g_freeCalls == mappings);
    CHECK(__CountRecords() == 1);
    __CheckFootprint(MAPPING_SIZE);

    dlfree(last);
    __EndScenario();
}

// The second mapping lies in front of the first one.
static void
__TestReleasePrependedSegment(void)
{
    char* chunks[2];
    char* last;

    chunks[0] = __AllocateAt(__Slot(0) + MAPPING_SIZE);
    chunks[1] = __AllocateAt(__Slot(0));
    CHECK(gm->seg.base == (char*)__Slot(0));
    CHECK(gm->seg.size == 2 * MAPPING_SIZE);

    last = __AllocateAt(__Slot(1));
    dlfree(chunks[0]);
    dlfree(chunks[1]);
    CHECK(dlmalloc_trim(0) == 1);
    CHECK(g_freeCalls == 2);
    CHECK(__CountRecords() == 1);
    __CheckFootprint(MAPPING_SIZE);

    dlfree(last);
    __EndScenario();
}

// A trim frees the end of the only mapping. What is left stays usable and goes
// back later, together with the reserved addresses.
static void
__TestTrimInsideMapping(void)
{
    char* chunk;
    char* rest;
    char* last;

    dlfree(__AllocateAt(__Slot(0)));
    __CheckFootprint(MAPPING_SIZE);
    CHECK(dlmalloc_trim(0) == 1);
    CHECK(g_freeCalls == 1);
    __CheckFootprint(GRANULE);

    // The first chunk fits in what is left. The second one needs a new mapping.
    rest = __Allocate(GRANULE / 2);
    CHECK(g_allocateCalls == 1);
    chunk = __AllocateAt(__Slot(1));
    last = __AllocateAt(__Slot(2));
    dlfree(rest);
    dlfree(chunk);
    CHECK(g_freeCalls == 1);
    CHECK(dlmalloc_trim(0) == 1);
    CHECK(g_freeCalls == 3);
    CHECK(__FindRecord(__Slot(0)) == NULL);
    CHECK(__FindRecord(__Slot(1)) == NULL);
    __CheckFootprint(MAPPING_SIZE);

    dlfree(last);
    __EndScenario();
}

// A trim ends in the segment of three mappings, at the given number of bytes
// that malloc keeps. Everything behind that goes, and the rest goes later.
static void
__TestTrimJoinedSegment(
    _In_ size_t kept,
    _In_ int    trimCalls,
    _In_ int    recordsLeft)
{
    char* chunks[3];
    char* last;

    for (int i = 0; i < 3; i++) {
        chunks[i] = __AllocateAt(__Slot(0) + (uintptr_t)i * MAPPING_SIZE);
    }
    for (int i = 0; i < 3; i++) {
        dlfree(chunks[i]);
    }

    // malloc keeps the pad and rounds up to whole granules.
    CHECK(dlmalloc_trim(kept - GRANULE / 2) == 1);
    CHECK(g_freeCalls == trimCalls);
    CHECK(__CountRecords() == recordsLeft);
    CHECK(gm->seg.size == kept);
    __CheckFootprint(kept);

    // Use what is left up to its end, without a new mapping.
    chunks[0] = __Allocate(kept - GRANULE);
    chunks[1] = __Allocate(GRANULE / 2);
    CHECK(g_allocateCalls == 3);

    last = __AllocateAt(__Slot(1));
    dlfree(chunks[0]);
    dlfree(chunks[1]);
    CHECK(dlmalloc_trim(0) == 1);
    CHECK(g_freeCalls == trimCalls + recordsLeft);
    CHECK(__CountRecords() == 1);
    __CheckFootprint(MAPPING_SIZE);

    dlfree(last);
    __EndScenario();
}

// free trims on its own when more than 2 MiB at the end of the heap are unused.
static void
__TestTrimFromFree(void)
{
    char* chunks[10];

    for (int i = 0; i < 10; i++) {
        g_nextAddress = __Slot(0) + (uintptr_t)i * MAPPING_SIZE;
        chunks[i] = __Allocate(250 * KB);
    }
    CHECK(g_allocateCalls == 10);
    CHECK(gm->seg.size == 10 * MAPPING_SIZE);
    for (int i = 9; i >= 0; i--) {
        dlfree(chunks[i]);
    }
    CHECK(g_freeCalls != 0);
    CHECK(gm->seg.size < 2 * 1024 * KB);
    __CheckFootprint(gm->seg.size);

    chunks[0] = __Allocate(CHUNK_SIZE);
    dlfree(chunks[0]);
    __EndScenario();
}

// A chunk of 256 KiB or more has a mapping of its own.
static void
__TestLargeChunk(void)
{
    char* small = __AllocateAt(__Slot(0));
    char* large;
    void* array[1];

    large = __Allocate(LARGE_SIZE);
    CHECK(g_allocateCalls == 2 && __CountRecords() == 2);
    dlfree(large);
    CHECK(g_freeCalls == 1 && __CountRecords() == 1);
    __CheckFootprint(MAPPING_SIZE);

    // The aligned chunk starts further inside its mapping.
    large = dlmemalign(GRANULE, LARGE_SIZE);
    CHECK(large != NULL && (uintptr_t)large % GRANULE == 0);
    memset(large, 0xA5, LARGE_SIZE);
    dlfree(large);
    CHECK(g_freeCalls == 2 && __CountRecords() == 1);
    __CheckFootprint(MAPPING_SIZE);

    // Without mremap a new size means a new mapping and a copy, larger or smaller.
    large = __Allocate(LARGE_SIZE);
    large = dlrealloc(large, 2 * LARGE_SIZE);
    CHECK(large != NULL && (large[LARGE_SIZE - 1] & 0xFF) == 0xA5);
    CHECK(g_freeCalls == 3 && __CountRecords() == 2);
    large = dlrealloc(large, LARGE_SIZE / 2);
    CHECK(large != NULL && (large[LARGE_SIZE / 2 - 1] & 0xFF) == 0xA5);
    CHECK(g_freeCalls == 4 && __CountRecords() == 2);

    array[0] = large;
    CHECK(dlbulk_free(array, 1) == 0);
    CHECK(g_freeCalls == 5 && __CountRecords() == 1);
    __CheckFootprint(MAPPING_SIZE);

    dlfree(small);
    __EndScenario();
}

// The kernel refuses to free a mapping that has a clone. malloc keeps using it
// and frees it when the clone is gone.
static void
__TestRefusedTrim(void)
{
    dlfree(__AllocateAt(__Slot(0)));
    __FindRecord(__Slot(0))->Clones = 1;
    CHECK(dlmalloc_trim(0) == 0);
    CHECK(g_freeCalls == 1);
    __CheckFootprint(MAPPING_SIZE);

    dlfree(__Allocate(CHUNK_SIZE));
    CHECK(g_allocateCalls == 1);
    __FindRecord(__Slot(0))->Clones = 0;
    CHECK(dlmalloc_trim(0) == 1);
    __CheckFootprint(GRANULE);
    __EndScenario();
}

// The clone of a refused mapping goes away. malloc has forgotten the mapping, so
// every page of it must still be there, and the test frees it.
static void
__FreeRefusedMapping(
    _In_ uintptr_t address)
{
    struct FakeRecord* record = __FindRecord(address);

    CHECK(record != NULL && record->Address == address);
    CHECK(__CountMappedPages(record) == MAPPING_SIZE / PAGE);
    record->Clones = 0;
    CHECK(MemoryFree((void*)address, MAPPING_SIZE) == OS_EOK);
}

// The second mapping of an unused segment is refused after the first one is gone.
// malloc must forget the whole segment.
static void
__TestRefusedInSegment(void)
{
    char* chunks[2];
    char* last;

    chunks[0] = __AllocateAt(__Slot(0));
    chunks[1] = __AllocateAt(__Slot(0) + MAPPING_SIZE);
    last = __AllocateAt(__Slot(1));
    dlfree(chunks[0]);
    dlfree(chunks[1]);

    __FindRecord(__Slot(0) + MAPPING_SIZE)->Clones = 1;
    CHECK(dlmalloc_trim(0) == 1);
    CHECK(g_freeCalls == 2);
    CHECK(__FindRecord(__Slot(0)) == NULL);
    CHECK(gm->seg.base == (char*)__Slot(1) && gm->seg.next == NULL);
    CHECK(dlmalloc_footprint() == MAPPING_SIZE);

    // Nothing of the old segment may be handed out again.
    chunks[0] = __AllocateAt(__Slot(2));
    CHECK(dlmalloc_trim(0) == 0);
    CHECK(g_freeCalls == 2);
    dlfree(last);
    CHECK(dlmalloc_trim(0) == 1);
    dlfree(chunks[0]);

    __FreeRefusedMapping(__Slot(0) + MAPPING_SIZE);
    __EndScenario();
}

// The same for a trim that starts inside the first mapping. The end of the
// segment is now where the trim started.
static void
__TestRefusedInTrim(void)
{
    char* chunks[2];
    char* last;

    chunks[0] = __AllocateAt(__Slot(0));
    chunks[1] = __AllocateAt(__Slot(0) + MAPPING_SIZE);
    dlfree(chunks[1]);
    dlfree(chunks[0]);

    __FindRecord(__Slot(0) + MAPPING_SIZE)->Clones = 1;
    CHECK(dlmalloc_trim(0) == 1);
    CHECK(g_freeCalls == 2);
    CHECK(gm->seg.base == (char*)__Slot(0) && gm->seg.size == GRANULE);
    CHECK(dlmalloc_footprint() == GRANULE);
    CHECK(__CountMappedPages(__FindRecord(__Slot(0))) == GRANULE / PAGE);

    // The chunk that filled the old segment needs a new mapping now.
    chunks[0] = __Allocate(GRANULE / 2);
    CHECK(g_allocateCalls == 2);
    last = __AllocateAt(__Slot(1));
    dlfree(chunks[0]);
    CHECK(dlmalloc_trim(0) == 1);
    CHECK(__FindRecord(__Slot(0)) == NULL);
    dlfree(last);

    __FreeRefusedMapping(__Slot(0) + MAPPING_SIZE);
    __EndScenario();
}

// The check refuses a range before anything is freed.
static void
__TestCheckedRange(void)
{
    char* first = __MapAt(__Slot(0), 8);
    char* second = __MapAt(__Slot(0) + 9 * PAGE, 4);
    int   calls;

    // One page between the two mappings belongs to neither of them.
    CHECK(mosmunmap(first, 13 * PAGE) == -1);
    CHECK(mosmunmap(first, 9 * PAGE) == -1);
    CHECK(mosmunmap(first + 8 * PAGE, 5 * PAGE) == -1);
    CHECK(g_freeCalls == 0);
    CHECK(__CountMappedBytes() == 12 * PAGE);
    CHECK(mosmunmap(second, 4 * PAGE) == 0);

    // The end of the first mapping is already freed, and the next one follows it.
    second = __MapAt(__Slot(0) + 8 * PAGE, 4);
    CHECK(MemoryFree(first + 6 * PAGE, 2 * PAGE) == OS_EINCOMPLETE);
    calls = g_freeCalls;
    CHECK(mosmunmap(first, 8 * PAGE) == -1);
    CHECK(mosmunmap(first, 12 * PAGE) == -1);
    CHECK(mosmunmap(first + 6 * PAGE, 2 * PAGE) == -1);
    CHECK(mosmunmap(first + 7 * PAGE, 5 * PAGE) == -1);
    CHECK(g_freeCalls == calls);
    CHECK(__CountMappedBytes() == 10 * PAGE);

    // The pages that are left can still go.
    CHECK(mosmunmap(first, 6 * PAGE) == 0);
    CHECK(mosmunmap(second, 4 * PAGE) == 0);
    __EndScenario();
}

// Any query of a range in one mapping can fail, in the check and in the walk. The
// range is then refused by the status alone, and nothing is freed.
static void
__TestFailedQuery(void)
{
    char* memory = __MapAt(__Slot(0), 8);

    for (int i = 1; i <= QUERIES_PER_MAPPING; i++) {
        g_queryCalls = 0;
        g_failedQuery = i;
        CHECK(mosmunmap(memory, 8 * PAGE) == -1);
        CHECK(g_queryCalls == i);
        CHECK(g_freeCalls == 0);
        CHECK(__CountMappedBytes() == 8 * PAGE);
    }

    g_failedQuery = 0;
    CHECK(mosmunmap(memory, 8 * PAGE) == 0);
    __EndScenario();
}

// The number of system calls depends on the number of mappings only.
static void
__TestCallCount(
    _In_ size_t pages)
{
    char* memory = __MapAt(__Slot(0), pages);

    __MapAt(__Slot(0) + pages * PAGE, 1);
    __MapAt(__Slot(0) + (pages + 1) * PAGE, pages);

    CHECK(mosmunmap(memory, (2 * pages + 1) * PAGE) == 0);
    CHECK(g_queryCalls <= 3 * QUERIES_PER_MAPPING);
    CHECK(g_freeCalls == 3);
    __EndScenario();
}

// A range can start and end inside a mapping. Only its own pages are freed.
static void
__TestPartsOfMappings(void)
{
    char* memory = __MapAt(__Slot(0), 8);

    __MapAt(__Slot(0) + 8 * PAGE, 8);
    __MapAt(__Slot(0) + 16 * PAGE, 8);
    memset(memory, 1, 24 * PAGE);

    CHECK(mosmunmap(memory + 2 * PAGE, 16 * PAGE) == 0);
    CHECK(g_freeCalls == 3);
    CHECK(__CountRecords() == 2);
    CHECK(__CountMappedBytes() == 8 * PAGE);
    memset(memory, 2, 2 * PAGE);
    memset(memory + 18 * PAGE, 2, 6 * PAGE);

    CHECK(mosmunmap(memory, 2 * PAGE) == 0);
    CHECK(mosmunmap(memory + 18 * PAGE, 6 * PAGE) == 0);
    CHECK(g_freeCalls == 5);
    __EndScenario();
}

// The kernel refuses a mapping after the check. The range is kept if nothing was
// freed before. Otherwise the walk ends there and the range is given up.
static void
__TestRefusedMapping(void)
{
    char* memory = __MapAt(__Slot(0), 8);

    __MapAt(__Slot(0) + 8 * PAGE, 8);
    __MapAt(__Slot(0) + 16 * PAGE, 8);

    __FindRecord(__Slot(0))->Clones = 1;
    CHECK(mosmunmap(memory, 24 * PAGE) == -1);
    CHECK(g_freeCalls == 1);
    CHECK(__CountMappedBytes() == 24 * PAGE);
    __FindRecord(__Slot(0))->Clones = 0;

    __FindRecord(__Slot(0) + 8 * PAGE)->Clones = 1;
    CHECK(mosmunmap(memory, 24 * PAGE) == 0);
    CHECK(g_freeCalls == 3);
    CHECK(__FindRecord(__Slot(0)) == NULL);
    CHECK(__CountMappedBytes() == 16 * PAGE);
    __FindRecord(__Slot(0) + 8 * PAGE)->Clones = 0;

    CHECK(mosmunmap(memory + 8 * PAGE, 16 * PAGE) == 0);
    __EndScenario();
}

int
main(void)
{
    g_memory = (uintptr_t)HostReserve(SLOT_COUNT * SLOT_SIZE);

    __TestReleaseSegment(1);
    __TestReleaseSegment(2);
    __TestReleaseSegment(3);
    __TestReleasePrependedSegment();
    __TestTrimInsideMapping();
    // Inside the first, the second and the third mapping, and between two.
    __TestTrimJoinedSegment(3 * GRANULE, 3, 1);
    __TestTrimJoinedSegment(5 * GRANULE, 2, 2);
    __TestTrimJoinedSegment(9 * GRANULE, 1, 3);
    __TestTrimJoinedSegment(8 * GRANULE, 1, 2);
    __TestTrimFromFree();
    __TestLargeChunk();
    __TestRefusedTrim();
    __TestRefusedInSegment();
    __TestRefusedInTrim();
    __TestCheckedRange();
    __TestFailedQuery();
    __TestPartsOfMappings();
    __TestCallCount(1);
    __TestCallCount(8);
    __TestCallCount(900);
    __TestRefusedMapping();
    printf("libc malloc unmap tests passed\n");
    return 0;
}
