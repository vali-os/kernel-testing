/**
 * Verify asynchronous wait records with the real kernel/sync/async_queue.c and
 * kernel/sync/futex.c.
 *
 * Handles, SHM lookups and the scheduler are replaced. The completion ring is
 * a static buffer. A blocked thread is a host thread, because the futex queue
 * holds a record on its stack. Only one thread runs at a time (see
 * __PassTurn), so every step happens in a fixed order. SchedulerSendReadyObject
 * records which thread a wake reached and lets it return from its wait. A
 * thread that times out is ready before a wake finds it (see __TimeOut).
 */
#include <arch/cpu.h>
#include <async_queue.h>
#include <futex.h>
#include <handles/types.h>
#include <memoryspace.h>
#include <scheduler.h>
#include <threading.h>
#include <component/cpu.h>
#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_QUEUE_ID   0x51
#define TEST_BUFFER_ID  0x52
#define TEST_OTHER_ID   0x53
#define TEST_MAX_THREADS 8
#define TEST_MAIN_TURN   (-1)

static _Alignas(64) uint8_t g_ringMemory[8192];
static size_t               g_ringLength;
static OSAsyncCompletionRing_t* const g_ring = (OSAsyncCompletionRing_t*)g_ringMemory;

static HandleDestructorFn g_queueDestroy;
static void*              g_queueResource;
static void*              g_deferredFree;
static int                g_queueReferences;
static int                g_bufferReferences;
static int                g_failCreateHandle;

enum TestThreadState {
    TestThreadState_RUNNING,
    TestThreadState_BLOCKED,
    TestThreadState_TIMED_OUT
};

// A thread that waits once. Futex is NULL for a wait in AsyncQueueWait.
struct TestThread {
    pthread_t            Host;
    enum TestThreadState State;
    _Atomic(int)*        Futex;
    int                  Expected;
    oserr_t              Result;
};

static struct TestThread g_threads[TEST_MAX_THREADS];
static int               g_startedThreads;
static int               g_blockedThreads;

// The index of the thread that may run, or TEST_MAIN_TURN.
static pthread_mutex_t g_turnLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_turnChanged = PTHREAD_COND_INITIALIZER;
static int             g_turn = TEST_MAIN_TURN;

static int       g_wokenThreads[TEST_MAX_THREADS];
static int       g_wokenCount;

static MemorySpace_t g_space;

// Kernel replacements.

void*
kmalloc(
    _In_ size_t size)
{
    return malloc(size);
}

// The queue object is kept until the test ends, so a record that the queue
// destructor failed to remove shows up as a wrong wake instead of a crash.
void
kfree(
    _In_ void* memory)
{
    if (memory != NULL && memory == g_queueResource) {
        assert(g_deferredFree == NULL);
        g_deferredFree = memory;
        return;
    }
    free(memory);
}

irqstate_t ArchIrqStateDisable(void) { return 0; }
irqstate_t ArchIrqStateRestore(irqstate_t state) { return state; }
void SpinlockConstruct(Spinlock_t* lock) { memset(lock, 0, sizeof(*lock)); }
void SpinlockAcquireIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 1) == 0); }
void SpinlockReleaseIrq(Spinlock_t* lock) { assert(atomic_exchange(&lock->Current, 0) == 1); }

uuid_t ArchProcessorCoreId(void) { return 0; }
SystemCpuCore_t* GetProcessorCore(uuid_t id) { (void)id; return (SystemCpuCore_t*)1; }
Thread_t* CpuCoreCurrentThread(SystemCpuCore_t* core) { (void)core; return (Thread_t*)1; }
uuid_t ThreadCurrentHandle(void) { return (uuid_t)g_turn; }
MemorySpace_t* GetCurrentMemorySpace(void) { return &g_space; }

// Lets another thread run, and returns when it is the turn of the caller again.
static void
__PassTurn(
    _In_ int next)
{
    int self;

    assert(pthread_mutex_lock(&g_turnLock) == 0);
    self = g_turn;
    g_turn = next;
    assert(pthread_cond_broadcast(&g_turnChanged) == 0);
    while (g_turn != self) {
        assert(pthread_cond_wait(&g_turnChanged, &g_turnLock) == 0);
    }
    assert(pthread_mutex_unlock(&g_turnLock) == 0);
}

