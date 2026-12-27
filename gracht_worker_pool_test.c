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
 * Host test for the worker threads of a gracht server on other systems than Vali
 * (librt/libgracht/runtime/dispatch_generic.c), and for the queue of their messages
 * (queue.c).
 *
 * The workers are the production code with real threads. The source is included here, so
 * that the calls to the thread layer go to the test first. The runner names another copy
 * of it for a mutation. The functions of the server that a worker calls are models. They
 * count what happens to each message.
 *
 * A case can hold a worker back until its shutdown was requested, hold it inside a
 * handler, end a wait without a signal, and make a call or an allocation fail. No case
 * depends on a sleep. A wait of the test that takes too long fails a check.
 *
 * Run without arguments to list the cases, or with the name of one to run it.
 */

#include <errno.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include "gracht/types.h"
#include "logging.h"
#include "queue.h"
#include "thread_api.h"

static int  __TestThreadCreate(thrd_t* thread, int (*function)(void*), void* argument);
static int  __TestThreadJoin(thrd_t thread, int* exitCode);
static int  __TestLockInit(mtx_t* mutex);
static int  __TestLockDestroy(mtx_t* mutex);
static int  __TestLock(mtx_t* mutex);
static int  __TestUnlock(mtx_t* mutex);
static int  __TestSignalInit(cnd_t* condition);
static int  __TestSignalDestroy(cnd_t* condition);
static int  __TestWait(cnd_t* condition, mtx_t* mutex);
static int  __TestSignal(cnd_t* condition);
static int  __TestBroadcast(cnd_t* condition);
static void __TestLog(const char* format, ...) __attribute__((format(printf, 1, 2)));

#undef mtx_init
#undef mtx_destroy
#undef mtx_lock
#undef mtx_unlock
#undef cnd_init
#undef cnd_destroy
#undef cnd_wait
#undef cnd_signal
#undef cnd_broadcast
#undef GRERROR
#define thrd_create           __TestThreadCreate
#define thrd_join             __TestThreadJoin
#define mtx_init(mutex, type) __TestLockInit(mutex)
#define mtx_destroy           __TestLockDestroy
#define mtx_lock              __TestLock
#define mtx_unlock            __TestUnlock
#define cnd_init              __TestSignalInit
#define cnd_destroy           __TestSignalDestroy
#define cnd_wait              __TestWait
#define cnd_signal            __TestSignal
#define cnd_broadcast         __TestBroadcast
#define GRERROR(...)          __TestLog(__VA_ARGS__)

#ifndef DISPATCH_SOURCE
#define DISPATCH_SOURCE "../librt/libgracht/runtime/dispatch_generic.c"
#endif
#include DISPATCH_SOURCE

#undef thrd_create
#undef thrd_join

// The messages a pool has room for with each worker. This does not use the constant of the
// server on purpose.
#define __ROOM_PER_WORKER 32

#define __WORKERS  4
#define __MESSAGES 128
#define __ROUNDS   300

// Seconds a case waits for another thread that must come.
#define __TIME_LIMIT 10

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

// Where a worker is held back until its shutdown was requested.
enum __Gate {
    __GATE_NONE,
    __GATE_START,
    __GATE_FIRST_LOCK,
    __GATE_HANDLER
};

static struct gracht_server* const g_server = (struct gracht_server*)&g_server;

static struct gracht_message g_messages[__MESSAGES];
static atomic_int            g_handled[__MESSAGES];
static atomic_int            g_returned[__MESSAGES];
static atomic_int            g_refused[__MESSAGES];
static atomic_int            g_returnedCount;
static int                   g_lastError;
static int                   g_logLines;

static enum __Gate g_gate;
static atomic_int  g_isAtGate;
static atomic_int  g_isRequested;
static atomic_int  g_spuriousWakes;

// The handler holds the messages below this number until the case lets them go.
static int        g_holdCount;
static atomic_int g_heldCount;
static atomic_int g_isReleased;

// The thread layer.
static int        g_createsLeft = -1;
static int        g_startedCount;
static int        g_joinedCount;
static int        g_isLockFailing;
static int        g_isSignalFailing;
static atomic_int g_liveObjects;
static atomic_int g_lockCount;
static atomic_int g_signalCount;
static atomic_int g_broadcastCount;
static atomic_int g_waitCount;

