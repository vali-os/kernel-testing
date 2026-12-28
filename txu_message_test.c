/**
 * Runs the function messages between cores with a small message pool.
 *
 * The production sources of the senders (scheduler.c, signal.c, cpu.c) and of the
 * messages (txu.c) are built into one program. Four cores are modelled. The
 * test decides when a core handles its function interrupt. It can also let the
 * target core take a message at the moment it is queued, which is the earliest
 * point where real hardware can.
 */
#define __need_minmax
#include <ddk/ddkdefs.h>
#ifndef CPU_SOURCE
#define CPU_SOURCE "../kernel/components/cpu.c"
#endif
#ifndef SCHEDULER_SOURCE
#define SCHEDULER_SOURCE "../kernel/components/scheduler.c"
#endif
#ifndef HANDLERS_SOURCE
#define HANDLERS_SOURCE "../kernel/components/txu.c"
#endif
#ifndef SIGNAL_SOURCE
#define SIGNAL_SOURCE "../kernel/sync/signal.c"
#endif

#include CPU_SOURCE
#undef __TRACE
#include SCHEDULER_SOURCE

// Stands between txu.c and the queue of the core, see __DELIVERY_AT_QUEUE.
static void
__TestQueueIpc(
    _In_ SystemCpuCore_t*        core,
    _In_ SystemCpuFunctionType_t type,
    _In_ element_t*              element);

#define CpuCoreQueueIpc __TestQueueIpc
#include HANDLERS_SOURCE
#undef CpuCoreQueueIpc
#include <ds/streambuffer.h>

// Stands between signal.c and the signal queue, see g_handleBeforeSignal.
static size_t
__TestSignalOut(
    _In_ streambuffer_t*            stream,
    _In_ void*                      buffer,
    _In_ size_t                     length,
    _In_ streambuffer_rw_options_t* options);

#define streambuffer_stream_out __TestSignalOut
#include SIGNAL_SOURCE
#undef streambuffer_stream_out
#include "../librt/libds/list.c"
#include "../librt/libds/queue.c"
#include "../librt/libds/streambuffer.c"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

#define CORE_COUNT   4
#define POOL_COUNT   (CORE_COUNT * 8)
#define SMALL_POOL   4
#define THREAD_COUNT 100
#define HALT_ID      0x90
#define FUNCTION_ID  0x91
#define PAGE_LENGTH  4096
#define LOG_LENGTH   512

// Addresses for the instruction pointer of a context. __Reset places the kernel.
#define USER_ADDRESS   0x400000
#define KERNEL_ADDRESS 0x1800

// From the host's libc. Its headers cannot be mixed with the headers of Vali.
extern void* mmap(void* address, size_t length, int protection, int flags, int file, long offset);
extern int   mprotect(void* address, size_t length, int protection);
#define HOST_PROT_NONE       0
#define HOST_PROT_READ_WRITE 3
#define HOST_MAP_PRIVATE     0x02
#define HOST_MAP_ANONYMOUS   0x20

// When the target core takes a message.
enum __Delivery {
    __DELIVERY_BY_TEST,  // when the test calls __HandleFunctions
    __DELIVERY_AT_QUEUE, // at once, before the sender has sent the interrupt
    __DELIVERY_AT_STALL  // while a synchronous sender waits
};

// What the woken thread does when the idle target core yields to it.
enum __YieldAction {
    __YIELD_NOTHING,
    __YIELD_BLOCK_AND_WAKE, // it runs, blocks, and another core wakes it again
    __YIELD_END             // it ends, and its scheduler object is freed
};

static SystemCpuCore_t    g_cores[CORE_COUNT];
static SystemMachine_t    g_machine;
static unsigned int       g_currentCore;
static enum __Delivery    g_delivery;
static oserr_t            g_interruptStatus;
static unsigned int       g_interrupts[CORE_COUNT];

static TxuMessage_t       g_pool[POOL_COUNT];
static unsigned int       g_poolLimit;
static unsigned int       g_poolUsed;

static int                g_targetIdle;
static enum __YieldAction g_yieldAction;
static SchedulerObject_t* g_yieldObject;
static unsigned int       g_yields;

static SchedulerObject_t  g_objects[THREAD_COUNT];
static Thread_t           g_thread;
static int                g_references;
static unsigned int       g_frames;
static Context_t*         g_frameContext; // The context that got the last signal frame.

// The results of the next tries to write a frame, one per try, and OS_EOK after them.
static oserr_t            g_frameResults[4];
static unsigned int       g_frameTries;
static uintptr_t          g_frameSignals[8]; // The flags of each written frame, in order.
static uintptr_t          g_signalHandler;

// The registers of the interrupted thread. The thread runs user code on core 0
// when g_threadIsRunning is set, so a delivery there reads the signal queue.
static Context_t          g_threadContext;
static int                g_threadIsRunning;

// The interrupt state of the core that runs. A sender with interrupts on can be
// switched out, which holds back later signals until it runs again.
static irqstate_t         g_interruptsOn;

// Core 0 handles its messages just before the next signal is queued.
static int                g_handleBeforeSignal;

// Core 2 sends a signal when the next reference is released. The callback of the
// signal message does that at its end, after it has read the signal queue.
static int                g_signalAtRelease;

static unsigned int       g_errors;
static unsigned int       g_warnings;
static char               g_lastError[LOG_LENGTH];

static void* g_ranArguments[POOL_COUNT];
static unsigned int g_ranCount;

static int
__SignalMessageState(void)
{
    return atomic_load(&g_thread.Signaling.MessageState);
}

// The thread lives on core 0, so its message can only be in the queue there.
static int
__SignalMessageIsQueued(void)
{
    element_t* element = g_cores[0].FunctionQueue[CpuFunctionCustom].head;

    while (element != NULL && element != &g_thread.Signaling.Message.Header) {
        element = element->next;
    }
    return element != NULL;
}

