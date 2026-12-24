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
 * Replays the life of display windows on the device pool of the Raspberry Pi 4
 * with the real allocator (kernel/components/memory.c). The display images of
 * that board come from this pool in one piece each, so the free memory must be
 * in one piece as well.
 *
 * The rules of the replay:
 * - A window has four images of one size.
 * - A window that is made again keeps one image, the picture on the screen. Its
 *   other three are freed. Then the four new images are made one by one.
 * - The old picture is freed after a number of new images. This number is what
 *   decides whether the largest image always finds room, see main.
 * - The blocks of the other drivers are in place for the whole time.
 * - The console image of the system log (services/syslogd) is made after them,
 *   before the first window, and is kept while a window is on the screen.
 */

#include <component/memory.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The runner reads the two pool sizes from boards/rpi/device-pool.c.
#if !defined(TEST_POOL_SIZE) || !defined(TEST_SMALL_POOL_SIZE)
#error "TEST_POOL_SIZE and TEST_SMALL_POOL_SIZE must be defined by the runner"
#endif

#define TEST_PAGE_SIZE     0x1000U
// Where the pool is on a Raspberry Pi 4 with 4 GiB of RAM.
#define TEST_POOL_END      0x3b400000U
#define TEST_WINDOW_IMAGES 4U
#define TEST_NO_IMAGE      TEST_WINDOW_IMAGES
#define TEST_MAX_STATES    1024U
#define TEST_RANDOM_ROUNDS 20000U
#define TEST_RANDOM_SEED   0x20261223U
#define TEST_SD_CHUNKS     4U
// What the pool is sized to leave for the other drivers.
#define TEST_DRIVER_BYTES  (16U * 1024U * 1024U)

struct __ImageSize {
    const char* Name;
    size_t      Bytes;
};

static const struct __ImageSize g_sizes[] = {
    { "1920x1080", 1920U * 1080U * 4U },
    { "2560x1440", 2560U * 1440U * 4U },
    { "3840x2160", 3840U * 2160U * 4U }
};
#define TEST_SIZE_COUNT (sizeof(g_sizes) / sizeof(g_sizes[0]))
#define TEST_SIZE_1080P 0U
#define TEST_SIZE_4K    2U

// Blocks that the drivers of a Raspberry Pi 4 keep, in the order of a boot:
// the message page of the firmware driver, the xHCI tables and rings, the
// tables of the SD host, the V3D page table and scratch page, and the packet
// storage of GENET.
static const size_t g_driverBlocks[] = {
    4096, 4096, 4096, 4096, 4096, 4096, 4096, 4096, 4096, 4096, 4096, 4096, 512,
    4U * 1024U * 1024U, 4096, 51200
};
#define TEST_DRIVER_BLOCK_COUNT (sizeof(g_driverBlocks) / sizeof(g_driverBlocks[0]))

// The pool and everything that is taken from it. Old is the picture that stays
// on the screen while a new window is made.
struct __Pool {
    SystemMemory_t                Memory;
    void*                         Storage;
    size_t                        Length;
    struct SystemMemoryAllocation Drivers[TEST_DRIVER_BLOCK_COUNT];
    struct SystemMemoryAllocation Console;
    struct SystemMemoryAllocation Chunks[TEST_SD_CHUNKS];
    struct SystemMemoryAllocation Images[TEST_WINDOW_IMAGES];
    struct SystemMemoryAllocation Old;
};

// One layout of a window that the search has reached. Parent is the state
// before it, and Shown the image of the parent that stayed on the screen.
struct __State {
    paddr_t      Bases[TEST_WINDOW_IMAGES];
    unsigned int Size;
    unsigned int Shown;
    int          Parent;
    unsigned int Windows;
};

struct __SearchResult {
    unsigned int States;
    unsigned int Steps;
    unsigned int Failures;
    unsigned int ShortestWindows;
};

static struct __State g_states[TEST_MAX_STATES];

void
SpinlockConstruct(
    Spinlock_t* lock)
{
    atomic_init(&lock->Current, 0);
    atomic_init(&lock->Next, 0);
}

void
SpinlockAcquireIrq(
    Spinlock_t* lock)
{
    unsigned int ticket = atomic_fetch_add(&lock->Next, 1);

    assert(atomic_load(&lock->Current) == ticket);
}

void
SpinlockReleaseIrq(
    Spinlock_t* lock)
{
    atomic_fetch_add(&lock->Current, 1);
}

