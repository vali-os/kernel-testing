// Run the production ThreadingAdvance, ThreadExit, ThreadJoin and SyscallHandle
// against a model of one core, and check where a thread ends whose exit another
// thread requested.
//
// Every modeled thread has its own stack, so a thread that is switched out in the
// middle of kernel code really goes on there when it is entered again. The model
// replaces the scheduler, the futex and the handles. A request from another
// thread comes from a second core, at a place the test chooses.
//
// Two checks run in every test. A thread that is finished must hold no mutex and
// no unfinished step, and a thread may only be entered if its state was saved or
// it never ran.

#ifndef THREADS_SOURCE
#define THREADS_SOURCE "../kernel/threads/threads.c"
#endif
#ifndef ENTRY_SOURCE
#define ENTRY_SOURCE "../kernel/api/entry.c"
#endif
#include THREADS_SOURCE
#undef __MODULE
#include ENTRY_SOURCE
#include "../kernel/components/cpu_private.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s (tick at point %u)\n", __LINE__, #condition, g_tickAt); exit(1); \
} } while (0)

// Index 0 is the idle thread, which runs the tests. The others are used as needed.
#define THREAD_COUNT 8
#define IDLE         0
#define FIRST        1
#define SECOND       2
#define THIRD        3

// Runs on the second core and requests exits. It is never scheduled.
#define REQUESTER    7

// The modeled kernel image, and one address in it and one outside.
#define KERNEL_BASE   0x100000
#define KERNEL_LENGTH 0x100000
#define KERNEL_IP     0x180000
#define USER_IP       0x40000000

#define EXIT_CODE   23
#define CALL_RESULT 37
#define NO_RESULT   0x5A5A

// More points than one ThreadExit passes. The test checks that this holds.
#define POINT_COUNT 40

// More switches than any test needs. A thread that waits again and again without
// ending reaches this.
#define SWITCH_COUNT 1000

// No timer tick is raised by the sweep.
#define NO_POINT 0

enum ModelState {
    ModelState_RUNNING,
    ModelState_QUEUED,
    ModelState_BLOCKING,
    ModelState_BLOCKED
};

// One thread as the modeled scheduler sees it, with counters for the checks.
struct SchedulerObject {
    Thread_t        Thread;
    enum ModelState State;
    _Atomic(int)*   WaitAddress;
    oserr_t         WaitResult;
    Context_t       KernelContext;
    Context_t       UserContext;
    void          (*Body)(void);
    int             References;
    int             Mutexes;
    int             UnfinishedSteps;
    int             IsSaved;
    int             HasRun;
    int             Leaves;
    int             Enters;
    int             Expedites;
    int             Finished;
    int             ReachedEnd;
};

extern void SwitchPrepare(int index, void (*entry)(void));
extern void SwitchTo(int from, int to);

static SchedulerObject_t g_objects[THREAD_COUNT];
static SystemMachine_t   g_machine;
static SystemCpuCore_t   g_cores[2];
static SystemCpuCore_t*  g_core;
static int               g_interruptsOn;

static SchedulerObject_t* g_queue[THREAD_COUNT];
static int                g_queueLength;

// The object that the last switch gave to the scheduler for the outgoing thread.
static SchedulerObject_t* g_advanced;
static int                g_advances;

static int g_switches;

// The thread runs SyscallHandle, so SignalProcessQueued is not called by the switch.
static int g_atCallEnd;

// The point of the sweep, and the number of the last point passed.
static unsigned int g_tickAt;
static unsigned int g_point;

static oserr_t (*g_handler)(void);
static int              g_handlerCalls;
static int              g_signalCalls;

// Another thread holds the mapping lock, so no signal frame can be written.
static int              g_mappingsBusy;

// The signal of the test is still queued.
static int              g_signalQueued;

// What the last system call handler returned.
static oserr_t          g_handlerResult;
static int              g_markCalls;
static int              g_panicArmed;
static int              g_panics;
static OSAsyncContext_t g_async;
static _Atomic(int)     g_word;
static _Atomic(int)     g_waiterWord;

static int
__Index(
    _In_ Thread_t* thread)
{
    int i;

    for (i = 0; i < THREAD_COUNT; i++) {
        if (&g_objects[i].Thread == thread) {
            return i;
        }
    }
    CHECK(thread == &g_cores[0].IdleThread);
    return IDLE;
}

static SchedulerObject_t*
__Current(void)
{
    return &g_objects[__Index(g_core->CurrentThread)];
}

static void
__Push(
    _In_ SchedulerObject_t* object)
{
    CHECK(!object->Finished && g_queueLength < THREAD_COUNT);
    object->State = ModelState_QUEUED;
    g_queue[g_queueLength++] = object;
}

