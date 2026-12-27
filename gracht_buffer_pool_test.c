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
 * Host test for the buffer pool of gracht (librt/libgracht/runtime/buffer_pool.c).
 *
 * The pool is the production code. It is included here, so that a case can read
 * the head of the free list. The runner names another copy of it for a mutation.
 * malloc, calloc and free are wrapped. A case can make an allocation fail, and
 * the memory that is still allocated is counted.
 *
 * The exchange of the head is wrapped as well. A case can run code right before
 * or right after it, as another thread could.
 *
 * Run without arguments to list the cases, or with the name of one to run it.
 */

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "gatomic.h"

static void __RunHook(void (**hook)(void));

static void (*g_beforeExchange)(void);
static void (*g_afterExchange)(void);

#undef atomic_compare_exchange_weak_explicit
#define atomic_compare_exchange_weak_explicit(object, expected, desired, success, failure)             \
    ({                                                                                                 \
        __RunHook(&g_beforeExchange);                                                                  \
        int isExchanged = __c11_atomic_compare_exchange_weak(object, expected, desired, success, failure); \
        __RunHook(&g_afterExchange);                                                                   \
        isExchanged;                                                                                   \
    })

#ifndef POOL_SOURCE
#define POOL_SOURCE "../librt/libgracht/runtime/buffer_pool.c"
#endif
#include POOL_SOURCE

// The pool that most cases use. The size is not a power of two.
#define __BUFFER_SIZE  24
#define __BUFFER_COUNT 5

// The most buffers a pool has here, except in the case with the largest pool.
#define __MAX_BUFFERS 64

// The case with several threads.
#define __THREAD_COUNT  4
#define __THREAD_ROUNDS 400000

// The content of memory that was allocated but not written.
#define __UNWRITTEN_BYTE 0xA5

