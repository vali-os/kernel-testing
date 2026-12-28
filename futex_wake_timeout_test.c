/**
 * Step through a futex wake that meets a timeout, a signal or a thread that is
 * about to block, with the real kernel/sync/futex.c and
 * kernel/components/scheduler.c.
 *
 * Every waiting thread is a context with its own stack (ucontext.h). It runs only
 * when the test switches to it, so all steps happen in a fixed order. The waiters
 * belong to core 0. The waker is the test itself and runs on core 1. The fake
 * scheduler interrupt of core 0 keeps the wake messages back until
 * __DeliverMessages. Two hooks let the other side take a step in the middle of a
 * function: one after the lock of a futex is released, one before a thread that
 * yields is switched out.
 */
// The signal.h of Vali defines this type as well.
#define sigset_t __HostSigset_t
#include <ucontext.h>
#undef sigset_t
#ifndef SCHEDULER_SOURCE
#define SCHEDULER_SOURCE "../kernel/components/scheduler.c"
#endif
#ifndef FUTEX_SOURCE
#define FUTEX_SOURCE "../kernel/sync/futex.c"
#endif
#include SCHEDULER_SOURCE
// Both files have a private function with this name.
#define SchedulerGetCurrentObject __FutexGetCurrentObject
#include FUTEX_SOURCE
#undef SchedulerGetCurrentObject
#include "../librt/libds/list.c"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

#define WAITER_CORE      0
#define WAKER_CORE       1
#define MAX_THREADS      3
#define MAX_WAITS        2
#define TEST_STACK_SIZE  (256 * 1024)
#define DEADLINE_SECONDS 10
#define ASYNC_QUEUE_ID   0x51
#define OPERATION_VALUE  5

#define CHECK(condition) do { if (!(condition)) { \
    printf("%s, line %d: %s\n", g_caseName, __LINE__, #condition); exit(1); \
} } while (0)

// OperationFutex is NULL for a wait without FUTEX_FLAG_OP. Otherwise the wait adds
// OPERATION_VALUE to it and wakes one of its waiters.
struct TestWait {
    _Atomic(int)*  Futex;
    _Atomic(int)*  OperationFutex;
    OSTimestamp_t* Deadline;
    oserr_t        Result;
};

// A thread of core 0. It performs its waits one after the other.
struct TestThread {
    SchedulerObject_t Object;
    ucontext_t        Context;
    unsigned char*    Stack;
    struct TestWait   Waits[MAX_WAITS];
    int               WaitCount;
    int               Finished; // Number of waits that have returned.
};

struct TestCase {
    const char* Name;
    void      (*Function)(void);
};

static const char*        g_caseName = "setup";
static struct TestThread  g_threads[MAX_THREADS];
static struct TestThread  g_waker;
static struct TestThread* g_running; // Runs on core 0 or was selected to run there.
static ucontext_t         g_testContext;
static Scheduler_t        g_schedulers[2];
static char               g_cores[2];
static uuid_t             g_currentCore;
static OSTimestamp_t      g_now;
static OSTimestamp_t      g_deadline = { .Seconds = DEADLINE_SECONDS };
static MemorySpace_t      g_space = { .GroupGlobalHandleID = 11 };
static _Atomic(int)       g_futex;
static _Atomic(int)       g_otherFutex;
static FutexItem_t*       g_item; // The queue of g_futex.
static int                g_queueLength;

static SchedulerObject_t* g_messages[MAX_THREADS];
static int                g_messageCount;
static int                g_sentCount;
static oserr_t            g_sendResult;
static int                g_warnings;
static int                g_errors;

static void       (*g_unlockHook)(void); // Runs once, after the lock of g_unlockItem is released.
static FutexItem_t* g_unlockItem;
static void       (*g_yieldHook)(void);  // Runs once, before a thread is switched out.

static AsyncWait_t g_asyncWait;
static int         g_asyncCompleted;
static int         g_forkCount;
static oserr_t     g_forkResult;

static struct __FutexWaiter* g_record;
static struct __FutexWaiter  g_recordCopy;