// Models an interrupt that ends in a scheduling switch. ip is where the running
// thread is interrupted. Returns when the thread is entered again, so it never
// returns for a thread that was ended.
static void
__Switch(
    _In_ uintptr_t ip,
    _In_ int       preemptive)
{
    int        from = __Index(g_core->CurrentThread);
    int        interruptsOn = g_interruptsOn;
    int        to;
    uuid_t     pending;
    Context_t* context;
    clock_t    deadline;

    CHECK(g_core == &g_cores[0]);
    CHECK(g_switches++ < SWITCH_COUNT);
    g_interruptsOn = 0;

    // CpuCoreEnterInterrupt does this for the thread of the previous switch.
    pending = g_core->PendingFinish;
    if (pending != UUID_INVALID) {
        g_core->PendingFinish = UUID_INVALID;
        ThreadingFinish(pending);
    }

    context = ip == USER_IP ? &g_objects[from].UserContext : &g_objects[from].KernelContext;
    CONTEXT_IP(context) = ip;
    g_core->InterruptRegisters = context;
    g_advanced = NULL;
    g_advances = 0;
    CHECK(ThreadingAdvance(preemptive, 0, &deadline) == OS_EOK);

    to = __Index(g_core->CurrentThread);
    if (to != from) {
        SwitchTo(from, to);
    }
    g_objects[from].IsSaved = 0;
    g_interruptsOn = interruptsOn;
}

// A place where a timer tick can interrupt kernel code. The sweep picks one.
static void
__Point(void)
{
    if (g_core != &g_cores[0] || !g_interruptsOn) {
        return;
    }
    g_point++;
    if (g_point == g_tickAt) {
        __Switch(KERNEL_IP, 1);
    }
}

// Lets idle run until no thread can run and none is left to finish. Every step
// starts like CpuCoreIdleStep.
static void
__RunAll(void)
{
    uuid_t pending;

    while (g_queueLength != 0 || g_core->PendingFinish != UUID_INVALID) {
        pending = g_core->PendingFinish;
        if (pending != UUID_INVALID) {
            g_core->PendingFinish = UUID_INVALID;
            ThreadingFinish(pending);
        }
        __Switch(KERNEL_IP, 0);
    }
}

// Requests the exit of a thread from the second core.
static void
__RequestExit(
    _In_ int index,
    _In_ int exitCode)
{
    int interruptsOn = g_interruptsOn;

    g_core = &g_cores[1];
    g_interruptsOn = 1;
    CHECK(ThreadTerminate(g_objects[index].Thread.Handle, exitCode) == OS_EOK);
    g_core = &g_cores[0];
    g_interruptsOn = interruptsOn;
}

// Blocks like FutexWait: sleeps while the value is as expected, and tells how the
// wait ended.
static oserr_t
__Wait(
    _In_ _Atomic(int)* value,
    _In_ int           expected)
{
    SchedulerObject_t* object = __Current();

    if (atomic_load(value) != expected) {
        return OS_EINTERRUPTED;
    }
    object->WaitAddress = value;
    object->WaitResult = OS_EOK;
    object->State = ModelState_BLOCKING;
    ArchThreadYield();
    object->WaitAddress = NULL;
    return object->WaitResult;
}

static void
__WakeAddress(
    _In_ _Atomic(int)* value)
{
    int i;

    for (i = 0; i < THREAD_COUNT; i++) {
        if (g_objects[i].WaitAddress == value && g_objects[i].State == ModelState_BLOCKED) {
            g_objects[i].WaitAddress = NULL;
            __Push(&g_objects[i]);
        }
    }
}

SystemMachine_t* GetMachine(void) { return &g_machine; }
SystemCpuCore_t* CpuCoreCurrent(void) { return g_core; }
SystemCpuCore_t* GetProcessorCore(uuid_t coreId) { return g_core; }
uuid_t ArchProcessorCoreId(void) { return g_core == &g_cores[0] ? 0 : 1; }
Thread_t* CpuCoreCurrentThread(SystemCpuCore_t* core) { return core->CurrentThread; }
Thread_t* CpuCoreIdleThread(SystemCpuCore_t* core) { return &core->IdleThread; }
Context_t* CpuCoreInterruptContext(SystemCpuCore_t* core) { return core->InterruptRegisters; }
void CpuCoreSetInterruptContext(SystemCpuCore_t* core, Context_t* context) { core->InterruptRegisters = context; }
void CpuCoreSetCurrentThread(SystemCpuCore_t* core, Thread_t* thread) { core->CurrentThread = thread; }
oserr_t AreMemorySpacesRelated(MemorySpace_t* first, MemorySpace_t* second) { return OS_EOK; }
void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { }
void ArchThreadYield(void) { __Switch(KERNEL_IP, 0); }
void ArchThreadSetUserTls(Thread_t* thread, uintptr_t tlsAddress) { (void)thread; (void)tlsAddress; }

irqstate_t
ArchIrqStateDisable(void)
{
    irqstate_t previous = g_interruptsOn;

    g_interruptsOn = 0;
    return previous;
}