// Runs the function interrupt handler on a core, as its interrupt would.
static void
__HandleFunctions(
    _In_ unsigned int coreId)
{
    unsigned int previousCore = g_currentCore;
    irqstate_t   previousInterrupts = g_interruptsOn;

    g_currentCore = coreId;
    g_interruptsOn = 0;
    CHECK(FunctionExecutionInterruptHandler(NULL, NULL) == IRQSTATUS_HANDLED);
    CHECK(!g_interruptsOn);
    g_currentCore = previousCore;
    g_interruptsOn = previousInterrupts;
}

static void
__TestQueueIpc(
    _In_ SystemCpuCore_t*        core,
    _In_ SystemCpuFunctionType_t type,
    _In_ element_t*              element)
{
    // The state already says SENT here, so the sender must not be switched out.
    if (element == &g_thread.Signaling.Message.Header) {
        CHECK(__SignalMessageState() == ThreadSignalMessage_SENT);
        CHECK(!g_interruptsOn);
    }
    CpuCoreQueueIpc(core, type, element);
    if (g_delivery == __DELIVERY_AT_QUEUE && type == CpuFunctionCustom) {
        __HandleFunctions((unsigned int)core->Id);
    }
}

static size_t
__TestSignalOut(
    _In_ streambuffer_t*            stream,
    _In_ void*                      buffer,
    _In_ size_t                     length,
    _In_ streambuffer_rw_options_t* options)
{
    if (g_handleBeforeSignal) {
        g_handleBeforeSignal = 0;
        __HandleFunctions(0);
    }
    return streambuffer_stream_out(stream, buffer, length, options);
}

oserr_t
ArchProcessorSendInterrupt(
    _In_ uuid_t coreId,
    _In_ uuid_t interruptId)
{
    CHECK(coreId < CORE_COUNT);
    CHECK(interruptId == HALT_ID || interruptId == FUNCTION_ID);

    // The interrupt must find the message in the queue.
    if (g_delivery == __DELIVERY_BY_TEST) {
        CHECK(g_cores[coreId].FunctionQueue[interruptId == HALT_ID ? CpuFunctionHalt : CpuFunctionCustom].count != 0);
    }
    if (g_interruptStatus != OS_EOK) {
        return g_interruptStatus;
    }
    g_interrupts[coreId]++;
    return OS_EOK;
}

MemoryCache_t*
MemoryCacheCreate(
    _In_ const char* name,
    _In_ size_t      objectSize,
    _In_ size_t      objectAlignment,
    _In_ int         objectMinCount,
    _In_ unsigned int flags,
    _In_ void      (*constructor)(struct MemoryCache*, void*),
    _In_ void      (*destructor)(struct MemoryCache*, void*))
{
    CHECK(objectSize == sizeof(TxuMessage_t));
    CHECK(objectMinCount == POOL_COUNT && (flags & HEAP_SINGLE_SLAB));
    return (MemoryCache_t*)&g_pool[0];
}

// The real cache returns NULL as well when its one slab is empty.
void*
MemoryCacheAllocate(
    _In_ MemoryCache_t* cache)
{
    CHECK(cache == (MemoryCache_t*)&g_pool[0]);
    if (g_poolUsed == g_poolLimit) {
        return NULL;
    }
    return &g_pool[g_poolUsed++];
}

uuid_t
InterruptRegister(
    _In_ InterruptDescriptor_t* interrupt,
    _In_ unsigned int           flags)
{
    return interrupt->ResourceTable.Handler == ProcessorHaltHandler ? HALT_ID : FUNCTION_ID;
}