// Allocations that succeed before one fails, or -1 when none fails.
static int        g_allocationsLeft = -1;
static atomic_int g_allocationCount;
static atomic_int g_mallocCalls;

static __thread int g_isWorker;
static __thread int g_hasLocked;
static __thread int g_holdsLock;

void* __real_malloc(size_t size);
void  __real_free(void* memory);

void*
__wrap_malloc(
    size_t size)
{
    void* memory;

    if (g_allocationsLeft >= 0 && g_allocationsLeft-- == 0) {
        return NULL;
    }

    // New memory holds the value of a pool that shuts down, so that a state that was not
    // set is found.
    memory = __real_malloc(size);
    CHECK(memory != NULL);
    for (size_t i = 0; i < size / sizeof(int); i++) {
        ((int*)memory)[i] = WORKER_POOL_SHUTDOWN_REQUESTED;
    }
    atomic_fetch_add(&g_allocationCount, 1);
    atomic_fetch_add(&g_mallocCalls, 1);
    return memory;
}

void
__wrap_free(
    void* memory)
{
    if (memory != NULL) {
        atomic_fetch_sub(&g_allocationCount, 1);
    }
    __real_free(memory);
}

static void
__TestLog(
    const char* format, ...)
{
    va_list arguments;

    CHECK(!g_holdsLock);
    g_logLines++;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
}

// Waits until a value of another thread is reached. This gives the two threads no order, as
// TSan would take that for the order that the lock of the pool must give.
static void
__SpinFor(
    atomic_int* value,
    int         expected)
{
    struct timespec now;
    time_t          end;

    clock_gettime(CLOCK_MONOTONIC, &now);
    end = now.tv_sec + __TIME_LIMIT;
    while (atomic_load_explicit(value, memory_order_relaxed) < expected) {
        clock_gettime(CLOCK_MONOTONIC, &now);
        CHECK(now.tv_sec < end);
        sched_yield();
    }
}

struct __Start {
    int (*Function)(void*);
    void* Argument;
};

static int
__RunWorker(
    void* argument)
{
    struct __Start start = *(struct __Start*)argument;

    __real_free(argument);
    g_isWorker = 1;
    if (g_gate == __GATE_START) {
        __SpinFor(&g_isRequested, 1);
    }
    return start.Function(start.Argument);
}

static int
__TestThreadCreate(
    thrd_t* thread,
    int   (*function)(void*),
    void*   argument)
{
    struct __Start* start;
    int             status;

    if (g_createsLeft >= 0 && g_createsLeft-- == 0) {
        return thrd_error;
    }

    // The start function runs before the worker, so that a case can hold it back.
    start = __real_malloc(sizeof(struct __Start));
    CHECK(start != NULL);
    *start = (struct __Start) { function, argument };
    status = thrd_create(thread, __RunWorker, start);
    if (status != thrd_success) {
        __real_free(start);
        return status;
    }
    g_startedCount++;
    return thrd_success;
}

// All workers wait on one condition, so all of them must have been woken, or a join
// never ends.
static int
__TestThreadJoin(
    thrd_t thread,
    int*   exitCode)
{
    CHECK(!g_holdsLock);
    CHECK(atomic_load(&g_broadcastCount) == 1);
    CHECK(++g_joinedCount <= g_startedCount);
    return thrd_join(thread, exitCode);
}

static int
__TestLockInit(
    mtx_t* mutex)
{
    if (g_isLockFailing) {
        return thrd_error;
    }
    atomic_fetch_add(&g_liveObjects, 1);
    return pthread_mutex_init(mutex, NULL);
}

static int
__TestLockDestroy(
    mtx_t* mutex)
{
    atomic_fetch_sub(&g_liveObjects, 1);
    return pthread_mutex_destroy(mutex);
}

static int
__TestSignalInit(
    cnd_t* condition)
{
    if (g_isSignalFailing) {
        return thrd_error;
    }
    atomic_fetch_add(&g_liveObjects, 1);
    return pthread_cond_init(condition, NULL);
}