irqstate_t
ArchIrqStateRestore(
    _In_ irqstate_t state)
{
    g_interruptsOn = (int)state;
    __Point();
    return state;
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    SchedulerObject_t* object = __Current();

    __Point();
    CHECK(mutex->ReferenceCount == 0);
    mutex->ReferenceCount = 1;
    object->Mutexes++;
    __Point();
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    SchedulerObject_t* object = __Current();

    __Point();
    CHECK(mutex->ReferenceCount == 1);
    mutex->ReferenceCount = 0;
    object->Mutexes--;
    __Point();
}

void
_assert_panic(
    _In_ const char* message)
{
    // Only a test that provokes an assertion may come here. Its thread stops at
    // the failed check, as the kernel would.
    if (!g_panicArmed) {
        printf("%s\n", message);
        CHECK(g_panicArmed);
    }
    g_panics++;
    SwitchTo(FIRST, IDLE);
}

void*
LookupGlobalHandle(
    _In_ uuid_t       id,
    _In_ HandleType_t type)
{
    CHECK(type == HandleTypeThread);
    if (id < 1 || id > THREAD_COUNT || g_objects[id - 1].References == 0) {
        return NULL;
    }
    return &g_objects[id - 1].Thread;
}

oserr_t
AcquireGlobalHandle(
    _In_  uuid_t       id,
    _In_  HandleType_t type,
    _Out_ void**       resource)
{
    *resource = LookupGlobalHandle(id, type);
    if (*resource == NULL) {
        return OS_ENOENT;
    }
    g_objects[id - 1].References++;
    return OS_EOK;
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t id)
{
    CHECK(id >= 1 && id <= THREAD_COUNT && g_objects[id - 1].References > 0);
    g_objects[id - 1].References--;
    return OS_EOK;
}

void
ArchThreadLeave(
    _In_ Thread_t* thread)
{
    SchedulerObject_t* object = &g_objects[__Index(thread)];

    object->IsSaved = 1;
    object->Leaves++;
}

void
ArchThreadEnter(
    _In_ SystemCpuCore_t* core,
    _In_ Thread_t*        thread)
{
    SchedulerObject_t* object = &g_objects[__Index(thread)];

    CHECK(!object->Finished && (object->IsSaved || !object->HasRun));
    object->HasRun = 1;
    object->Enters++;
}

void
CpuCoreDeferFinish(
    _In_ SystemCpuCore_t* core,
    _In_ uuid_t           threadHandle)
{
    CHECK(core->PendingFinish == UUID_INVALID);
    core->PendingFinish = threadHandle;
}

void
SchedulerExpediteObject(
    _In_ SchedulerObject_t* object)
{
    object->Expedites++;
    if (object->State == ModelState_BLOCKING) {
        object->State = ModelState_RUNNING;
        object->WaitResult = OS_EINTERRUPTED;
    } else if (object->State == ModelState_BLOCKED) {
        object->WaitResult = OS_EINTERRUPTED;
        __Push(object);
    }
}

void*
SchedulerAdvance(
    _In_  SchedulerObject_t* object,
    _In_  int                preemptive,
    _In_  clock_t            nanosecondsPassed,
    _Out_ clock_t*           nextDeadlineOut)
{
    SchedulerObject_t* next;
    int                i;

    if (g_advances++ == 0) {
        g_advanced = object;
    }
    if (object != NULL) {
        // Another core can run the thread as soon as it is in a queue, so its registers
        // must be in memory before.
        CHECK(object->IsSaved);
        if (object->State == ModelState_BLOCKING) {
            object->State = ModelState_BLOCKED;
        } else {
            __Push(object);
        }
    }
    if (g_queueLength == 0) {
        return NULL;
    }

    next = g_queue[0];
    for (i = 1; i < g_queueLength; i++) {
        g_queue[i - 1] = g_queue[i];
    }
    g_queueLength--;
    next->State = ModelState_RUNNING;
    return &next->Thread;
}

oserr_t
FutexWait(
    _In_ OSAsyncContext_t* asyncContext,
    _In_ _Atomic(int)*     futex,
    _In_ int               expectedValue,
    _In_ int               flags,
    _In_ _Atomic(int)*     futex2,
    _In_ int               count,
    _In_ int               operation,
    _In_ OSTimestamp_t*    deadline)
{
    return __Wait(futex, expectedValue);
}

// Only ThreadingFinish calls this here, right after it has set FINISHED.
oserr_t
FutexWake(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags)
{
    SchedulerObject_t* object = NULL;
    int                i;

    for (i = 0; i < THREAD_COUNT; i++) {
        if (futex == &g_objects[i].Thread.State) {
            object = &g_objects[i];
        }
    }
    CHECK(object != NULL && atomic_load(futex) == ThreadState_FINISHED);
    CHECK(!object->Finished && object->Mutexes == 0 && object->UnfinishedSteps == 0);
    CHECK(object->State != ModelState_QUEUED);
    CHECK(&object->Thread != g_core->CurrentThread);
    object->Finished = 1;
    __WakeAddress(futex);
    return OS_EOK;
}