void
MemorySpaceSyncInitialize(void)
{
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

SystemDomain_t*
GetCurrentDomain(void)
{
    return NULL;
}

uuid_t
ArchGetProcessorCoreId(void)
{
    return g_currentCore;
}

void
ArchProcessorHalt(void)
{
    abort();
}

int
ThreadIsCurrentIdle(
    _In_ uuid_t coreId)
{
    return coreId == 0 && g_targetIdle;
}

const char*
ThreadName(
    _In_ Thread_t* thread)
{
    return "message-test";
}

Thread_t*
ThreadCurrentForCore(
    _In_ uuid_t coreId)
{
    return coreId == 0 && g_threadIsRunning ? &g_thread : NULL;
}

static oserr_t
__SignalFromCore(
    _In_ unsigned int coreId)
{
    unsigned int previousCore = g_currentCore;
    irqstate_t   previousInterrupts = g_interruptsOn;
    oserr_t      oserr;

    // The sender runs with interrupts on, and must get them back like that.
    g_currentCore = coreId;
    g_interruptsOn = 1;
    oserr = SignalSend(g_thread.Handle, SIGINT, NULL);
    CHECK(g_interruptsOn);
    g_currentCore = previousCore;
    g_interruptsOn = previousInterrupts;
    return oserr;
}

static void
__WakeFromCore(
    _In_ unsigned int       coreId,
    _In_ SchedulerObject_t* object)
{
    unsigned int previousCore = g_currentCore;

    g_currentCore = coreId;
    CHECK(SchedulerQueueObject(object) == OS_EOK);
    g_currentCore = previousCore;
}

// Called on the idle target core from inside the message function. This is where
// the woken thread gets to run.
void
ArchThreadYield(void)
{
    enum __YieldAction action = g_yieldAction;

    CHECK(g_currentCore == 0);
    g_yields++;
    g_yieldAction = __YIELD_NOTHING;
    if (action == __YIELD_BLOCK_AND_WAKE) {
        CHECK(atomic_load(&g_yieldObject->State) == STATE_QUEUED);
        CHECK(__RemoveFromQueue(&g_cores[0].Scheduler.Queues[0], g_yieldObject) == OS_EOK);
        atomic_store(&g_yieldObject->State, STATE_BLOCKED);
        __WakeFromCore(2, g_yieldObject);
    } else if (action == __YIELD_END) {
        CHECK(__RemoveFromQueue(&g_cores[0].Scheduler.Queues[0], g_yieldObject) == OS_EOK);
        CHECK(mprotect(g_yieldObject, PAGE_LENGTH, HOST_PROT_NONE) == 0);
    }
}

void
SystemTimerGetMonotonicTime(
    _Out_ OSTimestamp_t* time)
{
    time->Seconds = 1;
    time->Nanoseconds = 0;
}

void
SystemTimerStall(
    _In_ OSTimestamp_t* deadline)
{
    if (g_delivery == __DELIVERY_AT_STALL) {
        __HandleFunctions(1);
    }
}

void
ReadVolatileMemory(
    _In_ const volatile void* pointer,
    _In_ volatile void*       data,
    _In_ size_t               length)
{
    memcpy((void*)data, (const void*)pointer, length);
}

void
WriteVolatileMemory(
    _In_ volatile void* pointer,
    _In_ void*          data,
    _In_ size_t         length)
{
    memcpy((void*)pointer, data, length);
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
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* lock)
{
}

irqstate_t
ArchIrqStateDisable(void)
{
    irqstate_t previous = g_interruptsOn;

    // The caller could be switched out for good until now. A message marked as
    // sent must have been in the queue by then.
    if (previous && __SignalMessageState() == ThreadSignalMessage_SENT) {
        CHECK(__SignalMessageIsQueued());
    }
    g_interruptsOn = 0;
    return previous;
}

irqstate_t
ArchIrqStateRestore(
    _In_ irqstate_t state)
{
    irqstate_t previous = g_interruptsOn;

    g_interruptsOn = state;
    return previous;
}

oserr_t
AcquireGlobalHandle(
    _In_  uuid_t       handle,
    _In_  HandleType_t type,
    _Out_ void**       resourceOut)
{
    CHECK(handle == g_thread.Handle && type == HandleTypeThread);
    g_references++;
    *resourceOut = &g_thread;
    return OS_EOK;
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handle)
{
    CHECK(handle == g_thread.Handle && g_references > 0);
    g_references--;
    if (g_signalAtRelease) {
        g_signalAtRelease = 0;
        CHECK(__SignalFromCore(2) == OS_EOK);
    }
    return OS_EOK;
}

uintptr_t
MemorySpaceSignalHandler(
    _In_ MemorySpace_t* memorySpace)
{
    return g_signalHandler;
}

oserr_t
ArchThreadContextPushInterceptor(
    _In_ Context_t* context,
    _In_ uintptr_t  temporaryStack,
    _In_ uintptr_t  address,
    _In_ uintptr_t  argument0,
    _In_ uintptr_t  argument1,
    _In_ uintptr_t  argument2)
{
    oserr_t status = g_frameTries < SIZEOF_ARRAY(g_frameResults) ? g_frameResults[g_frameTries] : OS_EOK;

    g_frameTries++;
    if (status != OS_EOK) {
        return status;
    }
    if (g_frames < SIZEOF_ARRAY(g_frameSignals)) {
        g_frameSignals[g_frames] = argument0;
    }
    g_frames++;
    g_frameContext = context;
    return OS_EOK;
}

// The interrupts of this test only set the interrupted context. No thread ends.
void InterruptSetActiveStatus(int active) { }
void ThreadingFinish(uuid_t threadId) { abort(); }

void* dsalloc(size_t size) { abort(); }
void dsfree(void* pointer) { abort(); }
oserr_t dswait(OSFutexParameters_t* parameters, OSAsyncContext_t* context) { abort(); }
void dswake(OSFutexParameters_t* parameters) { }

void
DebugPanic(
    _In_ int         scope,
    _In_ Context_t*  context,
    _In_ const char* message, ...)
{
    puts(message);
    abort();
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_ERROR) {
        va_start(arguments, format);
        vsnprintf(&g_lastError[0], sizeof(g_lastError), format, arguments);
        va_end(arguments);
        g_errors++;
    } else if (level == OSSYSLOGLEVEL_WARNING) {
        g_warnings++;
    }
}

static size_t
__QueuedMessages(
    _In_ unsigned int            coreId,
    _In_ SystemCpuFunctionType_t type)
{
    return g_cores[coreId].FunctionQueue[type].count;
}

static void
__PrepareObject(
    _Out_ SchedulerObject_t* object)
{
    memset(object, 0, sizeof(*object));
    ELEMENT_INIT(&object->Header, 0, object);
    object->State = STATE_BLOCKED;
    object->Object = &g_thread;
    object->TimeSlice = SCHEDULER_TIMESLICE_INITIAL;
    object->TimeSliceLeft = object->TimeSlice;
}