#define CHECK(expression)                                          \
    do {                                                           \
        if (!(expression)) {                                       \
            printf("line %i: failed: %s\n", __LINE__, #expression); \
            fflush(stdout);                                        \
            _Exit(1);                                              \
        }                                                          \
    } while (0)

struct __Case {
    const char* Name;
    void      (*Run)(void);
};

// Allocations that succeed before one fails, or -1 when none fails.
static int g_allocationsLeft = -1;

// Allocations that were not freed.
static int g_allocationCount;

// What the hooks work on.
static struct gracht_buffer_pool* g_pool;
static void*                      g_hookBuffers[__MAX_BUFFERS];

// Memory for the pools that do not allocate their own. The bytes around it belong
// to no pool.
static _Alignas(16) uint8_t g_memory[__BUFFER_SIZE * (__BUFFER_COUNT + 2)];
static uint8_t* const       g_storage = &g_memory[__BUFFER_SIZE];

void* __real_malloc(size_t size);
void* __real_calloc(size_t count, size_t size);
void  __real_free(void* memory);

static int
__IsMemoryGone(void)
{
    if (g_allocationsLeft < 0) {
        return 0;
    }

    // Only one allocation fails, so that no later failure hides that it was missed.
    g_allocationsLeft--;
    return g_allocationsLeft < 0;
}

void*
__wrap_malloc(
    size_t size)
{
    void* memory;

    if (__IsMemoryGone()) {
        return NULL;
    }

    memory = __real_malloc(size);
    CHECK(memory != NULL);
    memset(memory, __UNWRITTEN_BYTE, size);
    g_allocationCount++;
    return memory;
}

void*
__wrap_calloc(
    size_t count,
    size_t size)
{
    void* memory;

    if (__IsMemoryGone()) {
        return NULL;
    }

    memory = __real_calloc(count, size);
    CHECK(memory != NULL);
    g_allocationCount++;
    return memory;
}

void
__wrap_free(
    void* memory)
{
    if (memory != NULL) {
        g_allocationCount--;
    }
    __real_free(memory);
}

// Runs a hook once. The hook can use the pool, as it is removed first.
static void
__RunHook(
    void (**hook)(void))
{
    void (*function)(void) = *hook;

    if (function != NULL) {
        *hook = NULL;
        function();
    }
}

static uint32_t
__TakeCount(
    struct gracht_buffer_pool* pool)
{
    return (uint32_t)(atomic_load(&pool->head) >> 32);
}

// Creates the pool that most cases use, in g_storage.
static struct gracht_buffer_pool*
__CreatePool(void)
{
    struct gracht_buffer_pool* pool = NULL;

    CHECK(gracht_buffer_pool_create_with_storage(__BUFFER_SIZE, __BUFFER_COUNT, g_storage, &pool) == 0);
    CHECK(pool != NULL);
    return pool;
}

// Takes every buffer. Each one must come out exactly once, and then NULL.
static void
__TakeAll(
    struct gracht_buffer_pool* pool,
    uint8_t*                   storage,
    size_t                     size,
    int                        count,
    void**                     buffers)
{
    int isTaken[__MAX_BUFFERS] = { 0 };

    for (int i = 0; i < count; i++) {
        size_t offset;

        buffers[i] = gracht_buffer_pool_acquire(pool);
        CHECK(buffers[i] != NULL);
        CHECK((uint8_t*)buffers[i] >= storage);
        offset = (size_t)((uint8_t*)buffers[i] - storage);
        CHECK(offset < size * (size_t)count);
        CHECK(offset % size == 0);
        CHECK(!isTaken[offset / size]);
        isTaken[offset / size] = 1;
    }
    CHECK(gracht_buffer_pool_acquire(pool) == NULL);
    CHECK(gracht_buffer_pool_acquire(pool) == NULL);
}

static void
__TakeAllAndDestroy(
    struct gracht_buffer_pool* pool)
{
    void* buffers[__BUFFER_COUNT];

    __TakeAll(pool, g_storage, __BUFFER_SIZE, __BUFFER_COUNT, buffers);
    gracht_buffer_pool_destroy(pool);
    CHECK(g_allocationCount == 0);
}

// Takes all buffers, returns them in another order and takes them again. The pool
// never writes to a buffer.
static void
__TestCycles(void)
{
    static const struct {
        size_t Size;
        int    Count;
    } pools[] = { { 1, 1 }, { 1, 7 }, { 24, 5 }, { 40, 2 }, { 2560, __MAX_BUFFERS } };

    for (size_t i = 0; i < sizeof(pools) / sizeof(pools[0]); i++) {
        struct gracht_buffer_pool* pool  = NULL;
        size_t                     size  = pools[i].Size;
        int                        count = pools[i].Count;
        void*                      buffers[__MAX_BUFFERS];

        CHECK(gracht_buffer_pool_create(size, (size_t)count, &pool) == 0);
        for (int round = 0; round < 4; round++) {
            __TakeAll(pool, pool->storage, size, count, buffers);
            for (int j = 0; j < count; j++) {
                memset(buffers[j], j + 1, size);
            }

            // Return them forwards, backwards, and starting in the middle.
            for (int j = 0; j < count; j++) {
                int k = round == 0 ? j : round == 1 ? count - 1 - j : (j + count / 2) % count;
                CHECK(gracht_buffer_pool_release(pool, buffers[k]) == 1);
            }
            for (int j = 0; j < count; j++) {
                for (size_t k = 0; k < size; k++) {
                    CHECK(((uint8_t*)buffers[j])[k] == j + 1);
                }
            }
        }
        gracht_buffer_pool_destroy(pool);
        CHECK(g_allocationCount == 0);
    }
}

// The buffer that was returned last is the next one out.
static void
__TestLastReturned(void)
{
    struct gracht_buffer_pool* pool = __CreatePool();
    void*                      buffers[__BUFFER_COUNT];

    __TakeAll(pool, g_storage, __BUFFER_SIZE, __BUFFER_COUNT, buffers);
    for (int i = 0; i < __BUFFER_COUNT; i++) {
        CHECK(gracht_buffer_pool_release(pool, buffers[i]) == 1);
        CHECK(gracht_buffer_pool_acquire(pool) == buffers[i]);
        CHECK(gracht_buffer_pool_acquire(pool) == NULL);
        CHECK(gracht_buffer_pool_release(pool, buffers[i]) == 1);
        CHECK(gracht_buffer_pool_acquire(pool) == buffers[i]);
    }
    for (int i = 0; i < __BUFFER_COUNT; i++) {
        CHECK(gracht_buffer_pool_release(pool, buffers[i]) == 1);
    }
    for (int i = __BUFFER_COUNT - 1; i >= 0; i--) {
        CHECK(gracht_buffer_pool_acquire(pool) == buffers[i]);
    }
    gracht_buffer_pool_destroy(pool);
}

// A new pool gives the last buffer of its storage first.
static void
__TestFirstOrder(void)
{
    struct gracht_buffer_pool* pool = __CreatePool();

    for (int i = __BUFFER_COUNT - 1; i >= 0; i--) {
        CHECK(gracht_buffer_pool_acquire(pool) == g_storage + i * __BUFFER_SIZE);
    }
    gracht_buffer_pool_destroy(pool);
}

// The count rises by one for each buffer that is taken, and never else.
static void
__TestTakeCount(void)
{
    struct gracht_buffer_pool* pool  = __CreatePool();
    uint32_t                   count = __TakeCount(pool);
    void*                      buffers[__BUFFER_COUNT];

    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < __BUFFER_COUNT; i++) {
            buffers[i] = gracht_buffer_pool_acquire(pool);
            CHECK(__TakeCount(pool) == ++count);
        }
        CHECK(gracht_buffer_pool_acquire(pool) == NULL);
        CHECK(__TakeCount(pool) == count);
        for (int i = 0; i < __BUFFER_COUNT; i++) {
            CHECK(gracht_buffer_pool_release(pool, buffers[i]) == 1);
            CHECK(__TakeCount(pool) == count);
        }
    }

    // The count uses all of its 32 bits.
    atomic_store(&pool->head, (uint64_t)INT32_MAX << 32 | (uint32_t)atomic_load(&pool->head));
    buffers[0] = gracht_buffer_pool_acquire(pool);
    CHECK(__TakeCount(pool) == (uint32_t)INT32_MAX + 1);
    CHECK(gracht_buffer_pool_release(pool, buffers[0]) == 1);

    // The count starts again at 0 and does not touch the number of the buffer.
    atomic_store(&pool->head, (uint64_t)UINT32_MAX << 32 | (uint32_t)atomic_load(&pool->head));
    buffers[0] = gracht_buffer_pool_acquire(pool);
    CHECK(buffers[0] != NULL);
    CHECK(__TakeCount(pool) == 0);
    CHECK(gracht_buffer_pool_release(pool, buffers[0]) == 1);
    CHECK(__TakeCount(pool) == 0);
    __TakeAllAndDestroy(pool);
}