oserr_t
SignalProcessQueued(
    _In_ Thread_t*  thread,
    _In_ Context_t* context)
{
    SchedulerObject_t* object = __Current();

    CHECK(thread == g_core->CurrentThread);
    g_signalCalls++;

    // More tries than any test needs. A loop that never ends stops here.
    CHECK(g_signalCalls < 100);

    // At the end of a system call the thread may give the core away. It must hold
    // nothing then, and its result must be there already.
    if (context == &object->UserContext && g_atCallEnd) {
        CHECK(g_interruptsOn && object->Mutexes == 0 && object->UnfinishedSteps == 0);
        CHECK(CONTEXT_SC_RET0(context) == (size_t)g_handlerResult);
        CHECK(atomic_load(&thread->State) == ThreadState_RUNNING);
    }
    if (g_signalQueued && g_mappingsBusy) {
        return OS_EBUSY;
    }
    g_signalQueued = 0;
    return OS_EOK;
}

oserr_t
MarkHandle(
    _In_ uuid_t       handle,
    _In_ unsigned int flags)
{
    CHECK(handle == 123 && flags == 0x8);
    g_markCalls++;
    return OS_EOK;
}

// The system call that the tests make. It is one entry of the real table. All
// other handlers of the table are left unresolved, as no test calls them.
oserr_t
ScThreadYield(void)
{
    g_handlerCalls++;
    g_handlerResult = g_handler();
    return g_handlerResult;
}

static void
__Start(void)
{
    g_interruptsOn = 1;
    __Current()->Body();

    // A thread that is still alive at the end of its test sleeps forever.
    __Current()->ReachedEnd = 1;
    for (;;) {
        (void)__Wait(&g_word, 0);
    }
}

static void
__Reset(void)
{
    int i;

    memset(g_objects, 0, sizeof(g_objects));
    memset(g_cores, 0, sizeof(g_cores));
    memset(&g_async, 0, sizeof(g_async));
    g_machine.BootInformation.Kernel.Base = KERNEL_BASE;
    g_machine.BootInformation.Kernel.Length = KERNEL_LENGTH;
    for (i = 0; i < THREAD_COUNT; i++) {
        g_objects[i].Thread.Handle = i + 1;
        g_objects[i].Thread.ParentHandle = REQUESTER + 1;
        g_objects[i].Thread.JoinTarget = UUID_INVALID;
        g_objects[i].Thread.SchedulerObject = &g_objects[i];
        g_objects[i].Thread.Contexts[THREADING_CONTEXT_LEVEL0] = &g_objects[i].KernelContext;
        g_objects[i].Thread.Contexts[THREADING_CONTEXT_LEVEL1] = &g_objects[i].UserContext;
        CONTEXT_IP(&g_objects[i].KernelContext) = KERNEL_IP;
        CONTEXT_IP(&g_objects[i].UserContext) = USER_IP;
        g_objects[i].References = 1;
    }
    g_cores[0].IdleThread.Flags = THREADING_IDLE;
    g_cores[0].IdleThread.JoinTarget = UUID_INVALID;
    g_cores[0].CurrentThread = &g_cores[0].IdleThread;
    g_cores[0].PendingFinish = UUID_INVALID;
    g_cores[1].CurrentThread = &g_objects[REQUESTER].Thread;
    g_cores[1].PendingFinish = UUID_INVALID;
    g_core = &g_cores[0];
    g_interruptsOn = 1;
    g_queueLength = 0;
    g_tickAt = NO_POINT;
    g_point = 0;
    g_switches = 0;
    g_handler = NULL;
    g_handlerCalls = 0;
    g_signalCalls = 0;
    g_signalQueued = 0;
    g_mappingsBusy = 0;
    g_atCallEnd = 0;
    g_markCalls = 0;
    g_panics = 0;
    atomic_store(&g_word, 0);
    atomic_store(&g_waiterWord, 0);
}

static void
__Queue(
    _In_ int    index,
    _In_ void (*body)(void))
{
    g_objects[index].Body = body;
    SwitchPrepare(index, __Start);
    __Push(&g_objects[index]);
}

// The thread was ended exactly once, and all its references are gone.
static void
__CheckEnded(
    _In_ int index,
    _In_ int exitCode)
{
    CHECK(g_objects[index].Finished && !g_objects[index].ReachedEnd);
    CHECK(g_objects[index].References == 0);
    CHECK(g_objects[index].Thread.RetCode == exitCode);
}

// Makes the system call of the tests, and returns to user code after it.
static void
__UserCall(void)
{
    SchedulerObject_t* object = __Current();
    Context_t*         context = &object->UserContext;
    size_t             i;

    CONTEXT_SC_RET0(context) = NO_RESULT;
    for (i = 0; i < SYSTEM_CALL_COUNT; i++) {
        if (g_systemCallsTable[i].HandlerAddress == (uintptr_t)&ScThreadYield) {
            CONTEXT_SC_FUNC(context) = i;
        }
    }
    g_atCallEnd = 1;
    CHECK(SyscallHandle(context) == context);
    g_atCallEnd = 0;
}