size_t
GetMemorySpacePageSize(void)
{
    return TEST_PAGE_SIZE;
}

static oserr_t
__Take(
    struct __Pool*                 pool,
    size_t                         length,
    struct SystemMemoryAllocation* allocation)
{
    return SystemMemoryAllocateDevice(&pool->Memory, length, TEST_PAGE_SIZE, 0, allocation);
}

// Put the allocator in its state after a boot, with the driver blocks and the
// console image taken.
static void
__PoolBoot(
    struct __Pool* pool,
    size_t         length)
{
    size_t storageSize = MemoryStackCalculateSize(length / TEST_PAGE_SIZE);

    memset(pool, 0, sizeof(*pool));
    pool->Length = length;
    pool->Storage = malloc(storageSize);
    assert(pool->Storage != NULL);
    SystemMemoryConstruct(&pool->Memory, 0, 0, TEST_PAGE_SIZE, 0);
    assert(SystemMemoryInitializeDeviceRegion(
        &pool->Memory, TEST_POOL_END - length, length, false, pool->Storage, storageSize) == OS_EOK);
    for (size_t i = 0; i < TEST_DRIVER_BLOCK_COUNT; i++) {
        assert(__Take(pool, g_driverBlocks[i], &pool->Drivers[i]) == OS_EOK);
    }
    assert(__Take(pool, g_sizes[TEST_SIZE_1080P].Bytes, &pool->Console) == OS_EOK);
}

static void
__FreeImages(
    struct __Pool* pool)
{
    for (unsigned int i = 0; i < TEST_WINDOW_IMAGES; i++) {
        assert(SystemMemoryReleaseAllocation(&pool->Images[i]) == OS_EOK);
    }
}

// Give everything back. The pool must be one free piece again.
static void
__PoolEnd(
    struct __Pool* pool)
{
    __FreeImages(pool);
    assert(SystemMemoryReleaseAllocation(&pool->Old) == OS_EOK);
    for (size_t i = 0; i < TEST_SD_CHUNKS; i++) {
        assert(SystemMemoryReleaseAllocation(&pool->Chunks[i]) == OS_EOK);
    }
    for (size_t i = 0; i < TEST_DRIVER_BLOCK_COUNT; i++) {
        assert(SystemMemoryReleaseAllocation(&pool->Drivers[i]) == OS_EOK);
    }
    assert(SystemMemoryReleaseAllocation(&pool->Console) == OS_EOK);
    assert(pool->Memory.DeviceMemory.Stack.index == 1);
    assert(MemoryStackFreeBlockCount(&pool->Memory.DeviceMemory.Stack) == pool->Length / TEST_PAGE_SIZE);
    free(pool->Storage);
}

// Make a window again. Image shown of the window before it stays until
// keepOldFor new images exist. The first window of a boot has no old picture
// (shown is TEST_NO_IMAGE). Returns how many new images found room.
static unsigned int
__MakeWindow(
    struct __Pool* pool,
    unsigned int   size,
    unsigned int   shown,
    unsigned int   keepOldFor)
{
    if (shown != TEST_NO_IMAGE) {
        assert(pool->Old.Owner == NULL);
        pool->Old = pool->Images[shown];
        memset(&pool->Images[shown], 0, sizeof(pool->Images[shown]));
    }
    __FreeImages(pool);

    for (unsigned int i = 0; i < TEST_WINDOW_IMAGES; i++) {
        oserr_t status;

        if (i == keepOldFor) {
            assert(SystemMemoryReleaseAllocation(&pool->Old) == OS_EOK);
        }
        status = __Take(pool, g_sizes[size].Bytes, &pool->Images[i]);
        if (status != OS_EOK) {
            assert(status == OS_EOOM);
            return i;
        }
    }
    assert(SystemMemoryReleaseAllocation(&pool->Old) == OS_EOK);
    return TEST_WINDOW_IMAGES;
}

// Make the windows that lead to a state, from the boot on.
static void
__ReplayState(
    struct __Pool* pool,
    int            index,
    unsigned int   keepOldFor)
{
    const struct __State* state = &g_states[index];

    if (state->Parent >= 0) {
        __ReplayState(pool, state->Parent, keepOldFor);
    }
    assert(__MakeWindow(pool, state->Size, state->Shown, keepOldFor) == TEST_WINDOW_IMAGES);
    for (unsigned int i = 0; i < TEST_WINDOW_IMAGES; i++) {
        assert(pool->Images[i].PhysicalBase == state->Bases[i]);
    }
}