// The sender is core 1 and the threads live on core 0, unless a test says else.
static void
__Reset(
    _In_ unsigned int poolLimit)
{
    static uint8_t signals[sizeof(streambuffer_t) + sizeof(ThreadSignal_t) * 4];

    memset(&g_cores[0], 0, sizeof(g_cores));
    memset(&g_machine, 0, sizeof(g_machine));
    for (unsigned int i = 0; i < CORE_COUNT; i++) {
        __ConstructCpuCore(&g_cores[i], i, CpuStateRunning, 0);
        g_cores[i].Link = (i + 1 < CORE_COUNT) ? &g_cores[i + 1] : NULL;
        g_coreTable[i] = &g_cores[i];
        g_interrupts[i] = 0;
    }
    g_machine.Processor.NumberOfCores = CORE_COUNT;
    g_machine.Processor.Cores = &g_cores[0];
    atomic_store(&g_machine.NumberOfCores, CORE_COUNT);

    memset(&g_pool[0], 0xA5, sizeof(g_pool));
    g_poolLimit = poolLimit;
    g_poolUsed = 0;
    queue_construct(&TxuReusableBin);
    InitializeInterruptHandlers();

    for (unsigned int i = 0; i < THREAD_COUNT; i++) {
        __PrepareObject(&g_objects[i]);
    }

    memset(&g_thread, 0, sizeof(g_thread));
    g_thread.Handle = 5;
    g_thread.SchedulerObject = &g_objects[0];
    g_thread.Signaling.Signals = (streambuffer_t*)&signals[0];
    streambuffer_construct(g_thread.Signaling.Signals, sizeof(ThreadSignal_t) * 4,
        STREAMBUFFER_MULTIPLE_WRITERS | STREAMBUFFER_GLOBAL);
    atomic_store(&g_thread.State, ThreadState_RUNNING);
    g_references = 1;

    // An address outside the kernel's code, which the model places at 0x1000.
    memset(&g_threadContext, 0, sizeof(g_threadContext));
    CONTEXT_IP(&g_threadContext) = USER_ADDRESS;
    g_machine.BootInformation.Kernel.Base = 0x1000;
    g_machine.BootInformation.Kernel.Length = 0x1000;
    g_thread.ContextActive = &g_threadContext;
    g_cores[0].InterruptRegisters = &g_threadContext;
    g_threadIsRunning = 1;
    g_interruptsOn = 1;
    g_handleBeforeSignal = 0;
    g_signalAtRelease = 0;

    g_currentCore = 1;
    g_delivery = __DELIVERY_BY_TEST;
    g_interruptStatus = OS_EOK;
    g_targetIdle = 0;
    g_yieldAction = __YIELD_NOTHING;
    g_yields = 0;
    g_frames = 0;
    g_frameContext = NULL;
    memset(&g_frameResults[0], 0, sizeof(g_frameResults));
    g_frameTries = 0;
    g_signalHandler = 0x1000;
    g_errors = 0;
    g_warnings = 0;
    g_ranCount = 0;
}

// The function of the pool messages. The message goes back to the bin only after
// its function has run.
static void
__RecordCall(
    _In_ void* argument)
{
    CHECK(g_ranCount < POOL_COUNT);
    CHECK(TxuReusableBin.count == g_ranCount);
    g_ranArguments[g_ranCount++] = argument;
}

static void
__CountCall(
    _In_ void* argument)
{
    (*(unsigned int*)argument)++;
}

// The fault this test was written for: one futex wake of many threads on another
// core. No message of the pool may be used, in the first round or later.
static void
__TestManyWakes(void)
{
    SchedulerQueue_t* queue = &g_cores[0].Scheduler.Queues[0];

    __Reset(SMALL_POOL);
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < THREAD_COUNT; i++) {
            CHECK(SchedulerQueueObject(&g_objects[i]) == OS_EOK);
            CHECK(atomic_load(&g_objects[i].State) == STATE_QUEUEING);
        }
        CHECK(__QueuedMessages(0, CpuFunctionCustom) == THREAD_COUNT);
        CHECK(g_poolUsed == 0);

        __HandleFunctions(0);
        CHECK(__QueuedMessages(0, CpuFunctionCustom) == 0);

        // The bin is where the next pool send takes its message from.
        CHECK(TxuReusableBin.count == 0);
        for (int i = 0; i < THREAD_COUNT; i++) {
            CHECK(queue->Head == &g_objects[i]);
            CHECK(atomic_load(&g_objects[i].State) == STATE_QUEUED);
            CHECK(__RemoveFromQueue(queue, &g_objects[i]) == OS_EOK);
            atomic_store(&g_objects[i].State, STATE_BLOCKED);
        }
    }
    CHECK(g_interrupts[0] == 3 * THREAD_COUNT && g_errors == 0);
}

// An object has one message, so a second wake must not be sent before the first
// has been handled. The timeout on the target core must not send one either.
static void
__TestOneWakeAtATime(void)
{
    SchedulerObject_t* object = &g_objects[0];
    clock_t            deadline;

    __Reset(SMALL_POOL);
    object->WakeUpTime.Seconds = 1;
    __AppendToQueue(&g_cores[0].Scheduler.SleepQueue, object, object);
    CHECK(SchedulerQueueObject(object) == OS_EOK);

    g_currentCore = 2;
    CHECK(SchedulerQueueObject(object) == OS_EINVALPARAMS);
    SchedulerExpediteObject(object);
    g_currentCore = 0;
    CHECK(SchedulerAdvance(NULL, 1, 0, &deadline) == NULL);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 1 && g_interrupts[0] == 1);

    __HandleFunctions(0);
    CHECK(atomic_load(&object->State) == STATE_QUEUED);
    g_currentCore = 2;
    CHECK(SchedulerQueueObject(object) == OS_EINVALPARAMS);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 0);

    // A wake that only cancels a block sends nothing.
    atomic_store(&object->State, STATE_BLOCKING);
    CHECK(SchedulerQueueObject(object) == OS_EOK);
    CHECK(atomic_load(&object->State) == STATE_RUNNING);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 0);
}

// The woken thread runs and is woken again while the handler is still inside the
// message function. The message is then queued a second time, and the handler
// must find it there.
static void
__TestMessageSentAgainInsideHandler(void)
{
    __Reset(SMALL_POOL);
    g_targetIdle = 1;
    g_yieldAction = __YIELD_BLOCK_AND_WAKE;
    g_yieldObject = &g_objects[0];
    CHECK(SchedulerQueueObject(&g_objects[0]) == OS_EOK);
    CHECK(SchedulerQueueObject(&g_objects[1]) == OS_EOK);

    __HandleFunctions(0);
    CHECK(g_yields == 3 && g_interrupts[0] == 3);
    CHECK(TxuReusableBin.count == 0 && g_poolUsed == 0);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 0);
    CHECK(g_cores[0].Scheduler.Queues[0].Head == &g_objects[1]);
    CHECK(g_cores[0].Scheduler.Queues[0].Tail == &g_objects[0]);
    CHECK(atomic_load(&g_objects[0].State) == STATE_QUEUED);
}

