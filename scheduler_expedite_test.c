/**
 * Break a block with SchedulerExpediteObject from the core of the thread and from
 * another core, with the real kernel/components/scheduler.c.
 *
 * There are two cores and one scheduled thread. Each case says which core the thread
 * belongs to. The test itself plays that core: it blocks the thread and makes the
 * switch. The call to SchedulerExpediteObject runs in a host
 * thread of its own, which plays the core it is made on. That is needed because the
 * call waits in a busy loop when the block is still under way on another core.
 *
 * Signals between the two host threads put the steps in order. A caller can be stopped
 * at two places: before it exchanges the state of the thread, and before it takes the
 * lock of a wait queue. Only "the caller still waits" needs time. A correct scheduler
 * can never fail that check, because the switch it waits for has not been made.
 */
#include <arch/cpu.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// The libc headers of Vali define these. This test uses the ones of the host.
#define PRIxIN    "lx"
#define MIN(a, b) (((a) < (b)) ? (a) : (b))

#ifndef SCHEDULER_SOURCE
#define SCHEDULER_SOURCE "../kernel/components/scheduler.c"
#endif

static _Bool __CompareExchange(_Atomic(int)* object, int* expected, int desired);

// Every exchange in scheduler.c goes through the test, so a caller can be stopped right
// before it. The headers come first, as their own exchanges stay as they are.
#include <component/cpu.h>
#include <scheduler.h>
#pragma push_macro("atomic_compare_exchange_strong")
#undef atomic_compare_exchange_strong
#define atomic_compare_exchange_strong(object, expected, desired) __CompareExchange(object, expected, desired)
#include SCHEDULER_SOURCE
#pragma pop_macro("atomic_compare_exchange_strong")
#include "../librt/libds/list.c"

#define CORE_COUNT         2
#define QUEUE_COUNT        2
#define REBLOCK_ROUNDS     200
#define STILL_WAITING_NS   (100 * 1000 * 1000)
#define WAIT_LIMIT_SECONDS 10 // Only ends a broken run.

// The other host thread may still run when a check fails, so leave without the exit
// handlers.
#define CHECK_TEXT(condition, text) do { if (!(condition)) { \
    printf("%s, line %d: %s\n", g_caseName, __LINE__, text); fflush(stdout); _exit(1); \
} } while (0)
#define CHECK(condition) CHECK_TEXT(condition, #condition)

// Counts how often it was raised, and a thread can wait for that. The host's
// <semaphore.h> can't be used, as the kernel has a header with that name.
struct __Signal {
    pthread_mutex_t Lock;
    pthread_cond_t  Raised;
    int             Count;
};

enum __StopPoint {
    __StopPoint_NONE,
    __StopPoint_EXCHANGE,  // Before the first exchange of the state.
    __StopPoint_QUEUE_LOCK // Before the lock of a wait queue is taken.
};

// One call to SchedulerExpediteObject on Core. Arrived is raised when the caller
// reaches StopPoint, and it goes on when Open is raised. Removals counts how often it
// took the lock of a wait queue, which it only does to remove the thread. Removals and
// Sends are read after the caller has returned.
struct __Caller {
    pthread_t        Thread;
    uuid_t           Core;
    enum __StopPoint StopPoint;
    struct __Signal  Started;
    struct __Signal  Arrived;
    struct __Signal  Open;
    struct __Signal  Returned;
    int              Removals;
    int              Sends;
};

// ThreadCore is the core that the thread belongs to in this case.
struct __TestCase {
    const char* Name;
    uuid_t      ThreadCore;
    void      (*Function)(void);
};

static const char*              g_caseName = "setup";
static SchedulerObject_t        g_object;
static list_t                   g_queues[QUEUE_COUNT];
static Scheduler_t              g_schedulers[CORE_COUNT];
static char                     g_cores[CORE_COUNT];
static uuid_t                   g_threadCore; // The core of the thread. Set before a case starts.
static uuid_t                   g_otherCore;  // The one that is left.
static _Thread_local uuid_t           g_currentCore;
static _Thread_local struct __Caller* g_caller; // NULL on the thread of the test.

static void
__SignalConstruct(
    _In_ struct __Signal* signal)
{
    pthread_mutex_init(&signal->Lock, NULL);
    pthread_cond_init(&signal->Raised, NULL);
    signal->Count = 0;
}