// The main thread only makes waits that end at once, so it needs no object.
SchedulerObject_t*
ThreadSchedulerHandle(
    _In_ Thread_t* thread)
{
    (void)thread;
    if (g_turn == TEST_MAIN_TURN) {
        return (SchedulerObject_t*)1;
    }
    return (SchedulerObject_t*)&g_threads[g_turn];
}

void
ArchThreadYield(void)
{
    assert(g_turn != TEST_MAIN_TURN);
    __PassTurn(TEST_MAIN_TURN);
}

oserr_t
SchedulerGetTimeoutReason(void)
{
    return g_threads[g_turn].State == TestThreadState_TIMED_OUT ? OS_ETIMEOUT : OS_EOK;
}

oserr_t
GetMemorySpaceMapping(
    _In_  MemorySpace_t* space,
    _In_  vaddr_t        address,
    _In_  int            count,
    _Out_ paddr_t*       result)
{
    assert(space == &g_space && count == 1);
    *result = address;
    return OS_EOK;
}

oserr_t
ThreadFork(
    _In_ OSAsyncContext_t* context)
{
    (void)context;
    abort();
}

oserr_t
SchedulerBlock(
    _In_ list_t*        queue,
    _In_ OSTimestamp_t* deadline)
{
    assert(queue == NULL && deadline == NULL && g_turn != TEST_MAIN_TURN);
    g_threads[g_turn].State = TestThreadState_BLOCKED;
    g_blockedThreads++;
    return OS_EOK;
}

enum SchedulerReadyResult
SchedulerMakeReady(
    _In_ SchedulerObject_t* object)
{
    struct TestThread* thread = (struct TestThread*)object;

    assert(thread >= &g_threads[0] && thread < &g_threads[TEST_MAX_THREADS]);
    if (thread->State != TestThreadState_BLOCKED) {
        return SchedulerReadyResult_NOT_BLOCKED;
    }
    thread->State = TestThreadState_RUNNING;
    return SchedulerReadyResult_SEND_NEEDED;
}

// Runs a thread that is ready until it has ended.
static void
__FinishThread(
    _In_ int index)
{
    __PassTurn(index);
    assert(pthread_join(g_threads[index].Host, NULL) == 0);
}

oserr_t
SchedulerSendReadyObject(
    _In_ SchedulerObject_t* object)
{
    int index = (int)((struct TestThread*)object - &g_threads[0]);

    g_wokenThreads[g_wokenCount++] = index;
    __FinishThread(index);
    assert(g_threads[index].Result == OS_EOK);
    return OS_EOK;
}

oserr_t
SHMAcquireAsyncBufferReference(
    _In_  uuid_t  handle,
    _Out_ void**  bufferOut,
    _Out_ size_t* lengthOut)
{
    if (handle != TEST_BUFFER_ID) {
        return OS_EINVALPARAMS;
    }
    g_bufferReferences++;
    *bufferOut = g_ringMemory;
    *lengthOut = g_ringLength;
    return OS_EOK;
}

uuid_t
CreateHandle(
    _In_ HandleType_t       type,
    _In_ HandleDestructorFn grantCleanup,
    _In_ HandleDestructorFn globalCleanup,
    _In_ void*              resource)
{
    assert(type == HandleTypeAsyncQueue && grantCleanup == NULL && globalCleanup != NULL);
    if (g_failCreateHandle) {
        return UUID_INVALID;
    }
    g_queueDestroy = globalCleanup;
    g_queueResource = resource;
    return TEST_QUEUE_ID;
}

static oserr_t
__Acquire(
    _In_  uuid_t       handle,
    _In_  HandleType_t type,
    _Out_ void**       resourceOut)
{
    if (handle == TEST_OTHER_ID) {
        return OS_EINVALPARAMS;
    }
    if (handle != TEST_QUEUE_ID || type != HandleTypeAsyncQueue || g_queueResource == NULL) {
        return OS_ENOENT;
    }
    g_queueReferences++;
    *resourceOut = g_queueResource;
    return OS_EOK;
}

oserr_t AcquireHandleReference(uuid_t handle, HandleType_t type, void** resourceOut) { return __Acquire(handle, type, resourceOut); }
oserr_t AcquireGlobalHandle(uuid_t handle, HandleType_t type, void** resourceOut) { return __Acquire(handle, type, resourceOut); }