// An address that is not the start of a buffer changes nothing.
static void
__TestRefused(void)
{
    struct gracht_buffer_pool* pool = __CreatePool();
    uint8_t*                   end  = g_storage + __BUFFER_SIZE * __BUFFER_COUNT;
    uint8_t*                   refused[] = {
        NULL, g_storage - 1, g_storage - __BUFFER_SIZE, end, end + 1, end + __BUFFER_SIZE,
        g_storage + 1, g_storage + __BUFFER_SIZE - 1, g_storage + __BUFFER_SIZE + 8, end - 1
    };
    void*                      buffers[2];
    unsigned int               links[__BUFFER_COUNT];
    uint64_t                   head;

    buffers[0] = gracht_buffer_pool_acquire(pool);
    buffers[1] = gracht_buffer_pool_acquire(pool);
    head       = atomic_load(&pool->head);
    for (int i = 0; i < __BUFFER_COUNT; i++) {
        links[i] = atomic_load(&pool->links[i]);
    }

    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        CHECK(gracht_buffer_pool_release(pool, refused[i]) == 0);
        CHECK(atomic_load(&pool->head) == head);
        for (int j = 0; j < __BUFFER_COUNT; j++) {
            CHECK(atomic_load(&pool->links[j]) == links[j]);
        }
    }
    CHECK(gracht_buffer_pool_release(pool, buffers[0]) == 1);
    CHECK(gracht_buffer_pool_release(pool, buffers[1]) == 1);
    __TakeAllAndDestroy(pool);
}