// Save the layout of the window unless the search already knows it. The blocks
// of the drivers never move, so the layout decides everything that follows.
static void
__SaveState(
    const struct __Pool* pool,
    unsigned int         size,
    unsigned int         shown,
    int                  parent,
    unsigned int*        count)
{
    struct __State* state = &g_states[*count];

    for (unsigned int i = 0; i < *count; i++) {
        bool same = g_states[i].Size == size;

        for (unsigned int j = 0; j < TEST_WINDOW_IMAGES; j++) {
            same = same && g_states[i].Bases[j] == pool->Images[j].PhysicalBase;
        }
        if (same) {
            return;
        }
    }

    assert(*count < TEST_MAX_STATES);
    for (unsigned int j = 0; j < TEST_WINDOW_IMAGES; j++) {
        state->Bases[j] = pool->Images[j].PhysicalBase;
    }
    state->Size = size;
    state->Shown = shown;
    state->Parent = parent;
    state->Windows = parent < 0 ? 1 : g_states[parent].Windows + 1;
    (*count)++;
}

static void
__PrintSequence(
    int index)
{
    const struct __State* state = &g_states[index];

    if (state->Parent >= 0) {
        __PrintSequence(state->Parent);
        printf(", image %u stays on the screen, window of %s", state->Shown + 1, g_sizes[state->Size].Name);
        return;
    }
    printf("  boot, window of %s", g_sizes[state->Size].Name);
}

static void
__PrintRange(
    const struct __Pool* pool,
    const char*          name,
    paddr_t              base,
    size_t               length)
{
    printf("  0x%08llx, page %5llu, %5llu pages (%6.1f MiB): %s\n", (unsigned long long)base,
           (unsigned long long)((base - pool->Memory.DeviceMemory.Base) / TEST_PAGE_SIZE),
           (unsigned long long)(length / TEST_PAGE_SIZE), (double)length / (1024.0 * 1024.0), name);
}

// Print the pool from the lowest address up, with the free pieces.
static void
__PrintLayout(
    const struct __Pool* pool)
{
    paddr_t next = pool->Memory.DeviceMemory.Base;
    paddr_t end = next + pool->Length;

    while (next < end) {
        const struct SystemMemoryAllocation* lowest = NULL;
        const char*                          name = "";

        for (unsigned int i = 0; i < TEST_WINDOW_IMAGES; i++) {
            const struct SystemMemoryAllocation* image = &pool->Images[i];

            if (image->Owner != NULL && image->PhysicalBase >= next &&
                (lowest == NULL || image->PhysicalBase < lowest->PhysicalBase)) {
                lowest = image;
                name = "new image";
            }
        }
        if (pool->Old.Owner != NULL && pool->Old.PhysicalBase >= next &&
            (lowest == NULL || pool->Old.PhysicalBase < lowest->PhysicalBase)) {
            lowest = &pool->Old;
            name = "picture on the screen";
        }
        if (pool->Console.PhysicalBase >= next &&
            (lowest == NULL || pool->Console.PhysicalBase < lowest->PhysicalBase)) {
            lowest = &pool->Console;
            name = "console image";
        }
        for (size_t i = 0; i < TEST_DRIVER_BLOCK_COUNT; i++) {
            const struct SystemMemoryAllocation* block = &pool->Drivers[i];

            if (block->PhysicalBase >= next &&
                (lowest == NULL || block->PhysicalBase < lowest->PhysicalBase)) {
                lowest = block;
                name = "driver block";
            }
        }

        if (lowest == NULL) {
            __PrintRange(pool, "free", next, (size_t)(end - next));
            return;
        }
        if (lowest->PhysicalBase != next) {
            __PrintRange(pool, "free", next, (size_t)(lowest->PhysicalBase - next));
        }
        __PrintRange(pool, name, lowest->PhysicalBase, lowest->Length);
        next = lowest->PhysicalBase + lowest->Length;
    }
}

// The free memory is enough for one more image, so only its pieces are too
// short. A pool that is simply full would be a wrong size of the pool.
static void
__ExpectOnlyInPieces(
    const struct __Pool* pool,
    unsigned int         size)
{
    size_t freeBytes = MemoryStackFreeBlockCount(&pool->Memory.DeviceMemory.Stack) * TEST_PAGE_SIZE;

    assert(freeBytes >= g_sizes[size].Bytes);
}