// The call number and the result share a register on x86, so a call that wrote no
// result leaves its number there.
static int
__HasResult(
    _In_ int index)
{
    return CONTEXT_SC_RET0(&g_objects[index].UserContext) == CALL_RESULT;
}

// ---- The switch -------------------------------------------------------------

static void
__TwoStepsWithTick(void)
{
    SchedulerObject_t* object = __Current();

    // The waiter is taken off its list here, and queued after the tick.
    object->UnfinishedSteps++;
    __Switch(KERNEL_IP, 1);
    atomic_store(&g_waiterWord, 1);
    __WakeAddress(&g_waiterWord);
    object->UnfinishedSteps--;
    ThreadExitIfRequested();
}

static void
__TwoStepsMarkedBefore(void)
{
    __RequestExit(FIRST, EXIT_CODE);
    __TwoStepsWithTick();
}

static void
__WaitForWaker(void)
{
    CHECK(__Wait(&g_waiterWord, 0) == OS_EOK);
}

static void
__WaitForSignal(void)
{
    CHECK(__Wait(&g_waiterWord, 0) == OS_EINTERRUPTED);
    atomic_store(&g_objects[FIRST].Thread.Signaling.Pending, 0);
}

static void
__RequestExitOfFirst(void)
{
    // FIRST is in the run queue, in the middle of its two steps.
    CHECK(g_objects[FIRST].State == ModelState_QUEUED);
    __RequestExit(FIRST, EXIT_CODE);
}

static void
__TestRunningInKernel(void)
{
    __Reset();
    __Queue(SECOND, __WaitForWaker);
    __Queue(FIRST, __TwoStepsMarkedBefore);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[FIRST].Leaves == 1);
    CHECK(g_objects[SECOND].ReachedEnd);
}

static void
__TestQueuedInKernel(void)
{
    __Reset();
    __Queue(SECOND, __WaitForWaker);
    __Queue(FIRST, __TwoStepsWithTick);
    __Queue(THIRD, __RequestExitOfFirst);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[FIRST].Enters == 2);
    CHECK(g_objects[SECOND].ReachedEnd);
}

static void
__UserTick(void)
{
    __Switch(USER_IP, 1);
}

static void
__UserTickMarkedBefore(void)
{
    __RequestExit(FIRST, EXIT_CODE);
    __Switch(USER_IP, 1);
}

static void
__CheckDeferred(void)
{
    // FIRST was switched out in user code just before this thread was entered. It
    // was not saved or queued, and its finish waits until its stack is unused.
    CHECK(g_objects[FIRST].Leaves == 0 && g_advanced == NULL);
    CHECK(g_cores[0].PendingFinish == g_objects[FIRST].Thread.Handle);
    CHECK(!g_objects[FIRST].Finished);
}

static void
__TestUserCode(void)
{
    __Reset();
    __Queue(FIRST, __UserTickMarkedBefore);
    __Queue(SECOND, __CheckDeferred);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[SECOND].ReachedEnd);

    // The request arrives while the thread waits in the run queue. It is ended
    // when it is selected, without being entered again.
    __Reset();
    __Queue(FIRST, __UserTick);
    __Queue(SECOND, __RequestExitOfFirst);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[FIRST].Leaves == 1 && g_objects[FIRST].Enters == 1);

    // A thread whose exit nobody requested goes on.
    __Reset();
    __Queue(FIRST, __UserTick);
    __RunAll();
    CHECK(g_objects[FIRST].ReachedEnd && !g_objects[FIRST].Finished);
}

static void
__TestNeverRan(void)
{
    __Reset();
    __Queue(FIRST, __UserTick);
    CHECK(g_objects[FIRST].Thread.ContextActive == NULL);
    __RequestExit(FIRST, EXIT_CODE);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[FIRST].Enters == 0);
}

static void
__EnterUserCode(void)
{
    // This is the end of __EnterUsermode.
    __Current()->Thread.Flags |= THREADING_TRANSITION_USERMODE;
    ArchThreadYield();
}

static void
__EnterUserCodeMarkedBefore(void)
{
    __RequestExit(FIRST, EXIT_CODE);
    __EnterUserCode();
}

static void
__TestFirstUserCode(void)
{
    __Reset();
    __Queue(FIRST, __EnterUserCodeMarkedBefore);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[FIRST].Leaves == 0);

    __Reset();
    __Queue(FIRST, __EnterUserCode);
    __Queue(SECOND, __RequestExitOfFirst);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[FIRST].Enters == 1);
}

static void
__BlockTwice(void)
{
    // The request comes before the thread blocks, so it breaks no wait itself.
    __RequestExit(FIRST, EXIT_CODE);
    CHECK(__Wait(&g_waiterWord, 0) == OS_EINTERRUPTED);
    CHECK(__Wait(&g_waiterWord, 0) == OS_EINTERRUPTED);
    ThreadExitIfRequested();
}