// Every address inside the storage belongs to the pool, also when a buffer is taken.
static void
__TestOwns(void)
{
    struct gracht_buffer_pool* pool = __CreatePool();
    uint8_t*                   end  = g_storage + __BUFFER_SIZE * __BUFFER_COUNT;

    for (int i = 0; i < 2; i++) {
        CHECK(gracht_buffer_pool_owns(pool, g_storage) == 1);
        CHECK(gracht_buffer_pool_owns(pool, g_storage + 1) == 1);
        CHECK(gracht_buffer_pool_owns(pool, end - 1) == 1);
        CHECK(gracht_buffer_pool_owns(pool, end) == 0);
        CHECK(gracht_buffer_pool_owns(pool, g_storage - 1) == 0);
        CHECK(gracht_buffer_pool_owns(pool, NULL) == 0);
        CHECK(gracht_buffer_pool_owns(NULL, g_storage) == 0);
        CHECK(gracht_buffer_pool_acquire(pool) != NULL);
    }
    gracht_buffer_pool_destroy(pool);
}

// Calls without a pool do nothing.
static void
__TestNoPool(void)
{
    CHECK(gracht_buffer_pool_acquire(NULL) == NULL);
    CHECK(gracht_buffer_pool_release(NULL, g_storage) == 0);
    gracht_buffer_pool_destroy(NULL);
}

// The pool uses the storage it was given and leaves it to the caller.
static void
__TestStorage(void)
{
    struct gracht_buffer_pool* pool    = NULL;
    uint8_t*                   storage = malloc(__BUFFER_SIZE * __BUFFER_COUNT);
    void*                      buffers[__BUFFER_COUNT];

    CHECK(gracht_buffer_pool_create_with_storage(__BUFFER_SIZE, __BUFFER_COUNT, storage, &pool) == 0);
    __TakeAll(pool, storage, __BUFFER_SIZE, __BUFFER_COUNT, buffers);
    gracht_buffer_pool_destroy(pool);
    CHECK(g_allocationCount == 1);
    memset(storage, 0, __BUFFER_SIZE * __BUFFER_COUNT);
    free(storage);

    CHECK(gracht_buffer_pool_create(__BUFFER_SIZE, __BUFFER_COUNT, &pool) == 0);
    gracht_buffer_pool_destroy(pool);
    CHECK(g_allocationCount == 0);
}

static void
__CheckCreateFails(
    size_t size,
    size_t count,
    void*  storage,
    int    error)
{
    struct gracht_buffer_pool* pool = NULL;

    errno = 0;
    if (storage != NULL) {
        CHECK(gracht_buffer_pool_create_with_storage(size, count, storage, &pool) == -1);
    } else {
        CHECK(gracht_buffer_pool_create(size, count, &pool) == -1);
    }
    CHECK(errno == error);
    CHECK(pool == NULL);
    CHECK(g_allocationCount == 0);
}