void
ReleaseGlobalHandle(
    _In_ uuid_t handle)
{
    if (handle == TEST_QUEUE_ID) {
        assert(g_queueReferences-- > 0);
    } else {
        assert(handle == TEST_BUFFER_ID && g_bufferReferences-- > 0);
    }
}

// Test helpers.

static void
__CreateQueue(
    _In_ size_t length)
{
    uuid_t handle = UUID_INVALID;

    memset(g_ringMemory, 0xa5, sizeof(g_ringMemory));
    g_ringLength = length;
    assert(AsyncQueueCreate(TEST_BUFFER_ID, &handle) == OS_EOK);
    assert(handle == TEST_QUEUE_ID && g_bufferReferences == 1);
}

static void
__DestroyQueue(void)
{
    assert(g_queueReferences == 0);
    g_queueDestroy(g_queueResource);
    assert(g_bufferReferences == 0 && g_deferredFree == g_queueResource);
    free(g_deferredFree);
    g_deferredFree = NULL;
    g_queueResource = NULL;
    g_startedThreads = 0;
    g_blockedThreads = 0;
    g_wokenCount = 0;
}

static void
__ExpectEntry(
    _In_ uint32_t          index,
    _In_ OSAsyncContext_t* context)
{
    OSAsyncCompletion_t* entry = &g_ring->Entries[index % g_ring->Capacity];

    assert(entry->Cookie == (uint64_t)(uintptr_t)context && entry->Status == OS_EOK);
}

static void*
__ThreadMain(
    _In_ void* context)
{
    struct TestThread* thread = context;
    int                index = (int)(thread - &g_threads[0]);

    assert(pthread_mutex_lock(&g_turnLock) == 0);
    while (g_turn != index) {
        assert(pthread_cond_wait(&g_turnChanged, &g_turnLock) == 0);
    }
    assert(pthread_mutex_unlock(&g_turnLock) == 0);

    if (thread->Futex != NULL) {
        thread->Result = FutexWait(NULL, thread->Futex, thread->Expected, 0, NULL, 0, 0, NULL);
    } else {
        thread->Result = AsyncQueueWait(TEST_QUEUE_ID, thread->Expected, NULL);
    }

    // The thread ends, so it does not wait for another turn.
    assert(pthread_mutex_lock(&g_turnLock) == 0);
    g_turn = TEST_MAIN_TURN;
    assert(pthread_cond_broadcast(&g_turnChanged) == 0);
    assert(pthread_mutex_unlock(&g_turnLock) == 0);
    return NULL;
}

// Starts a thread that waits on futex, or in AsyncQueueWait when futex is NULL.
// Returns when it is blocked.
static void
__StartThread(
    _In_ _Atomic(int)* futex,
    _In_ int           expected)
{
    struct TestThread* thread = &g_threads[g_startedThreads];
    int                blocked = g_blockedThreads;

    assert(g_startedThreads < TEST_MAX_THREADS);
    thread->State    = TestThreadState_RUNNING;
    thread->Futex    = futex;
    thread->Expected = expected;
    thread->Result   = OS_EUNKNOWN;
    assert(pthread_create(&thread->Host, NULL, __ThreadMain, thread) == 0);
    __PassTurn(g_startedThreads++);
    assert(thread->State == TestThreadState_BLOCKED && g_blockedThreads == blocked + 1);
}

// The deadline of a blocked thread passes. The scheduler has made the thread
// ready, but it has not run yet, so it is still in the futex queue.
static void
__TimeOut(
    _In_ int thread)
{
    assert(g_threads[thread].State == TestThreadState_BLOCKED);
    g_threads[thread].State = TestThreadState_TIMED_OUT;
}

static OSAsyncContext_t
__Context(void)
{
    return (OSAsyncContext_t) { .NotificationHandle = TEST_QUEUE_ID, .ErrorCode = OS_ESCSTARTED };
}

// Tests.