static void
__BlockOnce(void)
{
    CHECK(__Wait(&g_waiterWord, 0) == OS_EINTERRUPTED);
    ThreadExitIfRequested();
}

static void
__RequestExitOfBlocked(void)
{
    CHECK(g_objects[FIRST].State == ModelState_BLOCKED);
    __RequestExit(FIRST, EXIT_CODE);
}

static void
__TestBrokenWait(void)
{
    __Reset();
    __Queue(FIRST, __BlockTwice);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);

    __Reset();
    __Queue(FIRST, __BlockOnce);
    __Queue(SECOND, __RequestExitOfBlocked);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);

    // A switch breaks no wait of a thread that nobody asked to end.
    __Reset();
    __Queue(FIRST, __WaitForWaker);
    __RunAll();
    CHECK(g_objects[FIRST].State == ModelState_BLOCKED && g_objects[FIRST].Expedites == 0);

    // The count of signals is below zero while a sender has not raised it for a signal
    // that the thread has taken already. That breaks no wait either.
    __Reset();
    atomic_store(&g_objects[FIRST].Thread.Signaling.Pending, -1);
    __Queue(FIRST, __WaitForWaker);
    __RunAll();
    CHECK(g_objects[FIRST].State == ModelState_BLOCKED && g_objects[FIRST].Expedites == 0);

    // A signal that is queued does.
    __Reset();
    atomic_store(&g_objects[FIRST].Thread.Signaling.Pending, 1);
    __Queue(FIRST, __WaitForSignal);
    __RunAll();
    CHECK(g_objects[FIRST].ReachedEnd && g_objects[FIRST].Expedites != 0);
}

// ---- ThreadExit -------------------------------------------------------------

static void
__Exit(void)
{
    g_point = 0;
    ThreadExit(EXIT_CODE);
}

static void
__ExitMarkedBefore(void)
{
    __RequestExit(FIRST, EXIT_CODE);
    g_point = 0;
    ThreadExit(EXIT_CODE + 1);
}

static void
__TestExit(void)
{
    unsigned int tick;
    int          marked;

    // The timer ticks at every point of ThreadExit in turn. FutexWake checks that
    // the thread holds no mutex when it is finished.
    for (marked = 0; marked < 2; marked++) {
        for (tick = NO_POINT; tick < POINT_COUNT; tick++) {
            __Reset();
            g_objects[FIRST].Thread.Children = &g_objects[SECOND].Thread;
            g_tickAt = tick;
            __Queue(FIRST, marked ? __ExitMarkedBefore : __Exit);
            __Queue(SECOND, __BlockOnce);
            __RunAll();
            __CheckEnded(FIRST, EXIT_CODE);
            __CheckEnded(SECOND, EXIT_CODE);
            CHECK(g_point > 0 && g_point < POINT_COUNT);
        }
    }

    // No tick comes, so the only switch is the yield of ThreadExit itself.
    __Reset();
    __Queue(FIRST, __Exit);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[FIRST].Leaves == 0);
}

static void
__TestStopped(void)
{
    __Reset();
    atomic_store(&g_objects[FIRST].Thread.State, ThreadState_STOPPED);
    g_objects[FIRST].Thread.RetCode = 7;
    __RequestExit(FIRST, EXIT_CODE);
    CHECK(atomic_load(&g_objects[FIRST].Thread.State) == ThreadState_STOPPED);
    CHECK(g_objects[FIRST].Thread.RetCode == 7 && g_objects[FIRST].Expedites == 0);
    CHECK(__RequestTermination(&g_objects[FIRST].Thread) == ThreadState_STOPPED);
    CHECK(atomic_load(&g_objects[FIRST].Thread.State) == ThreadState_STOPPED);
}

static void
__FinishFirst(void)
{
    ThreadingFinish(g_objects[FIRST].Thread.Handle);
    SwitchTo(FIRST, IDLE);
}

static void
__TestFinishState(void)
{
    static const struct {
        int State;
        int IsAccepted;
    } cases[] = {
        { ThreadState_RUNNING, 0 },
        { ThreadState_INITIALIZING, 0 },
        { ThreadState_FINISHED, 0 },
        { ThreadState_TERMINATING, 1 },
        { ThreadState_STOPPED, 1 }
    };
    unsigned int i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __Reset();
        atomic_store(&g_objects[FIRST].Thread.State, cases[i].State);
        SwitchPrepare(FIRST, __FinishFirst);
        g_panicArmed = 1;
        SwitchTo(IDLE, FIRST);
        g_panicArmed = 0;
        CHECK(g_panics == !cases[i].IsAccepted);
        CHECK(g_objects[FIRST].Finished == cases[i].IsAccepted);
        CHECK(g_objects[FIRST].References == !cases[i].IsAccepted);
        if (!cases[i].IsAccepted) {
            CHECK(atomic_load(&g_objects[FIRST].Thread.State) == cases[i].State);
        }
    }
}

// ---- The system call --------------------------------------------------------

static oserr_t
__HandlerPlain(void)
{
    return CALL_RESULT;
}