/**
 * Tries every order of windows. From each layout that can be reached, each of
 * the four images can be the one on the screen, and the next window can have
 * each of the sizes in sizeMask. Shorter sequences come first, so the first
 * failure is one of the shortest.
 */
static struct __SearchResult
__SearchEveryOrder(
    unsigned int sizeMask,
    unsigned int keepOldFor)
{
    struct __SearchResult result = { 0 };
    struct __Pool         pool;

    for (unsigned int size = 0; size < TEST_SIZE_COUNT; size++) {
        if (sizeMask & (1U << size)) {
            __PoolBoot(&pool, TEST_POOL_SIZE);
            assert(__MakeWindow(&pool, size, TEST_NO_IMAGE, keepOldFor) == TEST_WINDOW_IMAGES);
            __SaveState(&pool, size, TEST_NO_IMAGE, -1, &result.States);
            __PoolEnd(&pool);
        }
    }

    for (unsigned int i = 0; i < result.States; i++) {
        for (unsigned int step = 0; step < TEST_WINDOW_IMAGES * TEST_SIZE_COUNT; step++) {
            unsigned int shown = step / TEST_SIZE_COUNT;
            unsigned int size = step % TEST_SIZE_COUNT;
            unsigned int made;

            if (!(sizeMask & (1U << size))) {
                continue;
            }
            result.Steps++;
            __PoolBoot(&pool, TEST_POOL_SIZE);
            __ReplayState(&pool, (int)i, keepOldFor);
            made = __MakeWindow(&pool, size, shown, keepOldFor);
            if (made == TEST_WINDOW_IMAGES) {
                __SaveState(&pool, size, shown, (int)i, &result.States);
            } else {
                __ExpectOnlyInPieces(&pool, size);
                if (result.Failures++ == 0) {
                    result.ShortestWindows = g_states[i].Windows + 1;
                    printf("No room for image %u of a window:\n", made + 1);
                    __PrintSequence((int)i);
                    printf(", image %u stays on the screen, window of %s\n", shown + 1, g_sizes[size].Name);
                    __PrintLayout(&pool);
                }
            }
            __PoolEnd(&pool);
        }
    }
    printf("every order (sizes 0x%x, old picture stays for %u new images): %u layouts, %u windows, %u without room\n",
           sizeMask, keepOldFor, result.States, result.Steps, result.Failures);
    return result;
}

static unsigned int
__Random(
    unsigned int* state)
{
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    return *state;
}

// The large blocks belong at the high end and the small ones at the low end.
static void
__ExpectPlacement(
    const struct __Pool* pool)
{
    paddr_t base = pool->Memory.DeviceMemory.Base;

    for (size_t i = 0; i < TEST_DRIVER_BLOCK_COUNT; i++) {
        if (g_driverBlocks[i] >= 0x100000U) {
            assert(pool->Drivers[i].PhysicalBase + pool->Drivers[i].Length == base + pool->Length);
        } else {
            assert(pool->Drivers[i].PhysicalBase < base + 0x100000U);
        }
    }
    for (size_t i = 0; i < TEST_SD_CHUNKS; i++) {
        assert(pool->Chunks[i].Owner == NULL || pool->Chunks[i].PhysicalBase < base + 0x100000U);
    }
}

/**
 * Many windows in a fixed pseudo random order, while SD transfers take and
 * return their 128 KiB bounce chunks. A window that gets no room is given up:
 * its images are freed and the old picture stays as the only image. Returns
 * the number of those windows.
 */
static unsigned int
__RunRandomOrder(
    unsigned int keepOldFor)
{
    struct __Pool pool;
    unsigned int  random = TEST_RANDOM_SEED;
    unsigned int  shown = TEST_NO_IMAGE;
    unsigned int  failures = 0;

    __PoolBoot(&pool, TEST_POOL_SIZE);
    for (unsigned int round = 0; round < TEST_RANDOM_ROUNDS; round++) {
        unsigned int size = __Random(&random) % TEST_SIZE_COUNT;
        unsigned int chunk = __Random(&random) % TEST_SD_CHUNKS;

        if (pool.Chunks[chunk].Owner != NULL) {
            assert(SystemMemoryReleaseAllocation(&pool.Chunks[chunk]) == OS_EOK);
        } else {
            assert(__Take(&pool, 128U * 1024U, &pool.Chunks[chunk]) == OS_EOK);
        }

        if (__MakeWindow(&pool, size, shown, keepOldFor) == TEST_WINDOW_IMAGES) {
            shown = __Random(&random) % TEST_WINDOW_IMAGES;
        } else {
            __ExpectOnlyInPieces(&pool, size);
            failures++;
            __FreeImages(&pool);
            pool.Images[0] = pool.Old;
            memset(&pool.Old, 0, sizeof(pool.Old));
            shown = 0;
        }
        __ExpectPlacement(&pool);
    }
    __PoolEnd(&pool);
    printf("random order (old picture stays for %u new images): %u windows, %u without room\n",
           keepOldFor, TEST_RANDOM_ROUNDS, failures);
    return failures;
}