static void
__SignalRaise(
    _In_ struct __Signal* signal)
{
    pthread_mutex_lock(&signal->Lock);
    signal->Count++;
    pthread_cond_broadcast(&signal->Raised);
    pthread_mutex_unlock(&signal->Lock);
}

static int
__SignalIsRaised(
    _In_ struct __Signal* signal)
{
    int count;

    pthread_mutex_lock(&signal->Lock);
    count = signal->Count;
    pthread_mutex_unlock(&signal->Lock);
    return count != 0;
}

// Returns 0 if the signal was not raised within the limit.
static int
__SignalWait(
    _In_ struct __Signal* signal)
{
    struct timespec limit;
    int             status = 0;
    int             count;

    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += WAIT_LIMIT_SECONDS;
    pthread_mutex_lock(&signal->Lock);
    while (signal->Count == 0 && status == 0) {
        status = pthread_cond_timedwait(&signal->Raised, &signal->Lock, &limit);
    }
    count = signal->Count;
    pthread_mutex_unlock(&signal->Lock);
    return count != 0;
}

// Stops the calling host thread if it is a caller that has to stop here. It stops once.
static void
__StopAt(
    _In_ enum __StopPoint stopPoint)
{
    if (g_caller == NULL || g_caller->StopPoint != stopPoint) {
        return;
    }
    g_caller->StopPoint = __StopPoint_NONE;
    __SignalRaise(&g_caller->Arrived);
    CHECK_TEXT(__SignalWait(&g_caller->Open), "the test lets the caller go on");
}

static _Bool
__CompareExchange(
    _In_ _Atomic(int)* object,
    _In_ int*          expected,
    _In_ int           desired)
{
    if (object == &g_object.State) {
        __StopAt(__StopPoint_EXCHANGE);
    }
    return atomic_compare_exchange_strong(object, expected, desired);
}

// Kernel replacements. The first ones are outside the paths of this test.
SystemDomain_t*  GetCurrentDomain(void) { abort(); }
SystemMachine_t* GetMachine(void) { abort(); }
SystemCpuCore_t* CpuCoreNext(SystemCpuCore_t* core) { (void)core; abort(); }
SystemCpuState_t CpuCoreState(SystemCpuCore_t* core) { (void)core; abort(); }
void             SystemTimerStall(OSTimestamp_t* deadline) { (void)deadline; abort(); }
void             WriteVolatileMemory(volatile void* pointer, void* data, size_t length) { (void)pointer; (void)data; (void)length; abort(); }
void*            kmalloc(size_t size) { (void)size; abort(); }
void             kfree(void* memory) { (void)memory; abort(); }
void             ArchThreadYield(void) { abort(); }
uuid_t           ArchProcessorCoreId(void) { return g_currentCore; }
SystemCpuCore_t* GetProcessorCore(uuid_t coreId) { return (SystemCpuCore_t*)&g_cores[coreId]; }
SystemCpuCore_t* CpuCoreCurrent(void) { return GetProcessorCore(g_currentCore); }
uuid_t           CpuCoreId(SystemCpuCore_t* core) { return (uuid_t)((char*)core - g_cores); }
Scheduler_t*     CpuCoreScheduler(SystemCpuCore_t* core) { return &g_schedulers[CpuCoreId(core)]; }
int              ThreadIsCurrentIdle(uuid_t coreId) { (void)coreId; return 0; }
const char*      ThreadName(Thread_t* thread) { (void)thread; return "expedite-test"; }
void             SystemTimerGetMonotonicTime(OSTimestamp_t* time) { time->Seconds = 1; time->Nanoseconds = 0; }

Thread_t*
CpuCoreCurrentThread(
    _In_ SystemCpuCore_t* core)
{
    CHECK(CpuCoreId(core) == g_threadCore);
    return (Thread_t*)&g_object;
}

SchedulerObject_t*
ThreadSchedulerHandle(
    _In_ Thread_t* thread)
{
    return (SchedulerObject_t*)thread;
}