// The woken thread ends, and its scheduler object is freed, while the handler is
// inside the message function. The page of the object is made unreadable, so any
// access by the handler or the sender ends the test with a fault.
static void
__TestObjectFreedInsideHandler(
    _In_ enum __Delivery delivery)
{
    SchedulerObject_t* object = mmap(NULL, PAGE_LENGTH, HOST_PROT_READ_WRITE,
        HOST_MAP_PRIVATE | HOST_MAP_ANONYMOUS, -1, 0);

    CHECK(object != (void*)-1);
    __Reset(SMALL_POOL);
    __PrepareObject(object);
    g_targetIdle = 1;
    g_yieldAction = __YIELD_END;
    g_yieldObject = object;
    g_delivery = delivery;
    CHECK(SchedulerQueueObject(object) == OS_EOK);
    if (delivery == __DELIVERY_BY_TEST) {
        __HandleFunctions(0);
    }
    CHECK(g_yields == 1);

    // A message in the bin would point into the freed object.
    CHECK(TxuReusableBin.count == 0);
    g_delivery = __DELIVERY_BY_TEST;
    CHECK(TxuMessageSend(1, CpuFunctionCustom, __RecordCall, NULL, 1) == OS_EOK);
    CHECK(g_poolUsed == 1);
}

// A message must be complete when it is queued, for both kinds.
static void
__TestTakenAtQueue(void)
{
    unsigned int calls = 0;

    __Reset(SMALL_POOL);
    g_delivery = __DELIVERY_AT_QUEUE;
    CHECK(SchedulerQueueObject(&g_objects[0]) == OS_EOK);
    CHECK(atomic_load(&g_objects[0].State) == STATE_QUEUED);
    for (int i = 0; i < 3; i++) {
        CHECK(TxuMessageSend(2, CpuFunctionCustom, __CountCall, &calls, 1) == OS_EOK);
    }
    CHECK(calls == 3 && g_poolUsed == 1 && TxuReusableBin.count == 1);
}

static void
__TestPoolMessagesReturn(void)
{
    unsigned int calls = 0;
    int          arguments[SMALL_POOL];

    // Every message is used once before any comes back.
    __Reset(SMALL_POOL);
    for (int i = 0; i < SMALL_POOL; i++) {
        CHECK(TxuMessageSend(0, CpuFunctionCustom, __RecordCall, &arguments[i], 1) == OS_EOK);
    }
    __HandleFunctions(0);
    CHECK(g_ranCount == SMALL_POOL && TxuReusableBin.count == SMALL_POOL);
    for (int i = 0; i < SMALL_POOL; i++) {
        CHECK(g_ranArguments[i] == &arguments[i]);
    }

    // Far more sends than messages work while the target core keeps up.
    for (int i = 0; i < 10 * SMALL_POOL; i++) {
        CHECK(TxuMessageSend(0, CpuFunctionCustom, __CountCall, &calls, 1) == OS_EOK);
        CHECK(TxuReusableBin.count == SMALL_POOL - 1);
        __HandleFunctions(0);
    }
    CHECK(calls == 10 * SMALL_POOL && g_poolUsed == SMALL_POOL);
    CHECK(TxuReusableBin.count == SMALL_POOL && g_errors == 0);

    // A synchronous send returns once the target core has taken the message.
    g_delivery = __DELIVERY_AT_STALL;
    CHECK(TxuMessageSend(1, CpuFunctionCustom, __CountCall, &calls, 0) == OS_EOK);
    CHECK(calls == 10 * SMALL_POOL + 1 && g_errors == 0);
}

static void
__TestEmptyPool(void)
{
    unsigned int calls = 0;

    __Reset(SMALL_POOL);
    for (int i = 0; i < SMALL_POOL; i++) {
        CHECK(TxuMessageSend(0, CpuFunctionCustom, __CountCall, &calls, 1) == OS_EOK);
    }
    CHECK(g_errors == 0);

    // One line for each failed send, and nothing reaches the target core.
    CHECK(TxuMessageSend(0, CpuFunctionCustom, __CountCall, &calls, 1) == OS_EBUFFER);
    CHECK(g_errors == 1 && strstr(g_lastError, "no free message for core 0") != NULL);
    CHECK(TxuMessageSend(3, CpuFunctionCustom, __CountCall, &calls, 0) == OS_EBUFFER);
    CHECK(g_errors == 2 && strstr(g_lastError, "no free message for core 3") != NULL);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == SMALL_POOL && g_interrupts[0] == SMALL_POOL);
    CHECK(__QueuedMessages(3, CpuFunctionCustom) == 0 && g_interrupts[3] == 0);

    // A wake still works, and so does a send once messages have come back.
    CHECK(SchedulerQueueObject(&g_objects[0]) == OS_EOK);
    __HandleFunctions(0);
    CHECK(calls == SMALL_POOL && atomic_load(&g_objects[0].State) == STATE_QUEUED);
    CHECK(TxuMessageSend(0, CpuFunctionCustom, __CountCall, &calls, 1) == OS_EOK);
    CHECK(g_errors == 2);
}

// A failed interrupt leaves the message queued. The function runs when the core
// handles its next function interrupt.
static void
__TestFailedInterrupt(void)
{
    unsigned int calls = 0;

    __Reset(SMALL_POOL);
    g_interruptStatus = OS_ENOENT;
    CHECK(TxuMessageSend(0, CpuFunctionCustom, __CountCall, &calls, 1) == OS_ENOENT);
    CHECK(SchedulerQueueObject(&g_objects[0]) == OS_ENOENT);
    CHECK(g_errors == 1 && strstr(g_lastError, "failed to interrupt core 0") != NULL);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 2);

    // The wake is still on its way, so a second one is refused.
    g_interruptStatus = OS_EOK;
    CHECK(SchedulerQueueObject(&g_objects[0]) == OS_EINVALPARAMS);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 2);

    __HandleFunctions(0);
    CHECK(calls == 1 && TxuReusableBin.count == 1);
    CHECK(atomic_load(&g_objects[0].State) == STATE_QUEUED);
}