static int
__TestSignalDestroy(
    cnd_t* condition)
{
    atomic_fetch_sub(&g_liveObjects, 1);
    return pthread_cond_destroy(condition);
}

static int
__TestLock(
    mtx_t* mutex)
{
    CHECK(!g_holdsLock);
    if (g_isWorker && !g_hasLocked) {
        g_hasLocked = 1;
        if (g_gate == __GATE_FIRST_LOCK) {
            atomic_store_explicit(&g_isAtGate, 1, memory_order_relaxed);
            __SpinFor(&g_isRequested, 1);
        }
    }
    atomic_fetch_add_explicit(&g_lockCount, 1, memory_order_relaxed);
    pthread_mutex_lock(mutex);
    g_holdsLock = 1;
    return thrd_success;
}

static int
__TestUnlock(
    mtx_t* mutex)
{
    CHECK(g_holdsLock);
    g_holdsLock = 0;
    pthread_mutex_unlock(mutex);
    return thrd_success;
}

// A worker that waits after its shutdown was requested would never wake again.
static int
__TestWait(
    cnd_t* condition,
    mtx_t* mutex)
{
    CHECK(g_holdsLock);
    CHECK(atomic_load_explicit(&g_isRequested, memory_order_relaxed) == 0);
    atomic_fetch_add_explicit(&g_waitCount, 1, memory_order_relaxed);
    if (atomic_load(&g_spuriousWakes) > 0) {
        atomic_fetch_sub(&g_spuriousWakes, 1);
        return thrd_success;
    }
    g_holdsLock = 0;
    pthread_cond_wait(condition, mutex);
    g_holdsLock = 1;
    return thrd_success;
}

static int
__TestSignal(
    cnd_t* condition)
{
    atomic_fetch_add_explicit(&g_signalCount, 1, memory_order_relaxed);
    pthread_cond_signal(condition);
    return thrd_success;
}

// Only the shutdown wakes every worker.
static int
__TestBroadcast(
    cnd_t* condition)
{
    atomic_fetch_add_explicit(&g_broadcastCount, 1, memory_order_relaxed);
    atomic_store_explicit(&g_isRequested, 1, memory_order_relaxed);
    pthread_cond_broadcast(condition);
    return thrd_success;
}

void
server_invoke_action(
    struct gracht_server*  server,
    struct gracht_message* recvMessage)
{
    int number;

    CHECK(server == g_server);
    CHECK(recvMessage != NULL);
    CHECK(!g_holdsLock);
    number = (int)(recvMessage - g_messages);
    CHECK(atomic_load(&g_returned[number]) == 0);
    CHECK(atomic_load(&g_refused[number]) == 0);
    atomic_fetch_add(&g_handled[number], 1);
    if (g_gate == __GATE_HANDLER) {
        atomic_store_explicit(&g_isAtGate, 1, memory_order_relaxed);
        __SpinFor(&g_isRequested, 1);
    }
    if (number < g_holdCount) {
        atomic_fetch_add(&g_heldCount, 1);
        __SpinFor(&g_isReleased, 1);
    }
}

void
server_cleanup_message(
    struct gracht_server*  server,
    struct gracht_message* recvMessage)
{
    CHECK(server == g_server);
    CHECK(recvMessage != NULL);
    CHECK(!g_holdsLock);
    CHECK(atomic_fetch_add(&g_returned[recvMessage - g_messages], 1) == 0);
    atomic_fetch_add(&g_returnedCount, 1);
}

// The message must still be in use, as its id and its client are read here.
void
server_report_error(
    const struct gracht_message* message,
    int                          error)
{
    CHECK(!g_holdsLock);
    CHECK(atomic_load(&g_returned[message - g_messages]) == 0);
    CHECK(atomic_load(&g_handled[message - g_messages]) == 0);
    atomic_fetch_add(&g_refused[message - g_messages], 1);
    g_lastError = error;
}

static void
__Reset(void)
{
    atomic_store(&g_isAtGate, 0);
    atomic_store(&g_isRequested, 0);
    atomic_store(&g_isReleased, 0);
    atomic_store(&g_heldCount, 0);
    atomic_store(&g_broadcastCount, 0);
    atomic_store(&g_signalCount, 0);
    atomic_store(&g_waitCount, 0);
    atomic_store(&g_returnedCount, 0);
    g_startedCount = 0;
    g_joinedCount  = 0;
    g_logLines     = 0;
}