// Kernel replacements. The first ones are outside the paths of this test.
SystemDomain_t*  GetCurrentDomain(void) { abort(); }
SystemMachine_t* GetMachine(void) { abort(); }
SystemCpuCore_t* CpuCoreNext(SystemCpuCore_t* core) { (void)core; abort(); }
SystemCpuState_t CpuCoreState(SystemCpuCore_t* core) { (void)core; abort(); }
void             SystemTimerStall(OSTimestamp_t* deadline) { (void)deadline; abort(); }
void             WriteVolatileMemory(volatile void* pointer, void* data, size_t length) { (void)pointer; (void)data; (void)length; abort(); }
void*            kmalloc(size_t size) { return malloc(size); }
void             kfree(void* memory) { free(memory); }
irqstate_t       ArchIrqStateDisable(void) { return 0; }
irqstate_t       ArchIrqStateRestore(irqstate_t state) { return state; }
uuid_t           ArchGetProcessorCoreId(void) { return g_currentCore; }
SystemCpuCore_t* GetProcessorCore(uuid_t coreId) { return (SystemCpuCore_t*)&g_cores[coreId]; }
SystemCpuCore_t* CpuCoreCurrent(void) { return GetProcessorCore(g_currentCore); }
uuid_t           CpuCoreId(SystemCpuCore_t* core) { return (uuid_t)((char*)core - g_cores); }
Scheduler_t*     CpuCoreScheduler(SystemCpuCore_t* core) { return &g_schedulers[CpuCoreId(core)]; }
int              ThreadIsCurrentIdle(uuid_t coreId) { (void)coreId; return 0; }
const char*      ThreadName(Thread_t* thread) { (void)thread; return "futex-test"; }
MemorySpace_t*   GetCurrentMemorySpace(void) { return &g_space; }
void             SystemTimerGetMonotonicTime(OSTimestamp_t* time) { *time = g_now; }

Thread_t*
CpuCoreCurrentThread(
    _In_ SystemCpuCore_t* core)
{
    return (Thread_t*)(CpuCoreId(core) == WAKER_CORE ? &g_waker : g_running);
}

SchedulerObject_t*
ThreadSchedulerHandle(
    _In_ Thread_t* thread)
{
    return &((struct TestThread*)thread)->Object;
}

uuid_t
ThreadCurrentHandle(void)
{
    CHECK(g_currentCore == WAITER_CORE);
    return (uuid_t)(g_running - &g_threads[0]) + 100;
}

oserr_t
GetMemorySpaceMapping(
    _In_  MemorySpace_t* space,
    _In_  vaddr_t        address,
    _In_  int            count,
    _Out_ paddr_t*       result)
{
    CHECK(space == &g_space && count == 1);
    *result = address;
    return OS_EOK;
}

void
DebugPanic(
    _In_ int         scope,
    _In_ Context_t*  context,
    _In_ const char* message, ...)
{
    puts(message);
    CHECK(!"the kernel does not panic");
    abort();
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    } else {
        CHECK(level == OSSYSLOGLEVEL_ERROR);
        g_errors++;
    }
}

static int
__IsFutexLocked(void)
{
    return g_item != NULL && atomic_load(&g_item->BlockQueueSyncObject.Current) != 0;
}

void
SpinlockConstruct(
    _In_ Spinlock_t* lock)
{
    memset(lock, 0, sizeof(*lock));
}

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* lock)
{
    CHECK(atomic_exchange(&lock->Current, 1) == 0);

    // A thread is queued on its core without the futex lock.
    if (lock == &g_schedulers[0].SyncObject || lock == &g_schedulers[1].SyncObject) {
        CHECK(!__IsFutexLocked());
    }
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* lock)
{
    void (*hook)(void) = g_unlockHook;

    // The queue only changes while the futex lock is held.
    if (g_item != NULL && lock == &g_item->BlockQueue.lock && g_item->BlockQueue.count != g_queueLength) {
        CHECK(__IsFutexLocked() && "the futex queue changed without the futex lock");
        g_queueLength = g_item->BlockQueue.count;
    }

    CHECK(atomic_exchange(&lock->Current, 0) == 1);
    if (hook != NULL && lock == &g_unlockItem->BlockQueueSyncObject) {
        uuid_t core = g_currentCore;

        g_unlockHook = NULL;
        hook();
        g_currentCore = core;
    }
}