static size_t
__QueuedSignals(void)
{
    size_t bytes = 0;

    streambuffer_get_bytes_available_in(g_thread.Signaling.Signals, &bytes);
    return bytes / sizeof(ThreadSignal_t);
}

// Every signal sent so far has been delivered, and nothing is on its way.
static void
__CheckSignalsDone(
    _In_ unsigned int signals)
{
    CHECK(g_frames == signals && __QueuedSignals() == 0);
    CHECK(atomic_load(&g_thread.Signaling.Pending) == 0);
    CHECK(__SignalMessageState() == ThreadSignalMessage_IDLE);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 0);
    CHECK(g_references == 1);
}

static void
__TestSignalWithEmptyPool(void)
{
    __Reset(0);
    CHECK(__SignalMessageState() == ThreadSignalMessage_IDLE);
    CHECK(__SignalFromCore(1) == OS_EOK);
    CHECK(g_cores[0].FunctionQueue[CpuFunctionCustom].head == &g_thread.Signaling.Message.Header);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 1 && g_interrupts[0] == 1);
    CHECK(__SignalMessageState() == ThreadSignalMessage_SENT);
    CHECK(__QueuedSignals() == 1 && atomic_load(&g_thread.Signaling.Pending) == 1);
    CHECK(g_references == 2 && g_errors == 0);

    __HandleFunctions(0);
    __CheckSignalsDone(1);

    // The message of the thread must not end up in the pool.
    CHECK(TxuReusableBin.count == 0 && g_poolUsed == 0);
}

// While the message is on its way, more signals only go in the signal queue.
// Their references are given back, so only the one of the message is left.
static void
__TestOneSignalMessageAtATime(void)
{
    __Reset(0);
    CHECK(__SignalFromCore(1) == OS_EOK);
    CHECK(__SignalFromCore(2) == OS_EOK);
    CHECK(__SignalFromCore(3) == OS_EOK);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 1 && g_interrupts[0] == 1);
    CHECK(__QueuedSignals() == 3 && atomic_load(&g_thread.Signaling.Pending) == 3);
    CHECK(__SignalMessageState() == ThreadSignalMessage_SENT);
    CHECK(g_references == 2);

    // One callback delivers all three. The next signal sends the message again.
    __HandleFunctions(0);
    __CheckSignalsDone(3);
    CHECK(__SignalFromCore(2) == OS_EOK);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 1 && g_interrupts[0] == 2);
    CHECK(g_references == 2);
    __HandleFunctions(0);
    __CheckSignalsDone(4);
    CHECK(g_errors == 0);
}

// The callback sets the state to IDLE before it reads the signal queue, and a
// sender queues its signal before it looks at the state. A signal that arrives
// around the callback must reach the thread in both cases.
static void
__TestSignalMessageOrder(void)
{
    // The signal comes after the callback has read the queue. It must send the
    // message again, and the handler finds it before it returns.
    __Reset(0);
    CHECK(__SignalFromCore(1) == OS_EOK);
    g_signalAtRelease = 1;
    __HandleFunctions(0);
    CHECK(g_signalAtRelease == 0 && g_interrupts[0] == 2);
    __CheckSignalsDone(2);

    // The callback runs just before the second signal is queued. It cannot have
    // seen that signal, so the sender must find IDLE and send the message.
    __Reset(0);
    CHECK(__SignalFromCore(1) == OS_EOK);
    g_handleBeforeSignal = 1;
    CHECK(__SignalFromCore(2) == OS_EOK);
    CHECK(g_handleBeforeSignal == 0 && g_frames == 1);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 1 && g_interrupts[0] == 2);
    __HandleFunctions(0);
    __CheckSignalsDone(2);

    // The target core takes the message at the moment it is queued.
    __Reset(0);
    g_delivery = __DELIVERY_AT_QUEUE;
    CHECK(__SignalFromCore(1) == OS_EOK);
    __CheckSignalsDone(1);
}

// A signal sent on the thread's own core uses no message. The core handles an
// interrupt in user code here, so it is delivered at once. When the message is in
// the queue of that core it must stay marked as sent, or it is queued twice.
static void
__TestSignalOnOwnCore(void)
{
    __Reset(0);
    CHECK(__SignalFromCore(0) == OS_EOK);
    CHECK(g_interrupts[0] == 0);
    __CheckSignalsDone(1);

    // The direct delivery also handles the signal the message was sent for.
    CHECK(__SignalFromCore(1) == OS_EOK);
    CHECK(__SignalFromCore(0) == OS_EOK);
    CHECK(g_frames == 3 && __QueuedSignals() == 0);
    CHECK(__SignalMessageState() == ThreadSignalMessage_SENT);
    CHECK(g_references == 2);

    CHECK(__SignalFromCore(2) == OS_EOK);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 1 && g_interrupts[0] == 1);
    CHECK(__QueuedSignals() == 1 && g_references == 2);
    __HandleFunctions(0);
    __CheckSignalsDone(4);
}

// A signal of core 0 has been queued and not delivered. No message was used.
static void
__CheckSignalWaits(
    _In_ unsigned int frames)
{
    CHECK(g_frames == frames && __QueuedSignals() == 1);
    CHECK(atomic_load(&g_thread.Signaling.Pending) == 1);
    CHECK(__SignalMessageState() == ThreadSignalMessage_IDLE);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 0 && g_interrupts[0] == 0);
    CHECK(g_references == 1);
}