static oserr_t
__HandlerMarked(void)
{
    SchedulerObject_t* object = __Current();

    // The request comes in the middle of the call. The call is still completed.
    object->UnfinishedSteps++;
    __RequestExit(FIRST, EXIT_CODE);
    __Switch(KERNEL_IP, 1);
    CHECK(__Wait(&g_waiterWord, 0) == OS_EINTERRUPTED);
    object->UnfinishedSteps--;
    return CALL_RESULT;
}

static void
__UserCallMarkedBefore(void)
{
    __RequestExit(FIRST, EXIT_CODE);
    __UserCall();
}

static void
__UserCallInvalidMarkedBefore(void)
{
    Context_t* context = &__Current()->UserContext;

    __RequestExit(FIRST, EXIT_CODE);
    CONTEXT_SC_FUNC(context) = SYSTEM_CALL_COUNT;
    (void)SyscallHandle(context);
}

static void
__TestSystemCall(void)
{
    // The thread keeps running, so it gets the result and its signals.
    __Reset();
    g_handler = __HandlerPlain;
    __Queue(FIRST, __UserCall);
    __RunAll();
    CHECK(g_objects[FIRST].ReachedEnd && g_handlerCalls == 1);
    CHECK(__HasResult(FIRST) && g_signalCalls == 1);

    // The exit is requested before the call, so the handler does not start.
    __Reset();
    g_handler = __HandlerPlain;
    __Queue(FIRST, __UserCallMarkedBefore);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_handlerCalls == 0 && !__HasResult(FIRST) && g_signalCalls == 0);

    // The same for a call number that does not exist.
    __Reset();
    __Queue(FIRST, __UserCallInvalidMarkedBefore);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(CONTEXT_SC_RET0(&g_objects[FIRST].UserContext) != OS_EINVALPARAMS);

    // The exit is requested during the call. The handler completes, and the
    // thread ends without a result or a signal.
    __Reset();
    g_handler = __HandlerMarked;
    atomic_store(&g_objects[FIRST].Thread.Signaling.Pending, 1);
    __Queue(FIRST, __UserCall);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_handlerCalls == 1 && !__HasResult(FIRST) && g_signalCalls == 0);
}

// Runs while the first thread waits to add its signal.
static void
__ReleaseMappings(void)
{
    // The holder of the lock can need more than one turn.
    CHECK(g_signalQueued && g_signalCalls == 1);
    ArchThreadYield();
    CHECK(g_signalQueued && g_signalCalls == 2);
    g_mappingsBusy = 0;
}

static void
__RequestExitOfWaiter(void)
{
    CHECK(g_signalQueued && g_signalCalls == 1);
    __RequestExit(FIRST, EXIT_CODE);
}

// A signal interrupted the call, and another thread holds the mapping lock when it
// returns. The machine has one core, so the holder only runs if the thread gives it
// away. The call must not return before the signal has been added.
static void
__TestBusySignal(void)
{
    __Reset();
    g_handler = __HandlerPlain;
    g_signalQueued = 1;
    g_mappingsBusy = 1;
    __Queue(FIRST, __UserCall);
    __Queue(SECOND, __ReleaseMappings);
    __RunAll();
    CHECK(g_objects[FIRST].ReachedEnd && g_objects[SECOND].ReachedEnd);
    CHECK(!g_signalQueued && g_signalCalls == 3 && g_handlerCalls == 1);
    CHECK(__HasResult(FIRST));

    // Without a queued signal the thread does not give the core away. It is switched
    // out once, at the end of the test.
    __Reset();
    g_handler = __HandlerPlain;
    g_mappingsBusy = 1;
    __Queue(FIRST, __UserCall);
    __RunAll();
    CHECK(g_objects[FIRST].ReachedEnd && g_signalCalls == 1);
    CHECK(g_objects[FIRST].Enters == 1 && g_objects[FIRST].Leaves == 1);

    // The exit is requested while the thread waits for the lock, which stays taken.
    // The thread must end and not try again.
    __Reset();
    g_handler = __HandlerPlain;
    g_signalQueued = 1;
    g_mappingsBusy = 1;
    __Queue(FIRST, __UserCall);
    __Queue(SECOND, __RequestExitOfWaiter);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_signalQueued && g_signalCalls == 1);
}

static void
__EndPendingSignal(void)
{
    atomic_store(&g_objects[FIRST].Thread.Signaling.Pending, 0);
}

// The switch is an interrupt. It tries once and goes on, whatever the answer is.
static void
__TestBusySignalAtSwitch(void)
{
    __Reset();
    g_signalQueued = 1;
    g_mappingsBusy = 1;
    atomic_store(&g_objects[FIRST].Thread.Signaling.Pending, 1);
    CONTEXT_IP(&g_objects[FIRST].UserContext) = USER_IP;
    g_objects[FIRST].Thread.ContextActive = &g_objects[FIRST].UserContext;
    __Queue(FIRST, __EndPendingSignal);
    __RunAll();
    CHECK(g_objects[FIRST].ReachedEnd && g_signalQueued && g_signalCalls == 1);
}