void
DebugPanic(
    _In_ int         scope,
    _In_ Context_t*  context,
    _In_ const char* message, ...)
{
    CHECK_TEXT(0, message);
    abort();
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    CHECK_TEXT(0, format);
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
    int isQueueLock = lock == &g_queues[0].lock || lock == &g_queues[1].lock;

    CHECK(isQueueLock || lock == &g_schedulers[g_threadCore].SyncObject);
    if (g_caller != NULL && isQueueLock) {
        g_caller->Removals++;

        // The fault: the thread already runs again, and the caller has yet to take it
        // off its queue and to store the reason.
        CHECK_TEXT(g_caller->Core == g_threadCore || atomic_load(&g_object.State) == STATE_QUEUEING,
                   "the thread cannot run while a caller on another core breaks its block");
        __StopAt(__StopPoint_QUEUE_LOCK);
    }
    while (atomic_exchange(&lock->Current, 1) != 0) { }
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* lock)
{
    CHECK(atomic_exchange(&lock->Current, 0) == 1);
}

// The message stays with the caller until __DeliverWake.
oserr_t
TxuMessageSendStored(
    _In_ uuid_t        coreId,
    _In_ TxuMessage_t* message,
    _In_ TxuFunction_t function,
    _In_ void*         argument)
{
    CHECK(g_caller != NULL && g_caller->Core == g_otherCore && coreId == g_threadCore);
    CHECK(argument == &g_object && message == &g_object.WakeMessage && function == __QueueOnCoreFunction);
    CHECK(atomic_load(&g_object.State) == STATE_QUEUEING);
    CHECK_TEXT(g_object.TimeoutReason == OS_EINTERRUPTED, "the reason is stored before the send");
    CHECK_TEXT(g_queues[0].count == 0 && g_queues[1].count == 0, "the thread is off its queue before the send");
    g_caller->Sends++;
    return OS_EOK;
}

// Test helpers.

static void
__Reset(void)
{
    memset(&g_schedulers[0], 0, sizeof(g_schedulers));
    memset(&g_object, 0, sizeof(g_object));
    ELEMENT_INIT(&g_object.Header, 0, &g_object);
    atomic_store(&g_object.State, STATE_RUNNING);
    g_object.CoreId        = g_threadCore;
    g_object.TimeSlice     = SCHEDULER_TIMESLICE_INITIAL;
    g_object.TimeSliceLeft = SCHEDULER_TIMESLICE_INITIAL;
    g_object.Object        = &g_object;
    for (int i = 0; i < QUEUE_COUNT; i++) {
        list_construct(&g_queues[i]);
    }
}

static void*
__CallerMain(
    _In_ void* context)
{
    struct __Caller* caller = context;

    g_caller      = caller;
    g_currentCore = caller->Core;
    __SignalRaise(&caller->Started);
    SchedulerExpediteObject(&g_object);
    __SignalRaise(&caller->Returned);
    return NULL;
}

static void
__StartCaller(
    _In_ struct __Caller* caller,
    _In_ uuid_t           core,
    _In_ enum __StopPoint stopPoint)
{
    memset(caller, 0, sizeof(*caller));
    caller->Core      = core;
    caller->StopPoint = stopPoint;
    __SignalConstruct(&caller->Started);
    __SignalConstruct(&caller->Arrived);
    __SignalConstruct(&caller->Open);
    __SignalConstruct(&caller->Returned);
    CHECK(pthread_create(&caller->Thread, NULL, __CallerMain, caller) == 0);
    CHECK(__SignalWait(&caller->Started));
}

static void
__WaitForArrival(
    _In_ struct __Caller* caller)
{
    CHECK_TEXT(__SignalWait(&caller->Arrived), "the caller reaches its stop point");
}

static void
__WaitForReturn(
    _In_ struct __Caller* caller)
{
    CHECK_TEXT(__SignalWait(&caller->Returned), "the caller returns");
    CHECK(pthread_join(caller->Thread, NULL) == 0);
}

// Makes a call that does not have to wait for anything.
static void
__CallExpedite(
    _In_ struct __Caller* caller,
    _In_ uuid_t           core)
{
    __StartCaller(caller, core, __StopPoint_NONE);
    __WaitForReturn(caller);
}

static int
__IsOnQueue(
    _In_ int index)
{
    return list_count(&g_queues[index]) == 1 && list_front(&g_queues[index]) == &g_object.Header;
}