// A thread sends a signal to itself. That is a system call, so no interrupt is
// being handled on the core. CpuCoreExitInterrupt has cleared the context of the
// last interrupt, and a frame must not go there. The signal stays queued until
// SyscallHandle adds it to the context of the call.
static void
__TestSignalToItself(void)
{
    Context_t interrupted;
    Context_t systemCall;

    // An interrupt has come and gone in user code before the call.
    __Reset(0);
    memset(&interrupted, 0, sizeof(interrupted));
    memset(&systemCall, 0, sizeof(systemCall));
    CONTEXT_IP(&interrupted) = USER_ADDRESS;
    CONTEXT_IP(&systemCall)  = USER_ADDRESS;
    g_currentCore = 0;
    CpuCoreEnterInterrupt(&interrupted);
    CHECK(CpuCoreInterruptContext(&g_cores[0]) == &interrupted);
    CHECK(CpuCoreExitInterrupt(&interrupted) == &interrupted);
    CHECK(CpuCoreInterruptContext(&g_cores[0]) == NULL);

    CHECK(__SignalFromCore(0) == OS_EOK);
    __CheckSignalWaits(0);

    // The last step of SyscallHandle.
    SignalProcessQueued(&g_thread, &systemCall);
    CHECK(g_frameContext == &systemCall);
    __CheckSignalsDone(1);

    // Two signals of one call are both added, and each one only once.
    CHECK(__SignalFromCore(0) == OS_EOK);
    CHECK(__SignalFromCore(0) == OS_EOK);
    CHECK(g_frames == 1 && __QueuedSignals() == 2);
    SignalProcessQueued(&g_thread, &systemCall);
    __CheckSignalsDone(3);
    SignalProcessQueued(&g_thread, &systemCall);
    CHECK(g_frames == 3 && g_errors == 0);
}

// Another thread holds the mapping lock, so the frame cannot be written. The answer
// tells SyscallHandle to try again. Nothing may be lost or change its order.
static void
__TestBusyMappings(void)
{
    Context_t systemCall;

    // The first signal is added. The second one meets the lock and stays queued.
    __Reset(0);
    memset(&systemCall, 0, sizeof(systemCall));
    CONTEXT_IP(&systemCall) = USER_ADDRESS;
    g_cores[0].InterruptRegisters = NULL;
    g_currentCore = 0;
    CHECK(SignalSend(g_thread.Handle, SIGINT, NULL) == OS_EOK);
    CHECK(SignalSend(g_thread.Handle, SIGUSR1, NULL) == OS_EOK);
    g_frameResults[1] = OS_EBUSY;
    g_frameResults[2] = OS_EBUSY;
    CHECK(SignalProcessQueued(&g_thread, &systemCall) == OS_EBUSY);
    CHECK(g_frameTries == 2 && g_frames == 1 && __QueuedSignals() == 1);
    CHECK(atomic_load(&g_thread.Signaling.Pending) == 1);

    // A signal that arrives between two tries goes behind the one that waits.
    CHECK(SignalSend(g_thread.Handle, SIGUSR2, NULL) == OS_EOK);
    CHECK(SignalProcessQueued(&g_thread, &systemCall) == OS_EBUSY);
    CHECK(g_frameTries == 3 && g_frames == 1 && __QueuedSignals() == 2);
    CHECK(SignalProcessQueued(&g_thread, &systemCall) == OS_EOK);
    __CheckSignalsDone(3);
    CHECK(g_frameSignals[0] >> 24 == SIGINT && g_frameSignals[1] >> 24 == SIGUSR1 &&
          g_frameSignals[2] >> 24 == SIGUSR2);
    CHECK(g_errors == 0);

    // A stack that can never take the frame is no reason to try again.
    __Reset(0);
    g_cores[0].InterruptRegisters = NULL;
    g_currentCore = 0;
    CHECK(SignalSend(g_thread.Handle, SIGINT, NULL) == OS_EOK);
    g_frameResults[0] = OS_EINVALPARAMS;
    CHECK(SignalProcessQueued(&g_thread, &systemCall) == OS_EOK);
    CHECK(g_frameTries == 1 && g_errors == 1);
    __CheckSignalsDone(0);

    // The same without a queued signal, and without a handler to call.
    CHECK(SignalProcessQueued(&g_thread, &systemCall) == OS_EOK && g_frameTries == 1);
    CHECK(SignalSend(g_thread.Handle, SIGINT, NULL) == OS_EOK);
    g_signalHandler = 0;
    CHECK(SignalProcessQueued(&g_thread, &systemCall) == OS_EOK);
    CHECK(g_frameTries == 1 && __QueuedSignals() == 1);

    // An interrupt tries once and leaves the signal queued.
    __Reset(0);
    CHECK(__SignalFromCore(1) == OS_EOK);
    g_frameResults[0] = OS_EBUSY;
    __HandleFunctions(0);
    CHECK(g_frameTries == 1 && g_frames == 0 && __QueuedSignals() == 1);
}

// The message of another core arrives in an interrupt. User code gets the frame at
// once. Kernel code is a system call, which must not get one.
static void
__TestSignalInInterrupt(void)
{
    Context_t interrupted;
    Context_t systemCall;

    __Reset(0);
    memset(&interrupted, 0, sizeof(interrupted));
    memset(&systemCall, 0, sizeof(systemCall));
    CONTEXT_IP(&systemCall) = USER_ADDRESS;
    g_cores[0].InterruptRegisters = NULL;

    CONTEXT_IP(&interrupted) = USER_ADDRESS;
    CHECK(__SignalFromCore(1) == OS_EOK);
    g_currentCore = 0;
    CpuCoreEnterInterrupt(&interrupted);
    __HandleFunctions(0);
    CHECK(g_frameContext == &interrupted);
    CHECK(CpuCoreExitInterrupt(&interrupted) == &interrupted);
    __CheckSignalsDone(1);

    CONTEXT_IP(&interrupted) = KERNEL_ADDRESS;
    CHECK(__SignalFromCore(1) == OS_EOK);
    CpuCoreEnterInterrupt(&interrupted);
    __HandleFunctions(0);
    CHECK(CpuCoreExitInterrupt(&interrupted) == &interrupted);
    CHECK(g_frames == 1 && __QueuedSignals() == 1);
    CHECK(__SignalMessageState() == ThreadSignalMessage_IDLE && g_references == 1);

    SignalProcessQueued(&g_thread, &systemCall);
    CHECK(g_frameContext == &systemCall);
    __CheckSignalsDone(2);
}