static struct gracht_worker_pool*
__CreatePool(
    int workers)
{
    struct gracht_worker_pool* pool = NULL;

    __Reset();
    CHECK(gracht_worker_pool_create(g_server, workers, &pool) == 0);
    CHECK(pool != NULL);
    CHECK(g_startedCount == workers);
    return pool;
}

// Destroys a pool. Every worker is joined and nothing is left.
static void
__DestroyPool(
    struct gracht_worker_pool* pool)
{
    gracht_worker_pool_destroy(pool);
    CHECK(g_joinedCount == g_startedCount);
    CHECK(atomic_load(&g_liveObjects) == 0);
    CHECK(atomic_load(&g_allocationCount) == 0);
}

// Dispatches the messages from first up to, but not including, end.
static void
__Dispatch(
    struct gracht_worker_pool* pool,
    int                        first,
    int                        end)
{
    for (int i = first; i < end; i++) {
        gracht_worker_pool_dispatch(pool, &g_messages[i]);
    }
}

// Requires that each message was returned once, and handled once at most. Returns how
// many were handled, and forgets them.
static int
__CountHandled(
    int count)
{
    int handled = 0;

    for (int i = 0; i < count; i++) {
        CHECK(atomic_load(&g_returned[i]) == 1);
        CHECK(atomic_load(&g_handled[i]) + atomic_load(&g_refused[i]) <= 1);
        handled += atomic_load(&g_handled[i]);
        atomic_store(&g_returned[i], 0);
        atomic_store(&g_handled[i], 0);
        atomic_store(&g_refused[i], 0);
    }
    atomic_store(&g_returnedCount, 0);
    return handled;
}

// The workers stop at any point of their start.
static void
__TestEmptyPools(void)
{
    for (int i = 0; i < __ROUNDS; i++) {
        __DestroyPool(__CreatePool(__WORKERS));
    }
    gracht_worker_pool_destroy(NULL);
}

// The shutdown is requested before the threads of the workers run.
static void
__TestRequestBeforeStart(void)
{
    g_gate = __GATE_START;
    __DestroyPool(__CreatePool(1));

    // The messages from before the request are returned and not handled.
    for (int i = 0; i < 10; i++) {
        struct gracht_worker_pool* pool = __CreatePool(3);

        __Dispatch(pool, 0, 3 * __ROOM_PER_WORKER);
        __DestroyPool(pool);
        CHECK(__CountHandled(3 * __ROOM_PER_WORKER) == 0);
        CHECK(g_logLines == 0);
    }
}

// The shutdown is requested after a worker has started and before it first waits.
static void
__TestRequestBeforeWait(void)
{
    g_gate = __GATE_FIRST_LOCK;
    for (int i = 0; i < 10; i++) {
        struct gracht_worker_pool* pool = __CreatePool(1);

        __SpinFor(&g_isAtGate, 1);
        __DestroyPool(pool);
    }
}

// The shutdown is requested while a message is handled. The ones behind it are returned.
static void
__TestRequestInHandler(void)
{
    struct gracht_worker_pool* pool;

    g_gate = __GATE_HANDLER;
    pool   = __CreatePool(1);
    __Dispatch(pool, 0, 5);
    __SpinFor(&g_isAtGate, 1);
    __DestroyPool(pool);
    CHECK(__CountHandled(5) == 1);
}

// Every worker waits when the shutdown is requested, and every one wakes.
static void
__TestRequestInWait(void)
{
    for (int i = 0; i < 20; i++) {
        struct gracht_worker_pool* pool = __CreatePool(__WORKERS);

        __SpinFor(&g_waitCount, __WORKERS);
        __DestroyPool(pool);
        CHECK(atomic_load(&g_signalCount) == 0);
    }
}

// Every message is handled when nobody stops the workers.
static void
__TestMessages(void)
{
    struct gracht_worker_pool* pool = __CreatePool(__WORKERS);

    for (int i = 0; i < 200; i++) {
        __Dispatch(pool, 0, __MESSAGES);
        __SpinFor(&g_returnedCount, __MESSAGES);
        CHECK(__CountHandled(__MESSAGES) == __MESSAGES);
    }
    CHECK(g_logLines == 0);
    __DestroyPool(pool);
}