static int
__AreQueuesEmpty(void)
{
    for (int i = 0; i < QUEUE_COUNT; i++) {
        if (list_count(&g_queues[i]) != 0 || g_queues[i].head != NULL || g_queues[i].tail != NULL) {
            return 0;
        }
    }
    return 1;
}

// The thread starts a block. It has not been switched out yet.
static void
__Block(
    _In_ list_t* queue)
{
    CHECK(SchedulerBlock(queue, NULL) == OS_EOK);
    CHECK(atomic_load(&g_object.State) == STATE_BLOCKING);
}

// The core of the thread switches the blocked thread out. No other thread is ready.
static void
__SwitchOut(void)
{
    clock_t deadline;

    CHECK(SchedulerAdvance(&g_object, 0, 0, &deadline) == NULL);
}

// The core of the thread selects it. It must be the only thread that is ready.
static void
__SwitchIn(void)
{
    clock_t deadline;

    CHECK(SchedulerAdvance(NULL, 1, 0, &deadline) == &g_object);
    CHECK(atomic_load(&g_object.State) == STATE_RUNNING);
}

// The core of the thread handles the wake that was sent to it, and the thread runs again.
static void
__DeliverWake(void)
{
    __QueueOnCoreFunction(&g_object);
    __SwitchIn();
}

// Nothing of the block may have changed while the switch is missing.
static void
__CheckStillWaiting(
    _In_ struct __Caller* caller,
    _In_ int              queue)
{
    struct timespec delay = { .tv_nsec = STILL_WAITING_NS };

    nanosleep(&delay, NULL);
    CHECK_TEXT(!__SignalIsRaised(&caller->Returned), "the caller still waits for the switch");
    CHECK(atomic_load(&g_object.State) == STATE_BLOCKING);
    CHECK(g_object.TimeoutReason == OS_EOK);
    CHECK(queue < 0 ? __AreQueuesEmpty() : __IsOnQueue(queue));
}

// The caller broke the block and the thread runs again with that result. removals is 0
// for a block without a queue.
static void
__CheckBroken(
    _In_ struct __Caller* caller,
    _In_ int              removals)
{
    CHECK_TEXT(atomic_load(&g_object.State) == STATE_QUEUEING, "the block is broken");
    CHECK_TEXT(__AreQueuesEmpty(), "the thread is off its queue");
    CHECK_TEXT(g_object.TimeoutReason == OS_EINTERRUPTED, "the reason is stored");
    CHECK(caller->Removals == removals);
    CHECK_TEXT(caller->Sends == 1, "one wake is sent");
    __DeliverWake();
    CHECK(SchedulerGetTimeoutReason() == OS_EINTERRUPTED);
}

static void
__CheckNothingDone(
    _In_ struct __Caller* caller)
{
    CHECK_TEXT(caller->Removals == 0, "the caller removes nothing");
    CHECK_TEXT(caller->Sends == 0, "the caller sends nothing");
}

// The cases.

static void
__TestOtherCoreWaits(void)
{
    struct __Caller caller;

    __Block(&g_queues[0]);
    __StartCaller(&caller, g_otherCore, __StopPoint_NONE);
    __CheckStillWaiting(&caller, 0);
    __SwitchOut();
    __WaitForReturn(&caller);
    __CheckBroken(&caller, 1);
}

// ThreadingAdvance cancels the block on the core of the thread before the switch.
static void
__TestOtherCoreOwnCancel(void)
{
    struct __Caller caller;

    __Block(&g_queues[0]);
    __StartCaller(&caller, g_otherCore, __StopPoint_NONE);
    __CheckStillWaiting(&caller, 0);
    SchedulerExpediteObject(&g_object);
    __WaitForReturn(&caller);
    __CheckNothingDone(&caller);
    CHECK(atomic_load(&g_object.State) == STATE_RUNNING && __AreQueuesEmpty());
    CHECK(SchedulerGetTimeoutReason() == OS_EINTERRUPTED);
}