static void
__TestCreate(void)
{
    uuid_t handle = UUID_INVALID;

    assert(AsyncQueueCreate(TEST_BUFFER_ID, NULL) == OS_EINVALPARAMS);
    assert(AsyncQueueCreate(TEST_OTHER_ID, &handle) == OS_EINVALPARAMS);

    // The header and one entry is the smallest usable ring.
    g_ringLength = sizeof(OSAsyncCompletionRing_t) + sizeof(OSAsyncCompletion_t) - 1;
    assert(AsyncQueueCreate(TEST_BUFFER_ID, &handle) == OS_EINVALPARAMS);
    assert(handle == UUID_INVALID && g_bufferReferences == 0);

    g_ringLength = 4096;
    g_failCreateHandle = 1;
    assert(AsyncQueueCreate(TEST_BUFFER_ID, &handle) == OS_EOOM);
    assert(handle == UUID_INVALID && g_bufferReferences == 0);
    g_failCreateHandle = 0;

    // The capacity is the largest power of two that fits: a page holds 255
    // entries, which gives 128, and a larger buffer is capped.
    __CreateQueue(sizeof(OSAsyncCompletionRing_t) + sizeof(OSAsyncCompletion_t));
    assert(g_ring->Capacity == 1);
    __DestroyQueue();
    __CreateQueue(4096);
    assert(g_ring->Capacity == 128 && g_ring->WriteIndex == 0 && g_ring->ReadIndex == 0);
    assert(g_ring->Sequence == 0);
    __DestroyQueue();
    __CreateQueue(sizeof(g_ringMemory));
    assert(g_ring->Capacity == ASYNC_QUEUE_MAX_CAPACITY);
    __DestroyQueue();
}

static void
__TestWaitAndWake(void)
{
    OSAsyncContext_t context = __Context();
    OSAsyncContext_t other = __Context();
    _Atomic(int)     futex = 0;

    __CreateQueue(4096);
    assert(FutexWaitAsync(&context, &futex, 0, FUTEX_FLAG_PRIVATE) == OS_EFORKED);
    assert(g_queueReferences == 0 && g_ring->WriteIndex == 0);

    // The wake writes the result into the ring and advances Sequence. The
    // context in userspace memory is only written later, by the scheduler.
    assert(FutexWake(&futex, 1, FUTEX_FLAG_PRIVATE) == OS_EOK);
    assert(g_ring->WriteIndex == 1 && g_ring->Sequence == 1);
    __ExpectEntry(0, &context);
    assert(context.ErrorCode == OS_ESCSTARTED);
    assert(FutexWake(&futex, 1, FUTEX_FLAG_PRIVATE) == OS_ENOENT);

    // A changed value is reported at once and keeps no record.
    atomic_store(&futex, 1);
    assert(FutexWaitAsync(&other, &futex, 0, FUTEX_FLAG_PRIVATE) == OS_EINTERRUPTED);
    assert(FutexWake(&futex, 1, FUTEX_FLAG_PRIVATE) == OS_ENOENT);
    assert(g_ring->WriteIndex == 1 && g_queueReferences == 0);

    // A handle that is not a queue makes the caller fall back to a fork.
    other.NotificationHandle = TEST_OTHER_ID;
    assert(FutexWaitAsync(&other, &futex, 1, FUTEX_FLAG_PRIVATE) == OS_ENOTSUPPORTED);
    other.NotificationHandle = 0x99;
    assert(FutexWaitAsync(&other, &futex, 1, FUTEX_FLAG_PRIVATE) == OS_ENOTSUPPORTED);
    assert(FutexWaitAsync(NULL, &futex, 1, FUTEX_FLAG_PRIVATE) == OS_EINVALPARAMS);
    __DestroyQueue();
}