// The workers stop while messages wait. Each message is still returned once.
static void
__TestMessagesAndStop(void)
{
    for (int i = 0; i < __ROUNDS; i++) {
        struct gracht_worker_pool* pool = __CreatePool(__WORKERS);

        __Dispatch(pool, 0, __MESSAGES);
        __DestroyPool(pool);
        (void)__CountHandled(__MESSAGES);
        CHECK(g_logLines == 0);
    }
}

// A worker that is busy holds no other message back.
static void
__TestHeldWorker(void)
{
    struct gracht_worker_pool* pool = __CreatePool(2);

    g_holdCount = 1;
    __Dispatch(pool, 0, 1);
    __SpinFor(&g_heldCount, 1);
    __Dispatch(pool, 1, 2 * __ROOM_PER_WORKER);
    __SpinFor(&g_returnedCount, 2 * __ROOM_PER_WORKER - 1);
    CHECK(atomic_load(&g_returned[0]) == 0);

    atomic_store(&g_isReleased, 1);
    __SpinFor(&g_returnedCount, 2 * __ROOM_PER_WORKER);
    CHECK(__CountHandled(2 * __ROOM_PER_WORKER) == 2 * __ROOM_PER_WORKER);
    __DestroyPool(pool);
}

// Every worker is busy and the queue is full. The next message is refused.
static void
__TestFullQueue(void)
{
    for (int workers = 1; workers <= 3; workers++) {
        struct gracht_worker_pool* pool    = __CreatePool(workers);
        int                        refused = workers + workers * __ROOM_PER_WORKER;

        g_holdCount = workers;
        __Dispatch(pool, 0, workers);
        __SpinFor(&g_heldCount, workers);
        __Dispatch(pool, workers, refused);
        CHECK(g_logLines == 0);
        CHECK(atomic_load(&g_returnedCount) == 0);

        // Each one gets its own event and its own line.
        for (int i = 0; i < 2; i++) {
            int signals = atomic_load(&g_signalCount);

            g_lastError = 0;
            __Dispatch(pool, refused + i, refused + i + 1);
            CHECK(g_lastError == EBUSY);
            CHECK(atomic_load(&g_refused[refused + i]) == 1);
            CHECK(atomic_load(&g_returned[refused + i]) == 1);
            CHECK(atomic_load(&g_returnedCount) == i + 1);
            CHECK(g_logLines == i + 1);
            CHECK(atomic_load(&g_signalCount) == signals);
        }

        atomic_store(&g_isReleased, 1);
        __SpinFor(&g_returnedCount, refused + 2);
        CHECK(__CountHandled(refused + 2) == refused);

        // There is room again.
        g_holdCount = 0;
        __Dispatch(pool, 0, workers * __ROOM_PER_WORKER);
        __SpinFor(&g_returnedCount, workers * __ROOM_PER_WORKER);
        CHECK(__CountHandled(workers * __ROOM_PER_WORKER) == workers * __ROOM_PER_WORKER);
        CHECK(g_logLines == 2);
        __DestroyPool(pool);
    }
}