// The sender is a system call of another thread on the core of the target. The
// target is not running, so its own saved context decides and nothing is written.
static void
__TestSignalToWaitingThread(void)
{
    __Reset(0);
    g_cores[0].InterruptRegisters = NULL;
    g_threadIsRunning = 0;
    CHECK(__SignalFromCore(0) == OS_EOK);
    __CheckSignalWaits(0);
    CHECK(atomic_load(&g_objects[0].State) == STATE_BLOCKED);

    // In kernel code its wait is broken, so its system call can return.
    __Reset(0);
    g_cores[0].InterruptRegisters = NULL;
    g_threadIsRunning = 0;
    CONTEXT_IP(&g_threadContext) = KERNEL_ADDRESS;
    CHECK(__SignalFromCore(0) == OS_EOK);
    __CheckSignalWaits(0);
    CHECK(atomic_load(&g_objects[0].State) == STATE_QUEUED);
}

// The target is on its way into a wait when the signal comes. Its call ends early and
// takes the signal before the message arrives. The message must not break the wait of the
// next system call, as no handler would run for that.
static void
__TestSignalTakenBeforeMessage(void)
{
    Context_t systemCall;

    __Reset(0);
    memset(&systemCall, 0, sizeof(systemCall));
    CONTEXT_IP(&systemCall) = USER_ADDRESS;
    CONTEXT_IP(&g_threadContext) = KERNEL_ADDRESS;
    g_cores[0].InterruptRegisters = NULL;
    CHECK(__SignalFromCore(1) == OS_EOK);
    CHECK(SignalProcessQueued(&g_thread, &systemCall) == OS_EOK && g_frames == 1);

    // The next call waits now.
    g_threadIsRunning = 0;
    __HandleFunctions(0);
    CHECK(atomic_load(&g_objects[0].State) == STATE_BLOCKED);
    __CheckSignalsDone(1);

    // The same when the sender has not raised the count for a taken signal yet.
    CHECK(__SignalFromCore(1) == OS_EOK);
    CHECK(SignalProcessQueued(&g_thread, &systemCall) == OS_EOK && g_frames == 2);
    atomic_store(&g_thread.Signaling.Pending, -1);
    __HandleFunctions(0);
    CHECK(atomic_load(&g_objects[0].State) == STATE_BLOCKED);
    atomic_store(&g_thread.Signaling.Pending, 0);

    // A signal that is still queued breaks the wait.
    CHECK(__SignalFromCore(1) == OS_EOK);
    __HandleFunctions(0);
    CHECK(atomic_load(&g_objects[0].State) == STATE_QUEUED && __QueuedSignals() == 1);
}

// A failed interrupt leaves the message queued with its reference. The callback
// runs when the core handles its next function interrupt.
static void
__TestSignalWithFailedInterrupt(void)
{
    __Reset(0);
    g_interruptStatus = OS_ENOENT;
    CHECK(__SignalFromCore(1) == OS_ENOENT);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 1);
    CHECK(__SignalMessageState() == ThreadSignalMessage_SENT);
    CHECK(g_references == 2);
    CHECK(g_errors == 1 && strstr(g_lastError, "failed to interrupt core 0") != NULL);

    // The message is still queued, so another signal must not queue it again.
    g_interruptStatus = OS_EOK;
    CHECK(__SignalFromCore(2) == OS_EOK);
    CHECK(__QueuedMessages(0, CpuFunctionCustom) == 1 && g_references == 2);
    __HandleFunctions(0);
    __CheckSignalsDone(2);
}

// The senders to several cores count the cores that were reached.
static void
__TestSendersToSeveralCores(void)
{
    unsigned int calls = 0;

    __Reset(POOL_COUNT);
    CHECK(ProcessorHaltOthers() == CORE_COUNT - 1 && g_warnings == 0);

    __Reset(1);
    CHECK(ProcessorHaltOthers() == 1);
    CHECK(g_errors == 2 && g_warnings == 2);
    CHECK(__QueuedMessages(0, CpuFunctionHalt) == 1 && g_interrupts[0] == 1);
    CHECK(__QueuedMessages(2, CpuFunctionHalt) == 0 && g_interrupts[2] == 0);
    CHECK(__QueuedMessages(3, CpuFunctionHalt) == 0 && g_interrupts[3] == 0);

    __Reset(2);
    CHECK(ProcessorMessageSend(1, CpuFunctionCustom, __CountCall, &calls, 1) == 2);
    CHECK(g_errors == 1 && g_interrupts[3] == 0);
    __HandleFunctions(0);
    __HandleFunctions(2);
    __HandleFunctions(3);
    CHECK(calls == 2);
}

int
main(void)
{
    // A fault ends the program, so the name of the test must be out before it runs.
#define RUN(test) do { puts(#test); fflush(NULL); test; } while (0)
    RUN(__TestManyWakes());
    RUN(__TestOneWakeAtATime());
    RUN(__TestMessageSentAgainInsideHandler());
    RUN(__TestObjectFreedInsideHandler(__DELIVERY_BY_TEST));
    RUN(__TestObjectFreedInsideHandler(__DELIVERY_AT_QUEUE));
    RUN(__TestTakenAtQueue());
    RUN(__TestPoolMessagesReturn());
    RUN(__TestEmptyPool());
    RUN(__TestFailedInterrupt());
    RUN(__TestSignalWithEmptyPool());
    RUN(__TestOneSignalMessageAtATime());
    RUN(__TestSignalMessageOrder());
    RUN(__TestSignalOnOwnCore());
    RUN(__TestSignalToItself());
    RUN(__TestBusyMappings());
    RUN(__TestSignalInInterrupt());
    RUN(__TestSignalToWaitingThread());
    RUN(__TestSignalTakenBeforeMessage());
    RUN(__TestSignalWithFailedInterrupt());
    RUN(__TestSendersToSeveralCores());
#undef RUN
    return 0;
}