static void
__TestRingSpace(void)
{
    static OSAsyncContext_t contexts[256];
    OSAsyncContext_t        extra = __Context();
    _Atomic(int)            futex = 0;
    uint32_t                capacity;
    uint32_t                i;

    __CreateQueue(4096);
    capacity = g_ring->Capacity;
    for (i = 0; i < capacity; i++) {
        contexts[i] = __Context();
        assert(FutexWaitAsync(&contexts[i], &futex, 0, FUTEX_FLAG_PRIVATE) == OS_EFORKED);
    }

    // Every record will need a ring entry, so no more can be queued.
    assert(FutexWaitAsync(&extra, &futex, 0, FUTEX_FLAG_PRIVATE) == OS_ENOTSUPPORTED);
    assert(g_queueReferences == 0);

    // The results arrive in queue order.
    assert(FutexWake(&futex, INT_MAX, FUTEX_FLAG_PRIVATE) == OS_EOK);
    assert(g_ring->WriteIndex == capacity && g_ring->Sequence == (int)capacity);
    for (i = 0; i < capacity; i++) {
        __ExpectEntry(i, &contexts[i]);
    }

    // Unread entries still hold the space.
    assert(FutexWaitAsync(&extra, &futex, 0, FUTEX_FLAG_PRIVATE) == OS_ENOTSUPPORTED);

    // A ReadIndex ahead of WriteIndex can only come from userspace and counts
    // as a full ring. Queued records must not make the unread count wrap into
    // a small number.
    atomic_store(&g_ring->ReadIndex, capacity);
    for (i = 0; i < 10; i++) {
        assert(FutexWaitAsync(&contexts[i], &futex, 0, FUTEX_FLAG_PRIVATE) == OS_EFORKED);
    }
    atomic_store(&g_ring->ReadIndex, capacity + 5);
    assert(FutexWaitAsync(&extra, &futex, 0, FUTEX_FLAG_PRIVATE) == OS_ENOTSUPPORTED);
    atomic_store(&g_ring->ReadIndex, 0);
    assert(FutexWaitAsync(&extra, &futex, 0, FUTEX_FLAG_PRIVATE) == OS_ENOTSUPPORTED);

    // With the ring read, the ten records complete after the earlier results.
    atomic_store(&g_ring->ReadIndex, capacity);
    assert(FutexWake(&futex, INT_MAX, FUTEX_FLAG_PRIVATE) == OS_EOK);
    assert(g_ring->WriteIndex == capacity + 10);
    for (i = 0; i < 10; i++) {
        __ExpectEntry(capacity + i, &contexts[i]);
    }

    // Leave one slot free. The next result goes into it, past the end of the
    // ring and back to its start.
    atomic_store(&g_ring->ReadIndex, 11);
    assert(FutexWaitAsync(&extra, &futex, 0, FUTEX_FLAG_PRIVATE) == OS_EFORKED);
    assert(FutexWaitAsync(&contexts[0], &futex, 0, FUTEX_FLAG_PRIVATE) == OS_ENOTSUPPORTED);
    assert(FutexWake(&futex, 1, FUTEX_FLAG_PRIVATE) == OS_EOK);
    assert(g_ring->WriteIndex == capacity + 11);
    __ExpectEntry(capacity + 10, &extra);

    // Reading everything makes all records available again.
    atomic_store(&g_ring->ReadIndex, capacity + 11);
    for (i = 0; i < capacity; i++) {
        assert(FutexWaitAsync(&contexts[i], &futex, 0, FUTEX_FLAG_PRIVATE) == OS_EFORKED);
    }
    assert(FutexWake(&futex, INT_MAX, FUTEX_FLAG_PRIVATE) == OS_EOK);
    assert(g_ring->WriteIndex == 2 * capacity + 11);
    __DestroyQueue();
}

static void
__TestWaiterOrder(void)
{
    OSAsyncContext_t first = __Context();
    OSAsyncContext_t second = __Context();
    _Atomic(int)     futex = 0;

    __CreateQueue(4096);

    // Thread 0, record, thread 1: one wake at a time takes them in that order.
    __StartThread(&futex, 0);
    assert(FutexWaitAsync(&first, &futex, 0, 0) == OS_EFORKED);
    __StartThread(&futex, 0);
    assert(FutexWake(&futex, 1, 0) == OS_EOK);
    assert(g_wokenCount == 1 && g_wokenThreads[0] == 0 && g_ring->WriteIndex == 0);
    assert(FutexWake(&futex, 1, 0) == OS_EOK);
    assert(g_wokenCount == 1 && g_ring->WriteIndex == 1);
    __ExpectEntry(0, &first);
    assert(FutexWake(&futex, 1, 0) == OS_EOK);
    assert(g_wokenCount == 2 && g_wokenThreads[1] == 1);

    // A threads-only wake passes over the record at the front.
    assert(FutexWaitAsync(&second, &futex, 0, 0) == OS_EFORKED);
    __StartThread(&futex, 0);
    assert(FutexWakeThreads(&futex, INT_MAX, 0) == OS_EOK);
    assert(g_wokenCount == 3 && g_wokenThreads[2] == 2 && g_ring->WriteIndex == 1);
    assert(FutexWakeThreads(&futex, INT_MAX, 0) == OS_ENOENT);
    assert(FutexWake(&futex, INT_MAX, 0) == OS_EOK);
    assert(g_ring->WriteIndex == 2);
    __ExpectEntry(1, &second);
    __DestroyQueue();
}