// What a message costs: a lock for the dispatch, a lock for the worker, and one signal.
static void
__TestCosts(void)
{
    struct gracht_worker_pool* pool = __CreatePool(1);
    int                        mallocCalls;

    // The worker waits, and wakes for each message.
    __SpinFor(&g_waitCount, 1);
    mallocCalls = atomic_load(&g_mallocCalls);
    atomic_store(&g_lockCount, 0);
    for (int i = 0; i < 50; i++) {
        int waits = atomic_load(&g_waitCount);

        __Dispatch(pool, i, i + 1);
        __SpinFor(&g_returnedCount, i + 1);
        __SpinFor(&g_waitCount, waits + 1);
        __SpinFor(&g_lockCount, 2 * (i + 1));
        CHECK(atomic_load(&g_lockCount) == 2 * (i + 1));
        CHECK(atomic_load(&g_signalCount) == i + 1);
    }

    // The worker is busy, and finds the next messages without a wait.
    CHECK(__CountHandled(50) == 50);
    g_holdCount = 1;
    __Dispatch(pool, 0, 1);
    __SpinFor(&g_heldCount, 1);
    __Dispatch(pool, 1, 1 + __ROOM_PER_WORKER);
    CHECK(atomic_load(&g_lockCount) == 100 + 1 + __ROOM_PER_WORKER);
    atomic_store(&g_isReleased, 1);
    __SpinFor(&g_returnedCount, 1 + __ROOM_PER_WORKER);
    CHECK(__CountHandled(1 + __ROOM_PER_WORKER) == 1 + __ROOM_PER_WORKER);
    CHECK(atomic_load(&g_signalCount) == 50 + 1 + __ROOM_PER_WORKER);
    CHECK(atomic_load(&g_broadcastCount) == 0);
    CHECK(atomic_load(&g_mallocCalls) == mallocCalls);
    __DestroyPool(pool);
    CHECK(atomic_load(&g_lockCount) == 100 + 2 * (1 + __ROOM_PER_WORKER) + 1);
}

// A wait ends without a signal. There is no message then, and no request.
static void
__TestSpuriousWakes(void)
{
    struct gracht_worker_pool* pool;

    atomic_store(&g_spuriousWakes, 20);
    pool = __CreatePool(__WORKERS);
    __SpinFor(&g_waitCount, 20 + __WORKERS);
    __Dispatch(pool, 0, __MESSAGES);
    __SpinFor(&g_returnedCount, __MESSAGES);
    CHECK(__CountHandled(__MESSAGES) == __MESSAGES);
    __DestroyPool(pool);
    CHECK(atomic_load(&g_spuriousWakes) == 0);
}

// Requires that a create fails, stops the workers it has started and keeps nothing.
static void
__CheckCreateFails(
    int started,
    int error)
{
    struct gracht_worker_pool* const untouched = (struct gracht_worker_pool*)&g_messages[0];
    struct gracht_worker_pool*       pool      = untouched;

    __Reset();
    errno = 0;
    CHECK(gracht_worker_pool_create(g_server, __WORKERS, &pool) == -1);
    CHECK(errno == error);
    CHECK(pool == untouched);
    CHECK(g_startedCount == started);
    CHECK(g_joinedCount == started);
    CHECK(g_logLines == 1);
    CHECK(atomic_load(&g_liveObjects) == 0);
    CHECK(atomic_load(&g_allocationCount) == 0);
}

static void
__TestFailedCreate(void)
{
    struct gracht_worker_pool* pool = NULL;

    // The workers that were started wait already, or have not run yet.
    for (g_gate = __GATE_NONE; g_gate <= __GATE_START; g_gate++) {
        for (int i = 0; i < __WORKERS; i++) {
            g_createsLeft = i;
            __CheckCreateFails(i, EAGAIN);
        }

        // The pool, the threads and the ring, and then what each thread allocates.
        for (int i = 0; i < 3 + __WORKERS; i++) {
            g_allocationsLeft = i;
            __CheckCreateFails(i < 3 ? 0 : i - 3, i < 3 ? ENOMEM : EAGAIN);
        }
        g_allocationsLeft = 3 + __WORKERS;
        __DestroyPool(__CreatePool(__WORKERS));
        CHECK(g_allocationsLeft == 0);
        g_allocationsLeft = -1;
    }
    g_gate = __GATE_NONE;

    g_isLockFailing = 1;
    __CheckCreateFails(0, ENOMEM);
    g_isLockFailing   = 0;
    g_isSignalFailing = 1;
    __CheckCreateFails(0, ENOMEM);
    g_isSignalFailing = 0;

    // Arguments that are refused before anything is made.
    g_logLines = 0;
    for (int workers = -1; workers <= 0; workers++) {
        errno = 0;
        CHECK(gracht_worker_pool_create(g_server, workers, &pool) == -1 && errno == EINVAL);
    }
    errno = 0;
    CHECK(gracht_worker_pool_create(g_server, 1, NULL) == -1 && errno == EINVAL);
    CHECK(pool == NULL);
    CHECK(g_logLines == 0);
    CHECK(atomic_load(&g_allocationCount) == 0);
}