// The pool a board gets that has no free region of the full size. A window of
// 1920x1080 can be made again in it when the old picture is freed before the
// fourth new image, which is the rule for clients (see main). With the console
// image there is no room for the old picture next to four new ones. Of
// 3840x2160 only one image fits.
static void
__TestSmallPool(void)
{
    struct __Pool pool;

    __PoolBoot(&pool, TEST_SMALL_POOL_SIZE);
    assert(__MakeWindow(&pool, TEST_SIZE_1080P, TEST_NO_IMAGE, TEST_WINDOW_IMAGES) == TEST_WINDOW_IMAGES);
    for (unsigned int round = 0; round < 64; round++) {
        assert(__MakeWindow(&pool, TEST_SIZE_1080P, round % TEST_WINDOW_IMAGES, TEST_WINDOW_IMAGES - 1) ==
               TEST_WINDOW_IMAGES);
    }
    assert(__MakeWindow(&pool, TEST_SIZE_1080P, 0, TEST_WINDOW_IMAGES) == TEST_WINDOW_IMAGES - 1);
    assert(SystemMemoryReleaseAllocation(&pool.Old) == OS_EOK);
    __FreeImages(&pool);
    assert(__MakeWindow(&pool, TEST_SIZE_4K, TEST_NO_IMAGE, TEST_WINDOW_IMAGES) == 1);
    __PoolEnd(&pool);
}

int
main(void)
{
    const unsigned int    allSizes = (1U << TEST_SIZE_COUNT) - 1;
    struct __SearchResult result;

    // Five of the largest images, the console image and the memory for the other
    // drivers fit next to each other.
    assert(TEST_POOL_SIZE >= (TEST_WINDOW_IMAGES + 1U) * g_sizes[TEST_SIZE_4K].Bytes +
           g_sizes[TEST_SIZE_1080P].Bytes + TEST_DRIVER_BYTES);

    // Windows that never change their size always find room for all four new
    // images next to the old picture.
    for (unsigned int size = 0; size < TEST_SIZE_COUNT; size++) {
        assert(__SearchEveryOrder(1U << size, TEST_WINDOW_IMAGES).Failures == 0);
    }

    // The same for any change between the two smaller sizes.
    assert(__SearchEveryOrder(allSizes & ~(1U << TEST_SIZE_4K), TEST_WINDOW_IMAGES).Failures == 0);

    // Every size, with the old picture freed before the fourth new image, or
    // earlier.
    for (unsigned int keepOldFor = 1; keepOldFor < TEST_WINDOW_IMAGES; keepOldFor++) {
        assert(__SearchEveryOrder(allSizes, keepOldFor).Failures == 0);
        assert(__RunRandomOrder(keepOldFor) == 0);
    }

    // KNOWN GAP: every size, with the old picture on the screen until all four
    // new images are made. The fourth 3840x2160 image can then find no room,
    // as the free memory is in two pieces on both sides of the old picture.
    // The owner decided on 2026-12-23 to leave the pool and its allocator as
    // they are. The rule for clients is: free the old picture before the fourth
    // image of a new window is made. The checks above show that every order
    // finds room then. The two checks below hold the gap as it is. When a
    // change of the pool or its allocator closes it, they fail. Expect no
    // failure here then.
    //
    // Not covered: a graphics context can keep the last buffer of a destroyed
    // window until it is made current again or destroyed. If that buffer is
    // the old picture, its memory stays taken although the display let go of
    // it. If it is another buffer, it is a sixth image, and six 3840x2160
    // images do not fit in 184 MiB.
    result = __SearchEveryOrder(allSizes, TEST_WINDOW_IMAGES);
    assert(result.Failures != 0 && result.ShortestWindows == 3);
    assert(__RunRandomOrder(TEST_WINDOW_IMAGES) != 0);

    __TestSmallPool();
    puts("Device pool replay: passed, with one known gap (see main)");
    return 0;
}