static void
__TestTimedOutWaiter(void)
{
    OSAsyncContext_t context = __Context();
    _Atomic(int)     futex = 0;

    __CreateQueue(4096);

    // Threads 0, 1 and 2 wait, and thread 0 times out. The first wake takes
    // thread 0 and is spent on it. Thread 0 needs no send, and its wait
    // returns OS_EOK. The next wake reaches the other two.
    for (int i = 0; i < 3; i++) {
        __StartThread(&futex, 0);
    }
    __TimeOut(0);
    assert(FutexWake(&futex, 1, 0) == OS_EOK);
    assert(g_wokenCount == 0 && g_threads[1].State == TestThreadState_BLOCKED);
    __FinishThread(0);
    assert(g_threads[0].Result == OS_EOK);
    assert(FutexWake(&futex, INT_MAX, 0) == OS_EOK);
    assert(g_wokenCount == 2 && g_wokenThreads[0] == 1 && g_wokenThreads[1] == 2);
    assert(FutexWake(&futex, INT_MAX, 0) == OS_ENOENT);

    // The same for a threads-only wake: thread 3, a record, thread 4. The
    // wake takes thread 3, which has timed out, passes over the record and
    // must still reach thread 4.
    __StartThread(&futex, 0);
    assert(FutexWaitAsync(&context, &futex, 0, 0) == OS_EFORKED);
    __StartThread(&futex, 0);
    __TimeOut(3);
    assert(FutexWakeThreads(&futex, INT_MAX, 0) == OS_EOK);
    __FinishThread(3);
    assert(g_threads[3].Result == OS_EOK);
    assert(g_wokenCount == 3 && g_wokenThreads[2] == 4 && g_ring->WriteIndex == 0);
    assert(FutexWakeThreads(&futex, INT_MAX, 0) == OS_ENOENT);
    assert(FutexWake(&futex, INT_MAX, 0) == OS_EOK);
    assert(g_ring->WriteIndex == 1);
    __ExpectEntry(0, &context);
    __DestroyQueue();
}

static void
__TestSequence(void)
{
    OSAsyncContext_t context = __Context();
    OSAsyncContext_t onSequence = __Context();
    _Atomic(int)     futex = 0;
    int              sequence;

    __CreateQueue(4096);

    // A changed Sequence returns at once. An unchanged one blocks.
    assert(AsyncQueueWait(TEST_QUEUE_ID, 1, NULL) == OS_EINTERRUPTED);
    __StartThread(NULL, 0);
    assert(g_blockedThreads == 1 && g_queueReferences == 1);
    assert(AsyncQueueWait(TEST_OTHER_ID, 0, NULL) == OS_EINVALPARAMS);

    // A post advances Sequence and wakes the blocked thread.
    assert(AsyncQueueSignal(TEST_QUEUE_ID) == OS_EOK);
    assert(g_ring->Sequence == 1 && g_wokenCount == 1 && g_queueReferences == 0);
    assert(AsyncQueueSignal(TEST_OTHER_ID) == OS_EINVALPARAMS);

    // A record on Sequence itself is never completed by the queue's own wake.
    // Otherwise a completion could start another completion inside it.
    sequence = atomic_load(&g_ring->Sequence);
    assert(FutexWaitAsync(&onSequence, &g_ring->Sequence, sequence, 0) == OS_EFORKED);
    __StartThread(NULL, sequence);
    assert(FutexWaitAsync(&context, &futex, 0, 0) == OS_EFORKED);
    assert(FutexWake(&futex, 1, 0) == OS_EOK);
    assert(g_ring->WriteIndex == 1 && g_wokenCount == 2);
    __ExpectEntry(0, &context);
    __DestroyQueue();
}

static void
__ExpectStatus(
    _In_ uint32_t          index,
    _In_ OSAsyncContext_t* context,
    _In_ oserr_t           status)
{
    OSAsyncCompletion_t* entry = &g_ring->Entries[index % g_ring->Capacity];

    assert(entry->Cookie == (uint64_t)(uintptr_t)context && entry->Status == status);
}