oserr_t
TxuMessageSendStored(
    _In_ uuid_t        coreId,
    _In_ TxuMessage_t* message,
    _In_ TxuFunction_t function,
    _In_ void*         argument)
{
    SchedulerObject_t* object = argument;

    CHECK(!__IsFutexLocked() && "a thread is sent without the futex lock");
    CHECK(g_currentCore == WAKER_CORE && coreId == WAITER_CORE);
    CHECK(message == &object->WakeMessage && function == __QueueOnCoreFunction);
    CHECK(object->State == STATE_QUEUEING && "only a thread that was made ready is sent");
    CHECK(g_messageCount < MAX_THREADS);
    g_messages[g_messageCount++] = object;
    g_sentCount++;

    // The message stays queued when the interrupt could not be sent.
    return g_sendResult;
}

// The switch of core 0. The scheduler selects the next thread, and the test decides
// when that thread runs (__RunThreads).
void
ArchThreadYield(void)
{
    struct TestThread* thread = g_running;
    void             (*hook)(void) = g_yieldHook;
    clock_t            nextDeadline;

    CHECK(g_currentCore == WAITER_CORE && thread != NULL && !__IsFutexLocked());
    if (hook != NULL) {
        g_yieldHook = NULL;
        hook();
        g_currentCore = WAITER_CORE;
    }
    g_running = SchedulerAdvance(&thread->Object, 0, 0, &nextDeadline);
    swapcontext(&thread->Context, &g_testContext);
}

oserr_t
ThreadFork(
    _In_ OSAsyncContext_t* context)
{
    CHECK(context != NULL && !__IsFutexLocked() && g_queueLength == 0);
    g_forkCount++;
    return g_forkResult;
}

oserr_t
AsyncQueueReserve(
    _In_  uuid_t        handle,
    _In_  uint64_t      cookie,
    _Out_ AsyncWait_t** waitOut)
{
    CHECK(handle == ASYNC_QUEUE_ID && g_asyncWait.State == AsyncWaitState_FREE);
    g_asyncWait.Cookie = cookie;
    atomic_store(&g_asyncWait.State, AsyncWaitState_RESERVED);
    *waitOut = &g_asyncWait;
    return OS_EOK;
}

uuid_t
AsyncQueueReservationLinked(
    _In_ AsyncWait_t* wait)
{
    atomic_store(&wait->State, AsyncWaitState_QUEUED);
    return ASYNC_QUEUE_ID;
}

struct AsyncQueue*
AsyncQueueComplete(
    _In_ AsyncWait_t* wait,
    _In_ oserr_t      status)
{
    CHECK(wait == &g_asyncWait && status == OS_EOK && __IsFutexLocked());
    atomic_store(&wait->State, AsyncWaitState_FREE);
    g_asyncCompleted++;
    return (struct AsyncQueue*)wait;
}

void    AsyncQueueWakeWaiters(struct AsyncQueue* queue) { (void)queue; CHECK(!__IsFutexLocked()); }
void    AsyncQueueReservationCancel(AsyncWait_t* wait) { (void)wait; abort(); }
void    AsyncQueueForget(AsyncWait_t* wait) { (void)wait; abort(); }
oserr_t ReleaseGlobalHandle(uuid_t handle) { CHECK(handle == ASYNC_QUEUE_ID); return OS_EOK; }

// Test helpers.

static void
__ThreadMain(
    _In_ int index)
{
    struct TestThread* thread = &g_threads[index];

    while (thread->Finished < thread->WaitCount) {
        struct TestWait* wait = &thread->Waits[thread->Finished];

        wait->Result = FutexWait(
            NULL,
            wait->Futex,
            0,
            wait->OperationFutex != NULL ? FUTEX_FLAG_OP : 0,
            wait->OperationFutex,
            1,
            FUTEX_OP(FUTEX_OP_ADD, OPERATION_VALUE, 0, 0),
            wait->Deadline
        );
        thread->Finished++;
    }

    // The thread has ended and is not queued again.
    g_running = NULL;
    swapcontext(&thread->Context, &g_testContext);
    abort();
}

// Runs every thread that the scheduler of core 0 selects, until it selects none.
static void
__RunThreads(void)
{
    clock_t nextDeadline;

    g_currentCore = WAITER_CORE;
    for (;;) {
        if (g_running == NULL) {
            g_running = SchedulerAdvance(NULL, 1, 0, &nextDeadline);
        }
        if (g_running == NULL) {
            break;
        }
        CHECK(g_running->Object.State == STATE_RUNNING);
        swapcontext(&g_testContext, &g_running->Context);
    }
    g_currentCore = WAKER_CORE;
}