// The caller has seen the completed block, but a waker is faster. The waker takes the
// thread off its queue first, as MutexUnlock does.
static void
__TestOtherCoreWoken(void)
{
    struct __Caller caller;

    __Block(&g_queues[0]);
    __StartCaller(&caller, g_otherCore, __StopPoint_EXCHANGE);
    __CheckStillWaiting(&caller, 0);
    __SwitchOut();
    __WaitForArrival(&caller);
    CHECK(list_remove(&g_queues[0], &g_object.Header) == 0);
    CHECK(SchedulerMakeReady(&g_object) == SchedulerReadyResult_SEND_NEEDED);
    __SignalRaise(&caller.Open);
    __WaitForReturn(&caller);
    __CheckNothingDone(&caller);
    CHECK(atomic_load(&g_object.State) == STATE_QUEUEING && g_object.TimeoutReason == OS_EOK);

    // The same when the wake came before the call.
    __CallExpedite(&caller, g_otherCore);
    __CheckNothingDone(&caller);
    CHECK(atomic_load(&g_object.State) == STATE_QUEUEING && g_object.TimeoutReason == OS_EOK);
    __DeliverWake();
    CHECK(SchedulerGetTimeoutReason() == OS_EOK);
}

static void
__TestOtherCoreBlocked(void)
{
    struct __Caller caller;

    __Block(&g_queues[0]);
    __SwitchOut();
    CHECK(atomic_load(&g_object.State) == STATE_BLOCKED);
    __CallExpedite(&caller, g_otherCore);
    __CheckBroken(&caller, 1);
}

// The object keeps the queue of its last block, so a removal would have a target here.
static void
__TestOtherCoreNotBlocked(void)
{
    static const int states[] = { STATE_INITIAL, STATE_RUNNING, STATE_QUEUEING, STATE_QUEUED };
    struct __Caller  caller;

    g_object.WaitQueueHandle = &g_queues[0];
    for (int i = 0; i < SIZEOF_ARRAY(states); i++) {
        atomic_store(&g_object.State, states[i]);
        __CallExpedite(&caller, g_otherCore);
        __CheckNothingDone(&caller);
        CHECK(atomic_load(&g_object.State) == states[i]);
        CHECK_TEXT(g_object.TimeoutReason == OS_EOK, "the reason is left alone");
    }
}

static void
__TestOwnCoreBlocking(void)
{
    struct __Caller caller;

    __Block(&g_queues[0]);
    __CallExpedite(&caller, g_threadCore);
    CHECK(atomic_load(&g_object.State) == STATE_RUNNING && __AreQueuesEmpty());
    CHECK(caller.Removals == 1 && caller.Sends == 0);
    CHECK(SchedulerGetTimeoutReason() == OS_EINTERRUPTED);
}

static void
__TestOwnCoreBlocked(void)
{
    struct __Caller caller;

    __Block(&g_queues[0]);
    __SwitchOut();
    __CallExpedite(&caller, g_threadCore);

    // The thread is queued directly, without a message.
    CHECK(atomic_load(&g_object.State) == STATE_QUEUED && __AreQueuesEmpty());
    CHECK(caller.Removals == 1 && caller.Sends == 0);
    __SwitchIn();
    CHECK(SchedulerGetTimeoutReason() == OS_EINTERRUPTED);
}

// The futex passes no queue to SchedulerBlock.
static void
__TestNoQueue(void)
{
    struct __Caller caller;

    __Block(NULL);
    __StartCaller(&caller, g_otherCore, __StopPoint_NONE);
    __CheckStillWaiting(&caller, -1);
    __SwitchOut();
    __WaitForReturn(&caller);
    __CheckBroken(&caller, 0);

    __Block(NULL);
    __CallExpedite(&caller, g_threadCore);
    __CheckNothingDone(&caller);
    CHECK(atomic_load(&g_object.State) == STATE_RUNNING);
    CHECK(SchedulerGetTimeoutReason() == OS_EINTERRUPTED);
}

// The core of the thread cancels the first block, and the thread blocks again on
// another queue. The caller either sees the thread run in between and does nothing, or
// it breaks the second block completely. Both can happen, so there are many rounds.
static void
__TestReblock(void)
{
    int broken = 0;

    for (int i = 0; i < REBLOCK_ROUNDS; i++) {
        struct __Caller caller;

        __Reset();
        __Block(&g_queues[0]);
        __StartCaller(&caller, g_otherCore, __StopPoint_NONE);
        SchedulerExpediteObject(&g_object);
        CHECK(__AreQueuesEmpty());
        __Block(&g_queues[1]);
        __SwitchOut();
        __WaitForReturn(&caller);
        if (atomic_load(&g_object.State) == STATE_QUEUEING) {
            __CheckBroken(&caller, 1);
            broken++;
        } else {
            __CheckNothingDone(&caller);
            CHECK(atomic_load(&g_object.State) == STATE_BLOCKED && __IsOnQueue(1));
            CHECK(g_object.TimeoutReason == OS_EOK && list_count(&g_queues[0]) == 0);
        }
    }
    printf("reblock: the second block was broken in %d of %d rounds\n", broken, REBLOCK_ROUNDS);
}