static void
__TestCancel(void)
{
    OSAsyncContext_t timed = __Context();
    OSAsyncContext_t other = __Context();
    _Atomic(int)     futex = 0;
    _Atomic(int)     second = 0;
    int              sequence;

    __CreateQueue(4096);

    // A queued record ends with OS_ETIMEOUT through the ring, and is gone
    // from the futex afterwards. Threads in AsyncQueueWait are woken.
    assert(FutexWaitAsync(&timed, &futex, 0, 0) == OS_EFORKED);
    assert(FutexWaitAsync(&other, &futex, 0, 0) == OS_EFORKED);
    sequence = atomic_load(&g_ring->Sequence);
    __StartThread(NULL, sequence);
    assert(AsyncQueueCancel(TEST_QUEUE_ID, (uint64_t)(uintptr_t)&timed) == OS_EOK);
    assert(g_ring->WriteIndex == 1 && g_ring->Sequence == sequence + 1);
    assert(g_wokenCount == 1 && g_queueReferences == 0);
    __ExpectStatus(0, &timed, OS_ETIMEOUT);

    // The other record is still queued and is the only one a wake finds.
    assert(FutexWake(&futex, INT_MAX, 0) == OS_EOK);
    assert(g_ring->WriteIndex == 2);
    __ExpectStatus(1, &other, OS_EOK);
    assert(FutexWake(&futex, INT_MAX, 0) == OS_ENOENT);

    // A finished wait, an unknown cookie and a wrong handle change nothing.
    assert(AsyncQueueCancel(TEST_QUEUE_ID, (uint64_t)(uintptr_t)&timed) == OS_ENOENT);
    assert(AsyncQueueCancel(TEST_QUEUE_ID, 0x1234) == OS_ENOENT);
    assert(AsyncQueueCancel(TEST_OTHER_ID, (uint64_t)(uintptr_t)&other) == OS_EINVALPARAMS);
    assert(g_ring->WriteIndex == 2 && g_queueReferences == 0);

    // Both records were freed, so they can be reused on another futex. A
    // cancel for one context leaves the record of the other alone.
    assert(FutexWaitAsync(&other, &second, 0, 0) == OS_EFORKED);
    assert(FutexWaitAsync(&timed, &second, 0, 0) == OS_EFORKED);
    assert(AsyncQueueCancel(TEST_QUEUE_ID, (uint64_t)(uintptr_t)&timed) == OS_EOK);
    __ExpectStatus(2, &timed, OS_ETIMEOUT);
    assert(FutexWake(&second, INT_MAX, 0) == OS_EOK);
    __ExpectStatus(3, &other, OS_EOK);
    assert(g_ring->WriteIndex == 4);
    __DestroyQueue();
}

static void
__TestDestroy(void)
{
    OSAsyncContext_t contexts[3] = { __Context(), __Context(), __Context() };
    _Atomic(int)     futex = 0;

    __CreateQueue(4096);
    for (int i = 0; i < 3; i++) {
        assert(FutexWaitAsync(&contexts[i], &futex, 0, 0) == OS_EFORKED);
    }
    __StartThread(&futex, 0);

    // Destroying the queue removes its records, so the next wake reaches the
    // blocked thread behind them and nothing is written to the ring.
    g_queueDestroy(g_queueResource);
    assert(g_bufferReferences == 0);
    assert(FutexWake(&futex, 1, 0) == OS_EOK);
    assert(g_wokenCount == 1 && g_wokenThreads[0] == 0 && g_ring->WriteIndex == 0);
    assert(FutexWake(&futex, INT_MAX, 0) == OS_ENOENT);

    free(g_deferredFree);
    g_deferredFree = NULL;
    g_queueResource = NULL;
    g_startedThreads = 0;
    g_blockedThreads = 0;
    g_wokenCount = 0;
}

int
main(void)
{
    FutexInitialize();
    __TestCreate();
    __TestWaitAndWake();
    __TestRingSpace();
    __TestWaiterOrder();
    __TestCancel();
    __TestTimedOutWaiter();
    // __TestSequence leaves a record queued at teardown. Run __TestDestroy
    // first, so a destructor that leaves records behind fails its own checks.
    __TestDestroy();
    __TestSequence();
    puts("Asynchronous queue: creation, wait records, ring space, waiter order, timeouts, timed out threads, Sequence wakes and teardown passed");
    return 0;
}