static void
__AddWait(
    _In_ int            index,
    _In_ _Atomic(int)*  futex,
    _In_ OSTimestamp_t* deadline)
{
    struct TestThread* thread = &g_threads[index];

    CHECK(thread->WaitCount < MAX_WAITS);
    thread->Waits[thread->WaitCount].Futex    = futex;
    thread->Waits[thread->WaitCount].Deadline = deadline;
    thread->Waits[thread->WaitCount].Result   = OS_EUNKNOWN;
    thread->WaitCount++;
}

// Starts a thread. It runs until it blocks.
static void
__StartThread(
    _In_ int index)
{
    struct TestThread* thread = &g_threads[index];

    CHECK(g_running == NULL);
    ELEMENT_INIT(&thread->Object.Header, 0, &thread->Object);
    thread->Object.State         = STATE_RUNNING;
    thread->Object.CoreId        = WAITER_CORE;
    thread->Object.TimeSlice     = SCHEDULER_TIMESLICE_INITIAL;
    thread->Object.TimeSliceLeft = SCHEDULER_TIMESLICE_INITIAL;
    thread->Object.Object        = thread;

    CHECK(getcontext(&thread->Context) == 0);
    thread->Context.uc_stack.ss_sp   = thread->Stack;
    thread->Context.uc_stack.ss_size = TEST_STACK_SIZE;
    thread->Context.uc_link          = NULL;
    makecontext(&thread->Context, (void (*)(void))__ThreadMain, 1, index);
    g_running = thread;
    __RunThreads();
}

// Starts a thread that waits once on g_futex.
static void
__StartWaiter(
    _In_ int            index,
    _In_ OSTimestamp_t* deadline)
{
    __AddWait(index, &g_futex, deadline);
    __StartThread(index);
    CHECK(g_threads[index].Object.State == STATE_BLOCKED && g_threads[index].Finished == 0);
}

// The timer interrupt of core 0 after the deadline of the waiters has passed. The
// threads that time out are queued, but do not run yet.
static void
__PassDeadline(void)
{
    uuid_t core = g_currentCore;

    g_currentCore = WAITER_CORE;
    g_now.Seconds = DEADLINE_SECONDS + 1;
    (void)__UpdateSleepQueue(&g_schedulers[WAITER_CORE], &g_now);
    CHECK(g_schedulers[WAITER_CORE].SleepQueue.Head == NULL);
    g_currentCore = core;
}

// Core 0 handles the messages that were sent to it.
static void
__DeliverMessages(void)
{
    g_currentCore = WAITER_CORE;
    for (int i = 0; i < g_messageCount; i++) {
        __QueueOnCoreFunction(g_messages[i]);
    }
    g_messageCount = 0;
    g_currentCore = WAKER_CORE;
}

static void
__DeliverAndRun(void)
{
    __DeliverMessages();
    __RunThreads();
}

static int
__HasReturned(
    _In_ int     index,
    _In_ oserr_t result)
{
    return g_threads[index].Finished == 1 && g_threads[index].Waits[0].Result == result;
}

static int
__IsAsleep(
    _In_ int index)
{
    return g_threads[index].Finished == 0 && g_threads[index].Object.State == STATE_BLOCKED;
}

// The queue is empty, nobody waits and nothing was logged.
static void
__CheckAllDone(void)
{
    CHECK(list_count(&g_item->BlockQueue) == 0 && g_item->BlockQueue.head == NULL);
    CHECK(g_item->BlockQueue.tail == NULL);
    CHECK(atomic_load(&g_item->Waiters) == 0);
    CHECK(g_messageCount == 0 && g_unlockHook == NULL && g_yieldHook == NULL);
    CHECK(g_warnings == 0 && g_errors == 0);
}

static struct __FutexWaiter*
__FirstRecord(void)
{
    element_t* element = list_front(&g_item->BlockQueue);

    CHECK(element != NULL && element->key == 0);
    return element->value;
}

// The cases.