// The caller has seen the first block completed. Before its exchange, a waker ends that
// block and the thread starts another one. The caller must wait for that switch too.
static void
__TestReblockBeforeExchange(void)
{
    struct __Caller caller;

    __Block(&g_queues[0]);
    __SwitchOut();
    __StartCaller(&caller, g_otherCore, __StopPoint_EXCHANGE);
    __WaitForArrival(&caller);
    CHECK(list_remove(&g_queues[0], &g_object.Header) == 0);
    CHECK(SchedulerQueueObject(&g_object) == OS_EOK);
    __SwitchIn();
    __Block(&g_queues[1]);
    __SignalRaise(&caller.Open);
    __CheckStillWaiting(&caller, 1);
    __SwitchOut();
    __WaitForReturn(&caller);
    __CheckBroken(&caller, 1);
}

// The fault this test was written for. The caller is stopped between its change of the
// state and the removal from the queue. The old code came here while the thread was
// RUNNING, so the thread could start its next wait before the caller was done.
static void
__TestNoStepWhileRunning(void)
{
    struct __Caller caller;
    clock_t         deadline;

    __Block(&g_queues[0]);
    __StartCaller(&caller, g_otherCore, __StopPoint_QUEUE_LOCK);
    __CheckStillWaiting(&caller, 0);
    CHECK(!__SignalIsRaised(&caller.Arrived));
    __SwitchOut();
    __WaitForArrival(&caller);

    // The core cannot run the thread, however often it looks for one.
    CHECK(SchedulerAdvance(NULL, 1, 0, &deadline) == NULL);
    CHECK(atomic_load(&g_object.State) == STATE_QUEUEING);
    CHECK(__IsOnQueue(0) && g_object.TimeoutReason == OS_EOK);
    __SignalRaise(&caller.Open);
    __WaitForReturn(&caller);
    __CheckBroken(&caller, 1);
}

// The last cases have the cores the other way round. A core check that only works while
// the thread is on the lowest core fails there.
static const struct __TestCase g_cases[] = {
    { "other-core-waits-then-breaks",           0, __TestOtherCoreWaits },
    { "other-core-own-cancel",                  0, __TestOtherCoreOwnCancel },
    { "other-core-woken-meanwhile",             0, __TestOtherCoreWoken },
    { "other-core-blocked",                     0, __TestOtherCoreBlocked },
    { "other-core-not-blocked",                 0, __TestOtherCoreNotBlocked },
    { "own-core-blocking",                      0, __TestOwnCoreBlocking },
    { "own-core-blocked",                       0, __TestOwnCoreBlocked },
    { "no-queue",                               0, __TestNoQueue },
    { "reblock",                                0, __TestReblock },
    { "reblock-before-exchange",                0, __TestReblockBeforeExchange },
    { "no-step-while-running",                  0, __TestNoStepWhileRunning },
    { "other-core-waits-then-breaks-on-core-1", 1, __TestOtherCoreWaits },
    { "other-core-own-cancel-on-core-1",        1, __TestOtherCoreOwnCancel },
    { "no-step-while-running-on-core-1",        1, __TestNoStepWhileRunning },
    { "own-core-blocking-on-core-1",            1, __TestOwnCoreBlocking },
    { "own-core-blocked-on-core-1",             1, __TestOwnCoreBlocked }
};

// Runs the case that the argument names. Without one it prints the names.
int
main(
    int    argc,
    char** argv)
{
    for (int i = 0; i < SIZEOF_ARRAY(g_cases); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_caseName    = g_cases[i].Name;
            g_threadCore  = g_cases[i].ThreadCore;
            g_otherCore   = CORE_COUNT - 1 - g_threadCore;
            g_currentCore = g_threadCore;
            __Reset();
            g_cases[i].Function();
            return 0;
        }
    }
    return argc < 2 ? 0 : 2;
}