// Puts pointers into a queue and takes them out again. A counter that only grows would
// pass its limit after 2^32 messages, so both must stay within the capacity.
static void
__CheckQueue(
    unsigned int capacity)
{
    struct gr_queue queue;
    uintptr_t       in  = 1;
    uintptr_t       out = 1;

    CHECK(gr_queue_construct(&queue, capacity) == 0);
    for (unsigned int round = 0; round < 40; round++) {
        // Fill the queue on some rounds, and leave some pointers in it on others.
        unsigned int puts  = round % 3 == 0 ? capacity : 1 + round % capacity;
        unsigned int takes = round % 4 == 0 ? capacity : 1 + (round * 7) % capacity;

        for (unsigned int i = 0; i < puts; i++) {
            int isFull = in - out == capacity;

            errno = 0;
            CHECK(gr_queue_enqueue(&queue, (void*)in) == (isFull ? -1 : 0));
            CHECK(!isFull || errno == ENOENT);
            in += !isFull;
            CHECK(queue.first_index < capacity && queue.count <= capacity);
            CHECK(queue.count == in - out);
        }
        for (unsigned int i = 0; i < takes; i++) {
            void* pointer = gr_queue_dequeue(&queue);

            CHECK(pointer == (in == out ? NULL : (void*)out));
            out += pointer != NULL;
            CHECK(queue.first_index < capacity && queue.count == in - out);
        }
    }
    while (out != in) {
        CHECK(gr_queue_dequeue(&queue) == (void*)out);
        out++;
    }
    errno = 0;
    CHECK(gr_queue_dequeue(&queue) == NULL && errno == ENOENT);
    gr_queue_destroy(&queue);
    CHECK(atomic_load(&g_allocationCount) == 0);
}

static void
__TestQueue(void)
{
    static const unsigned int capacities[] = { 1, 2, 3, 7, 32, 96 };
    struct gr_queue           queue;

    for (size_t i = 0; i < sizeof(capacities) / sizeof(capacities[0]); i++) {
        __CheckQueue(capacities[i]);
    }

    errno = 0;
    CHECK(gr_queue_construct(&queue, 0) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(gr_queue_construct(NULL, 1) == -1 && errno == EINVAL);
    g_allocationsLeft = 0;
    errno             = 0;
    CHECK(gr_queue_construct(&queue, 1) == -1 && errno == ENOMEM);
}

// The position of a new pointer is computed near the end of an unsigned int. Only two
// pages of the memory are touched.
static void
__TestLargeQueue(void)
{
    const unsigned int capacity = 0xFFFFFFF0u;
    const size_t       size     = (size_t)capacity * sizeof(uintptr_t);
    struct gr_queue    queue;

    queue.elements = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(queue.elements != MAP_FAILED);
    queue.capacity    = capacity;
    queue.first_index = capacity - 1;
    queue.count       = capacity - 1;
    CHECK(gr_queue_enqueue(&queue, &queue) == 0);
    CHECK(queue.elements[capacity - 2] == (uintptr_t)&queue);
    CHECK(gr_queue_enqueue(&queue, &queue) == -1);
    queue.count = 0;
    CHECK(gr_queue_enqueue(&queue, &queue) == 0);
    CHECK(gr_queue_dequeue(&queue) == &queue);
    CHECK(queue.first_index == 0);
    munmap(queue.elements, size);
}

static const struct __Case g_cases[] = {
    { "empty-pools",          __TestEmptyPools },
    { "request-before-start", __TestRequestBeforeStart },
    { "request-before-wait",  __TestRequestBeforeWait },
    { "request-in-handler",   __TestRequestInHandler },
    { "request-in-wait",      __TestRequestInWait },
    { "messages",             __TestMessages },
    { "messages-and-stop",    __TestMessagesAndStop },
    { "held-worker",          __TestHeldWorker },
    { "full-queue",           __TestFullQueue },
    { "costs",                __TestCosts },
    { "spurious-wakes",       __TestSpuriousWakes },
    { "failed-create",        __TestFailedCreate },
    { "queue",                __TestQueue },
    { "large-queue",          __TestLargeQueue }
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