static void
__TestWake(void)
{
    __StartWaiter(0, NULL);
    CHECK(list_count(&g_item->BlockQueue) == 1 && atomic_load(&g_item->Waiters) == 1);
    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK);
    CHECK(g_sentCount == 1 && g_threads[0].Object.State == STATE_QUEUEING);
    CHECK(list_count(&g_item->BlockQueue) == 0);
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EOK));
    CHECK(FutexWake(&g_futex, 1, 0) == OS_ENOENT);
    __CheckAllDone();
}

static void
__TestTimeout(void)
{
    __StartWaiter(0, &g_deadline);
    __PassDeadline();
    __RunThreads();
    CHECK(__HasReturned(0, OS_ETIMEOUT));
    CHECK(list_count(&g_item->BlockQueue) == 0 && "the thread took itself off the queue");
    CHECK(FutexWake(&g_futex, 1, 0) == OS_ENOENT && g_sentCount == 0);
    __CheckAllDone();
}

// The reported fault. Before the change thread 0 returned OS_ETIMEOUT here, although
// it had used up the wake, and thread 1 stayed asleep.
static void
__TestTimeoutAfterTake(void)
{
    __StartWaiter(0, &g_deadline);
    __StartWaiter(1, NULL);

    g_unlockHook = __PassDeadline;
    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK && g_unlockHook == NULL);
    CHECK(g_sentCount == 1 && g_messages[0] == &g_threads[0].Object);
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EOK) && __IsAsleep(1));
    CHECK(list_count(&g_item->BlockQueue) == 1 && atomic_load(&g_item->Waiters) == 1);

    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK);
    __DeliverAndRun();
    CHECK(__HasReturned(1, OS_EOK));
    __CheckAllDone();
}

static void
__TestTimeoutBeforeTake(void)
{
    __StartWaiter(0, &g_deadline);
    __StartWaiter(1, NULL);

    __PassDeadline();
    CHECK(g_threads[0].Object.State == STATE_QUEUED);
    CHECK(g_threads[0].Object.TimeoutReason == OS_ETIMEOUT);
    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK);
    CHECK(__IsAsleep(1) && list_count(&g_item->BlockQueue) == 1 && "the timed out thread counts");
    CHECK(g_sentCount == 0 && "a thread that is already ready is not sent");
    __RunThreads();
    CHECK(__HasReturned(0, OS_EOK) && "a thread that a waker took was woken");

    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK);
    __DeliverAndRun();
    CHECK(__HasReturned(1, OS_EOK));
    __CheckAllDone();
}

static void
__TestWakeAll(void)
{
    __StartWaiter(0, &g_deadline);
    __StartWaiter(1, NULL);
    __StartWaiter(2, NULL);

    __PassDeadline();
    CHECK(FutexWake(&g_futex, INT_MAX, 0) == OS_EOK);
    CHECK(g_sentCount == 2 && "the wake goes on after a timed out thread");
    CHECK(list_count(&g_item->BlockQueue) == 0);
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EOK) && __HasReturned(1, OS_EOK) && __HasReturned(2, OS_EOK));
    __CheckAllDone();
}

// A signal from the waker's core, or a request to end the thread.
static void
__Expedite(void)
{
    SchedulerExpediteObject(&g_threads[0].Object);
}

static void
__TestExpediteAlone(void)
{
    __StartWaiter(0, NULL);
    __Expedite();
    CHECK(g_sentCount == 1);
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EINTERRUPTED));
    CHECK(FutexWake(&g_futex, 1, 0) == OS_ENOENT);
    __CheckAllDone();
}

static void
__TestExpediteBeforeTake(void)
{
    __StartWaiter(0, NULL);
    __StartWaiter(1, NULL);

    __Expedite();
    CHECK(g_threads[0].Object.State == STATE_QUEUEING && g_sentCount == 1);
    CHECK(FutexWake(&g_futex, INT_MAX, 0) == OS_EOK);
    CHECK(g_sentCount == 2 && g_messages[1] == &g_threads[1].Object);
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EOK) && __HasReturned(1, OS_EOK));
    __CheckAllDone();
}

static void
__TestExpediteAfterTake(void)
{
    __StartWaiter(0, NULL);
    __StartWaiter(1, NULL);

    g_unlockHook = __Expedite;
    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK && g_unlockHook == NULL);
    CHECK(g_sentCount == 1 && g_messages[0] == &g_threads[0].Object);
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EOK) && __IsAsleep(1));

    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK);
    __DeliverAndRun();
    CHECK(__HasReturned(1, OS_EOK));
    __CheckAllDone();
}