static void
__TestForkedCall(void)
{
    int isMarked;

    // A forked thread is in its parent's child list. Its first context is the
    // copied one in the kernel, so it runs on and reports the completion.
    for (isMarked = 0; isMarked < 2; isMarked++) {
        __Reset();
        g_handler = __HandlerPlain;
        g_async.NotificationHandle = 123;
        g_async.ErrorCode = OS_ESCSTARTED;
        g_objects[FIRST].Thread.Flags = THREADING_FORKED;
        g_objects[FIRST].Thread.SyscallContext = &g_async;
        g_objects[FIRST].Thread.ContextActive = &g_objects[FIRST].KernelContext;
        if (isMarked) {
            g_handler = __HandlerMarked;
        }
        __Queue(FIRST, __UserCall);
        __RunAll();
        __CheckEnded(FIRST, isMarked ? EXIT_CODE : 0);
        CHECK(g_async.ErrorCode == CALL_RESULT && g_markCalls == 1);
        CHECK(!__HasResult(FIRST) && g_signalCalls == 0);
    }

    // The exit is requested before the copy first runs.
    __Reset();
    g_objects[FIRST].Thread.ContextActive = &g_objects[FIRST].KernelContext;
    __Queue(FIRST, __BlockOnce);
    __RequestExit(FIRST, EXIT_CODE);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_objects[FIRST].Enters == 1);
}

// ---- ThreadJoin -------------------------------------------------------------

static oserr_t g_joinStatus;
static int     g_joinCode;

static oserr_t
__HandlerJoin(void)
{
    g_joinStatus = ThreadJoin(g_objects[SECOND].Thread.Handle, &g_joinCode);

    // ThreadJoin has released its reference itself. ThreadingFinish would do it
    // too, so this has to be checked before the thread ends.
    CHECK(atomic_load(&g_objects[FIRST].Thread.JoinTarget) == UUID_INVALID);
    CHECK(g_objects[SECOND].References == (g_objects[SECOND].Finished ? 0 : 1));
    return g_joinStatus;
}

static oserr_t
__HandlerJoinMarkedBefore(void)
{
    __RequestExit(FIRST, EXIT_CODE);
    return __HandlerJoin();
}

static void
__InterruptJoiner(void)
{
    // A signal breaks the wait of a joiner that nobody asked to end.
    CHECK(g_objects[FIRST].State == ModelState_BLOCKED);
    SchedulerExpediteObject(&g_objects[FIRST]);
    __Switch(KERNEL_IP, 1);
    CHECK(g_objects[FIRST].State == ModelState_BLOCKED);
    ThreadExit(41);
}

static void
__TestJoin(void)
{
    // The joiner blocks first, then its exit is requested.
    __Reset();
    g_handler = __HandlerJoin;
    __Queue(FIRST, __UserCall);
    __Queue(THIRD, __RequestExitOfBlocked);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_joinStatus == OS_EINTERRUPTED && g_objects[SECOND].References == 1);

    // The exit is requested before the joiner blocks.
    __Reset();
    g_handler = __HandlerJoinMarkedBefore;
    __Queue(FIRST, __UserCall);
    __RunAll();
    __CheckEnded(FIRST, EXIT_CODE);
    CHECK(g_joinStatus == OS_EINTERRUPTED && g_objects[SECOND].References == 1);

    // A broken wait alone does not end the join. It ends when the target is
    // finished, after the target has passed through STOPPED.
    __Reset();
    g_handler = __HandlerJoin;
    __Queue(FIRST, __UserCall);
    __Queue(SECOND, __InterruptJoiner);
    __RunAll();
    __CheckEnded(SECOND, 41);
    CHECK(g_joinStatus == OS_EOK && g_joinCode == 41);
    CHECK(g_objects[FIRST].ReachedEnd && !g_objects[FIRST].Finished);
}

int
main(void)
{
    static const struct {
        const char* Name;
        void      (*Run)(void);
    } tests[] = {
        { "running thread in kernel code", __TestRunningInKernel },
        { "queued thread in kernel code", __TestQueuedInKernel },
        { "thread in user code", __TestUserCode },
        { "thread that never ran", __TestNeverRan },
        { "thread about to enter user code", __TestFirstUserCode },
        { "broken waits", __TestBrokenWait },
        { "ThreadExit", __TestExit },
        { "stopped thread", __TestStopped },
        { "states of ThreadingFinish", __TestFinishState },
        { "system call", __TestSystemCall },
        { "busy mappings at the end of a system call", __TestBusySignal },
        { "busy mappings at a switch", __TestBusySignalAtSwitch },
        { "forked system call", __TestForkedCall },
        { "ThreadJoin", __TestJoin }
    };
    unsigned int i;

    for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        // Written at once, so the name is known if the test crashes.
        printf("%s\n", tests[i].Name);
        fflush(NULL);
        tests[i].Run();
    }
    return 0;
}