// Sizes that make no pool, and sizes that do not fit in 32 bits.
static void
__TestCreateRefused(void)
{
    struct gracht_buffer_pool* pool = NULL;

    __CheckCreateFails(0, 4, NULL, EINVAL);
    __CheckCreateFails(16, 0, NULL, EINVAL);
    __CheckCreateFails(0, 4, g_storage, EINVAL);
    __CheckCreateFails(16, 0, g_storage, EINVAL);
    errno = 0;
    CHECK(gracht_buffer_pool_create(16, 4, NULL) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(gracht_buffer_pool_create_with_storage(16, 4, NULL, &pool) == -1 && errno == EINVAL);
    CHECK(pool == NULL);

    __CheckCreateFails(0x10000, 0x10000, g_storage, EOVERFLOW);
    __CheckCreateFails(0x10000, 0x10000, NULL, EOVERFLOW);
    __CheckCreateFails((size_t)1 << 32, 1, g_storage, EOVERFLOW);
    __CheckCreateFails(1, (size_t)1 << 32, g_storage, EOVERFLOW);
    __CheckCreateFails(((size_t)1 << 32) + 16, 1, g_storage, EOVERFLOW);
    __CheckCreateFails(1, ((size_t)1 << 32) + 4, g_storage, EOVERFLOW);
    __CheckCreateFails(SIZE_MAX, 2, g_storage, EOVERFLOW);
    __CheckCreateFails((size_t)1 << 33, (size_t)1 << 31, g_storage, EOVERFLOW);
}

// Each allocation of a create fails once. Nothing may stay allocated.
static void
__TestCreateWithoutMemory(void)
{
    struct gracht_buffer_pool* pool = NULL;

    // The pool, the storage and the links. With storage of the caller there are two.
    for (int i = 0; i < 3; i++) {
        g_allocationsLeft = i;
        __CheckCreateFails(__BUFFER_SIZE, __BUFFER_COUNT, NULL, ENOMEM);
    }
    for (int i = 0; i < 2; i++) {
        g_allocationsLeft = i;
        __CheckCreateFails(__BUFFER_SIZE, __BUFFER_COUNT, g_storage, ENOMEM);
    }

    // One allocation more is enough, so the counts above cover all of them.
    g_allocationsLeft = 3;
    CHECK(gracht_buffer_pool_create(__BUFFER_SIZE, __BUFFER_COUNT, &pool) == 0);
    CHECK(g_allocationsLeft == 0);
    gracht_buffer_pool_destroy(pool);
    g_allocationsLeft = 2;
    pool              = __CreatePool();
    CHECK(g_allocationsLeft == 0);
    g_allocationsLeft = -1;
    __TakeAllAndDestroy(pool);
}

// The largest pool has 4 GiB minus one byte. The buffers are never touched.
static void
__TestLargest(void)
{
    const size_t               size  = 0xFFFF;
    const size_t               count = 0x10001;
    struct gracht_buffer_pool* pool  = NULL;
    uint8_t*                   storage;
    uint8_t*                   last;

    storage = mmap(NULL, size * count, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(storage != MAP_FAILED);
    CHECK(gracht_buffer_pool_create_with_storage(size, count, storage, &pool) == 0);
    last = storage + size * (count - 1);
    CHECK(gracht_buffer_pool_acquire(pool) == last);
    CHECK(gracht_buffer_pool_acquire(pool) == last - size);
    CHECK(gracht_buffer_pool_release(pool, last + 1) == 0);
    CHECK(gracht_buffer_pool_release(pool, last + size) == 0);
    CHECK(gracht_buffer_pool_release(pool, last) == 1);
    CHECK(gracht_buffer_pool_acquire(pool) == last);
    CHECK(gracht_buffer_pool_acquire(pool) == last - 2 * size);
    gracht_buffer_pool_destroy(pool);
    munmap(storage, size * count);
}

// Another thread takes two buffers and returns the first of them only. That buffer
// is first again, but the one behind it is in use now.
static void
__TakeTwoReturnOne(void)
{
    g_hookBuffers[0] = gracht_buffer_pool_acquire(g_pool);
    g_hookBuffers[1] = gracht_buffer_pool_acquire(g_pool);
    CHECK(gracht_buffer_pool_release(g_pool, g_hookBuffers[0]) == 1);
}

static void
__TakeOne(void)
{
    g_hookBuffers[0] = gracht_buffer_pool_acquire(g_pool);
}

static void
__ReturnOne(void)
{
    CHECK(gracht_buffer_pool_release(g_pool, g_hookBuffers[0]) == 1);
}

// Other threads use the pool between the read of the head and the exchange of a take.
static void
__TestChangedTake(void)
{
    void* taken;
    void* buffers[__BUFFER_COUNT];

    // The first buffer is the same again, so only the count shows the change.
    g_pool           = __CreatePool();
    g_beforeExchange = __TakeTwoReturnOne;
    taken            = gracht_buffer_pool_acquire(g_pool);
    CHECK(g_beforeExchange == NULL);
    CHECK(taken == g_hookBuffers[0]);
    CHECK(__TakeCount(g_pool) == 3);
    CHECK(gracht_buffer_pool_release(g_pool, g_hookBuffers[1]) == 1);
    CHECK(gracht_buffer_pool_release(g_pool, taken) == 1);

    // The first buffer is gone.
    g_beforeExchange = __TakeOne;
    taken            = gracht_buffer_pool_acquire(g_pool);
    CHECK(g_beforeExchange == NULL);
    CHECK(taken != NULL && taken != g_hookBuffers[0]);
    CHECK(gracht_buffer_pool_release(g_pool, taken) == 1);

    // Another buffer came in front.
    g_beforeExchange = __ReturnOne;
    taken            = gracht_buffer_pool_acquire(g_pool);
    CHECK(g_beforeExchange == NULL);
    CHECK(taken == g_hookBuffers[0]);
    CHECK(gracht_buffer_pool_release(g_pool, taken) == 1);

    // The last free buffer is gone.
    __TakeAll(g_pool, g_storage, __BUFFER_SIZE, __BUFFER_COUNT, buffers);
    CHECK(gracht_buffer_pool_release(g_pool, buffers[0]) == 1);
    g_beforeExchange = __TakeOne;
    CHECK(gracht_buffer_pool_acquire(g_pool) == NULL);
    CHECK(g_beforeExchange == NULL);
    for (int i = 0; i < __BUFFER_COUNT; i++) {
        CHECK(gracht_buffer_pool_release(g_pool, buffers[i]) == 1);
    }

    // The buffer comes back in front of another one right after the exchange. The
    // link that was read before the exchange still counts.
    g_hookBuffers[0] = gracht_buffer_pool_acquire(g_pool);
    g_afterExchange  = __ReturnOne;
    taken            = gracht_buffer_pool_acquire(g_pool);
    CHECK(g_afterExchange == NULL);
    CHECK(taken != g_hookBuffers[0]);
    CHECK(gracht_buffer_pool_release(g_pool, taken) == 1);
    __TakeAllAndDestroy(g_pool);
}

// Other threads use the pool around the exchange of a return.
static void
__TestChangedReturn(void)
{
    void* first;
    void* second;

    // Another buffer came in front.
    g_pool           = __CreatePool();
    first            = gracht_buffer_pool_acquire(g_pool);
    second           = gracht_buffer_pool_acquire(g_pool);
    g_hookBuffers[0] = second;
    g_beforeExchange = __ReturnOne;
    CHECK(gracht_buffer_pool_release(g_pool, first) == 1);
    CHECK(g_beforeExchange == NULL);
    CHECK(gracht_buffer_pool_acquire(g_pool) == first);
    CHECK(gracht_buffer_pool_acquire(g_pool) == second);

    // The first buffer is gone, and the count has changed with it.
    g_beforeExchange = __TakeOne;
    CHECK(gracht_buffer_pool_release(g_pool, first) == 1);
    CHECK(g_beforeExchange == NULL);
    CHECK(__TakeCount(g_pool) == 5);
    CHECK(gracht_buffer_pool_release(g_pool, g_hookBuffers[0]) == 1);

    // The buffer is taken again right after the exchange. Its link must be stored
    // by then, as the take reads it.
    g_afterExchange = __TakeTwoReturnOne;
    CHECK(gracht_buffer_pool_release(g_pool, second) == 1);
    CHECK(g_afterExchange == NULL);
    CHECK(g_hookBuffers[0] == second);
    CHECK(g_hookBuffers[1] != second);
    CHECK(gracht_buffer_pool_release(g_pool, g_hookBuffers[1]) == 1);
    __TakeAllAndDestroy(g_pool);
}

struct __ThreadContext {
    struct gracht_buffer_pool* Pool;
    pthread_barrier_t*         Start;
    unsigned int               Seed;
};

// The start of a buffer in the case with several threads.
struct __MarkedBuffer {
    atomic_uint  Mark;
    unsigned int Values[15];
};

static void*
__RunThread(
    void* argument)
{
    struct __ThreadContext* context = argument;
    unsigned int            value   = context->Seed;

    pthread_barrier_wait(context->Start);
    for (int i = 0; i < __THREAD_ROUNDS; i++) {
        struct __MarkedBuffer* buffer = gracht_buffer_pool_acquire(context->Pool);

        // There are more buffers than threads.
        CHECK(buffer != NULL);
        CHECK(atomic_exchange_explicit(&buffer->Mark, 1, memory_order_relaxed) == 0);

        // The values are not atomic, so a second user of the buffer is a data race.
        for (int j = 0; j < 4; j++) {
            value                  = value * 1103515245 + 12345;
            buffer->Values[j * 4] += value;
        }
        CHECK(atomic_exchange_explicit(&buffer->Mark, 0, memory_order_relaxed) == 1);
        CHECK(gracht_buffer_pool_release(context->Pool, buffer) == 1);
    }
    return NULL;
}

// Several threads take and return buffers. No buffer has two users, and none is
// lost or doubled at the end.
static void
__TestThreads(void)
{
    struct gracht_buffer_pool* pool = NULL;
    struct __ThreadContext     contexts[__THREAD_COUNT];
    pthread_t                  threads[__THREAD_COUNT];
    pthread_barrier_t          start;
    uint8_t*                   storage;
    void*                      buffers[__MAX_BUFFERS];

    storage = calloc(__MAX_BUFFERS, sizeof(struct __MarkedBuffer));
    CHECK(gracht_buffer_pool_create_with_storage(sizeof(struct __MarkedBuffer), __MAX_BUFFERS, storage, &pool) == 0);
    CHECK(pthread_barrier_init(&start, NULL, __THREAD_COUNT) == 0);
    for (unsigned int i = 0; i < __THREAD_COUNT; i++) {
        contexts[i] = (struct __ThreadContext) { pool, &start, i };
        CHECK(pthread_create(&threads[i], NULL, __RunThread, &contexts[i]) == 0);
    }
    for (int i = 0; i < __THREAD_COUNT; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    pthread_barrier_destroy(&start);

    CHECK(__TakeCount(pool) == __THREAD_COUNT * __THREAD_ROUNDS);
    __TakeAll(pool, storage, sizeof(struct __MarkedBuffer), __MAX_BUFFERS, buffers);
    gracht_buffer_pool_destroy(pool);
    free(storage);
    CHECK(g_allocationCount == 0);
}

static const struct __Case g_cases[] = {
    { "cycles",                __TestCycles },
    { "last-returned",         __TestLastReturned },
    { "first-order",           __TestFirstOrder },
    { "take-count",            __TestTakeCount },
    { "refused",               __TestRefused },
    { "owns",                  __TestOwns },
    { "no-pool",               __TestNoPool },
    { "storage",               __TestStorage },
    { "create-refused",        __TestCreateRefused },
    { "create-without-memory", __TestCreateWithoutMemory },
    { "largest",               __TestLargest },
    { "changed-take",          __TestChangedTake },
    { "changed-return",        __TestChangedReturn },
    { "threads",               __TestThreads }
};

int
main(
    int    argc,
    char** argv)
{
    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_cases[i].Run();
            return 0;
        }
    }
    return argc < 2 ? 0 : 2;
}