static void
__CheckStateAtUnlock(void)
{
    CHECK(g_threads[0].Object.State == STATE_QUEUEING && "the state changes under the futex lock");
    CHECK(g_sentCount == 0 && "the thread is sent after the futex lock is released");
}

static void
__TestLockOrder(void)
{
    __StartWaiter(0, NULL);
    g_unlockHook = __CheckStateAtUnlock;
    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK && g_unlockHook == NULL);
    CHECK(g_sentCount == 1);
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EOK));
    __CheckAllDone();
}

// Core 0 handles the deadline and runs all it can. Then the record of the thread is
// overwritten with one that names another thread, as if its stack was used again.
static void
__TryToLeaveWait(void)
{
    __PassDeadline();
    __RunThreads();
    CHECK(g_threads[0].Finished == 0 && "the thread cannot leave the wait before it is sent");
    CHECK(g_threads[0].Object.State == STATE_QUEUEING);

    g_recordCopy = *g_record;
    g_record->SchedulerObject = &g_threads[1].Object;
    g_record->ThreadId        = UUID_INVALID;
    g_record->State           = __FUTEX_WAITER_QUEUED;
}

static void
__TestLaterWait(void)
{
    __AddWait(0, &g_futex, &g_deadline);
    __AddWait(0, &g_otherFutex, NULL);
    __StartThread(0);

    // The thread that the overwritten record names. It waits somewhere else.
    __AddWait(1, &g_otherFutex, NULL);
    __StartThread(1);
    g_threads[1].Object.State = STATE_QUEUEING;

    g_record = __FirstRecord();
    g_unlockHook = __TryToLeaveWait;
    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK && g_unlockHook == NULL);
    CHECK(g_sentCount == 1);
    CHECK(g_messages[0] == &g_threads[0].Object && "the record is not read after the unlock");
    *g_record = g_recordCopy;
    g_threads[1].Object.State = STATE_BLOCKED;

    // The first wait was woken. The second one sleeps and no wake is on its way.
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EOK));
    CHECK(g_threads[0].Object.State == STATE_BLOCKED && g_messageCount == 0);
    __CheckAllDone();
    CHECK(FutexWake(&g_otherFutex, INT_MAX, 0) == OS_EOK);
    __DeliverAndRun();
    CHECK(g_threads[0].Finished == 2 && g_threads[0].Waits[1].Result == OS_EOK);
    CHECK(__HasReturned(1, OS_EOK));
}

static void
__WakeBeforeSwitch(void)
{
    CHECK(g_threads[0].Object.State == STATE_BLOCKING);
    g_currentCore = WAKER_CORE;
    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK);
    CHECK(g_threads[0].Object.State == STATE_RUNNING);
    CHECK(g_sentCount == 0 && "a cancelled block sends nothing");
}

static void
__TestWakeBeforeSwitch(void)
{
    __AddWait(0, &g_futex, &g_deadline);
    g_yieldHook = __WakeBeforeSwitch;
    __StartThread(0);
    CHECK(__HasReturned(0, OS_EOK));
    CHECK(g_schedulers[WAITER_CORE].SleepQueue.Head == NULL);
    __CheckAllDone();
}

static void
__CheckOnlyAsyncRecord(void)
{
    CHECK(list_count(&g_item->BlockQueue) == 1 && atomic_load(&g_asyncWait.State) == AsyncWaitState_QUEUED);
    CHECK(g_item->BlockQueue.head == &g_asyncWait.Header && g_item->BlockQueue.tail == &g_asyncWait.Header);
    CHECK(g_asyncWait.Header.next == NULL && g_asyncWait.Header.previous == NULL);
}

static void
__TestAsyncRecord(void)
{
    OSAsyncContext_t context = { .NotificationHandle = ASYNC_QUEUE_ID, .ErrorCode = OS_ESCSTARTED };

    // The timeout comes first for thread 0.
    CHECK(FutexWaitAsync(&context, &g_futex, 0, 0) == OS_EFORKED);
    __StartWaiter(0, &g_deadline);
    __PassDeadline();
    CHECK(FutexWakeThreads(&g_futex, INT_MAX, 0) == OS_EOK && g_sentCount == 0);
    __CheckOnlyAsyncRecord();
    __RunThreads();
    CHECK(__HasReturned(0, OS_EOK));
    __CheckOnlyAsyncRecord();

    // The wake comes first for thread 1.
    g_now.Seconds = 1;
    __StartWaiter(1, &g_deadline);
    g_unlockHook = __PassDeadline;
    CHECK(FutexWakeThreads(&g_futex, 1, 0) == OS_EOK && g_sentCount == 1);
    __DeliverAndRun();
    CHECK(__HasReturned(1, OS_EOK));
    __CheckOnlyAsyncRecord();

    CHECK(FutexWakeThreads(&g_futex, INT_MAX, 0) == OS_ENOENT && g_asyncCompleted == 0);
    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK && g_asyncCompleted == 1);
    __CheckAllDone();
}

static void
__TestSchedulerLeavesQueue(void)
{
    __StartWaiter(0, &g_deadline);
    CHECK(list_count(&g_item->BlockQueue) == 1);
    __PassDeadline();
    CHECK(list_count(&g_item->BlockQueue) == 1 && "a timeout leaves the futex queue alone");
    CHECK(__FirstRecord()->State == __FUTEX_WAITER_QUEUED);
    __RunThreads();
    CHECK(__HasReturned(0, OS_ETIMEOUT) && list_count(&g_item->BlockQueue) == 0);

    g_threads[0].WaitCount = 0;
    g_threads[0].Finished  = 0;
    __StartWaiter(0, NULL);
    __Expedite();
    CHECK(list_count(&g_item->BlockQueue) == 1 && "a signal leaves the futex queue alone");
    CHECK(__FirstRecord()->State == __FUTEX_WAITER_QUEUED);
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EINTERRUPTED) && list_count(&g_item->BlockQueue) == 0);
    __CheckAllDone();
}

// The interrupt to core 0 cannot be sent. Every thread is still made ready, each
// failure is logged and the wake returns the error.
static void
__TestSendFailure(void)
{
    __StartWaiter(0, NULL);
    __StartWaiter(1, NULL);
    g_sendResult = OS_EUNKNOWN;
    CHECK(FutexWake(&g_futex, INT_MAX, 0) == OS_EUNKNOWN);
    CHECK(g_sentCount == 2 && "the wake goes on after a failed send");
    CHECK(g_errors == 2 && g_warnings == 0);
    g_errors = 0;
    __DeliverAndRun();
    CHECK(__HasReturned(0, OS_EOK) && __HasReturned(1, OS_EOK));
    __CheckAllDone();
}

// The wake of the operation has released the lock of the other futex.
static void
__CheckOperationBeforeWake(void)
{
    CHECK(atomic_load(&g_otherFutex) == OPERATION_VALUE && "the operation is applied before its wake");
}

// The thread has just released the lock of g_futex. It is in the queue, and the
// operation comes after that.
static void
__CheckQueuedBeforeOperation(void)
{
    CHECK(list_count(&g_item->BlockQueue) == 1 && "the thread is queued before the operation");
    CHECK(atomic_load(&g_otherFutex) == 0 && "the operation comes after the unlock");
    CHECK(g_threads[0].Object.State == STATE_BLOCKED && g_threads[1].Object.State == STATE_BLOCKING);
    g_unlockItem = FutexGetNodeLocked(__GetBucket((uintptr_t)&g_otherFutex), (uintptr_t)&g_otherFutex, UUID_INVALID);
    CHECK(g_unlockItem != NULL);
    g_unlockHook = __CheckOperationBeforeWake;
}

static void
__CheckOperationBeforeSwitch(void)
{
    CHECK(atomic_load(&g_otherFutex) == OPERATION_VALUE && "the operation is applied before the switch");
    CHECK(g_threads[0].Object.State == STATE_QUEUED && "the operation wakes a waiter before the switch");
    CHECK(g_threads[1].Object.State == STATE_BLOCKING);
}

static void
__TestOperation(void)
{
    __AddWait(0, &g_otherFutex, NULL);
    __StartThread(0);
    CHECK(__IsAsleep(0));

    // Thread 1 blocks on g_futex. Its operation changes g_otherFutex and wakes thread 0.
    __AddWait(1, &g_futex, NULL);
    g_threads[1].Waits[0].OperationFutex = &g_otherFutex;
    g_unlockHook = __CheckQueuedBeforeOperation;
    g_yieldHook  = __CheckOperationBeforeSwitch;
    __StartThread(1);
    CHECK(g_unlockHook == NULL && g_yieldHook == NULL && g_sentCount == 0);
    CHECK(__HasReturned(0, OS_EOK) && __IsAsleep(1));
    CHECK(atomic_load(&g_otherFutex) == OPERATION_VALUE && "the operation is applied once");

    CHECK(FutexWake(&g_futex, 1, 0) == OS_EOK);
    __DeliverAndRun();
    CHECK(__HasReturned(1, OS_EOK));
    __CheckAllDone();
}

static void
__TestFork(void)
{
    OSAsyncContext_t   context = { .NotificationHandle = ASYNC_QUEUE_ID, .ErrorCode = OS_ESCSTARTED };
    struct TestThread* thread = &g_threads[0];

    // The thread that made the call returns at once, and nothing is queued for it.
    thread->Object.State = STATE_RUNNING;
    g_running = thread;
    g_currentCore = WAITER_CORE;
    g_forkResult = OS_EOK;
    CHECK(FutexWait(&context, &g_futex, 0, 0, NULL, 0, 0, NULL) == OS_EFORKED);
    CHECK(g_forkCount == 1 && thread->Object.State == STATE_RUNNING);
    CHECK(list_count(&g_item->BlockQueue) == 0 && atomic_load(&g_item->Waiters) == 1);

    // The copy of the thread waits for it. Its count is the one that is left.
    atomic_fetch_sub(&g_item->Waiters, 1);
    g_running = NULL;
    __CheckAllDone();
}

static const struct TestCase g_cases[] = {
    { "wake",                   __TestWake },
    { "timeout",                __TestTimeout },
    { "timeout-after-take",     __TestTimeoutAfterTake },
    { "timeout-before-take",    __TestTimeoutBeforeTake },
    { "wake-all",               __TestWakeAll },
    { "expedite-alone",         __TestExpediteAlone },
    { "expedite-before-take",   __TestExpediteBeforeTake },
    { "expedite-after-take",    __TestExpediteAfterTake },
    { "lock-order",             __TestLockOrder },
    { "later-wait",             __TestLaterWait },
    { "wake-before-switch",     __TestWakeBeforeSwitch },
    { "async-record",           __TestAsyncRecord },
    { "scheduler-leaves-queue", __TestSchedulerLeavesQueue },
    { "send-failure",           __TestSendFailure },
    { "operation",              __TestOperation },
    { "fork",                   __TestFork }
};

static void
__Reset(void)
{
    for (int i = 0; i < MAX_THREADS; i++) {
        unsigned char* stack = g_threads[i].Stack;

        memset(&g_threads[i], 0, sizeof(g_threads[i]));
        g_threads[i].Stack = stack;
    }
    memset(&g_schedulers[0], 0, sizeof(g_schedulers));
    memset(&g_asyncWait, 0, sizeof(g_asyncWait));
    g_now            = (OSTimestamp_t) { .Seconds = 1 };
    g_currentCore    = WAKER_CORE;
    g_running        = NULL;
    g_messageCount   = 0;
    g_sentCount      = 0;
    g_sendResult     = OS_EOK;
    g_warnings       = 0;
    g_errors         = 0;
    g_asyncCompleted = 0;
    g_forkCount      = 0;
    g_unlockItem     = g_item;
    atomic_store(&g_otherFutex, 0);
}

int
main(
    int    argc,
    char** argv)
{
    int count = 0;

    for (int i = 0; i < MAX_THREADS; i++) {
        g_threads[i].Stack = malloc(TEST_STACK_SIZE);
        CHECK(g_threads[i].Stack != NULL);
    }
    FutexInitialize();
    g_item = FutexCreateNode(__GetBucket((uintptr_t)&g_futex), (uintptr_t)&g_futex, UUID_INVALID);
    CHECK(g_item != NULL);

    for (int i = 0; i < SIZEOF_ARRAY(g_cases); i++) {
        if (argc > 1 && strcmp(argv[1], g_cases[i].Name) != 0) {
            continue;
        }
        g_caseName = g_cases[i].Name;
        __Reset();
        g_cases[i].Function();
        count++;
    }
    CHECK(count > 0);
    printf("Futex wake and timeout: %d cases passed\n", count);
    return 0;
}
