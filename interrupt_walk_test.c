/* Runs the walk counters of the interrupt table (kernel/interrupts/core) with real
 * threads. A thread stands for a CPU and dispatches interrupts through the real
 * dispatch.c, table.c and lifecycle.c. Another thread disables and releases
 * interrupts, and frees the memory that their handlers read. A wait that ends too
 * early is then a use after free, which ASan reports. A missing order between the
 * handler and the free is a race, which TSan reports.
 *
 * The controllers, the mappings and the core records are small models, and the
 * spinlock is a pthread mutex. Threads stop at a named point inside the models
 * until the test lets them go on, so every case but "stress" runs in the same order
 * each time. No case sleeps. */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// This replaces <spinlock.h>.
#define __VALI_IRQ_SPINLOCK_H__
#define OS_SPINLOCK_INIT { PTHREAD_MUTEX_INITIALIZER }

typedef struct Spinlock {
    pthread_mutex_t Native;
} Spinlock_t;

void SpinlockAcquireIrq(Spinlock_t* lock);
void SpinlockReleaseIrq(Spinlock_t* lock);

#ifndef CORE_TABLE_SOURCE
#define CORE_TABLE_SOURCE "../kernel/interrupts/core/table.c"
#endif
#ifndef CORE_LIFECYCLE_SOURCE
#define CORE_LIFECYCLE_SOURCE "../kernel/interrupts/core/lifecycle.c"
#endif
#ifndef CORE_DISPATCH_SOURCE
#define CORE_DISPATCH_SOURCE "../kernel/interrupts/core/dispatch.c"
#endif
#include CORE_TABLE_SOURCE
#include CORE_LIFECYCLE_SOURCE
#include CORE_DISPATCH_SOURCE
#include "../kernel/interrupts/core/oneshot.c"
#include "../librt/libds/sparse_array.c"

// Other threads may still run when a check fails, so leave without the exit
// handlers.
#define CHECK_TEXT(condition, text) do { \
        if (!(condition)) { \
            printf("line %d: %s\n", __LINE__, text); \
            fflush(stdout); \
            _exit(1); \
        } \
    } while (0)
#define CHECK(condition) CHECK_TEXT(condition, #condition)

// How long a thread may wait for another one. This only ends a broken run.
#define __WAIT_LIMIT_SECONDS 20

#define __TEST_CORES 4U

// Table indexes of the interrupts.
#define __LINE_FIRST  10
#define __LINE_SECOND 11
#define __LINE_THIRD  12

// How often a wait may look again before it has to end.
#define __LOOK_LIMIT 16

// Reservations each writer of the stress case makes and releases.
#define __STRESS_ROUNDS  1500
#define __STRESS_WRITERS 2U

// The places in the models where a thread can be stopped.
enum __Point {
    __PointNone,
    // A walk starts, and has not been counted yet. The end of a walk stops here too.
    __PointCount,
    // In a handler, before it reads the memory of its device.
    __PointHandler,
    // In ArchThreadYield, which only a wait calls.
    __PointYield,
    // In the controller, before the entry is marked as disabled.
    __PointDisable
};

enum __Progress {
    __ProgressStopped,
    __ProgressFinished
};

// Counts how often it was raised, and a thread can wait for that. The host's
// <semaphore.h> can't be used, as the kernel has a header with that name.
struct __Signal {
    pthread_mutex_t Lock;
    pthread_cond_t  Raised;
    unsigned int    Count;
};

// State has only the lasting state of the core. The interrupt active bit is
// t_interruptActive. The kernel stores the state with a volatile access, which gives
// no order between cores, so every access here is relaxed.
struct SystemCpuCore {
    CpuInterruptWalks_t       Walks;
    _Atomic(SystemCpuState_t) State;
    struct SystemCpuCore*     Next;
};

// What a handler works on. The writer frees it after the handler was removed.
struct __Device {
    uuid_t                Id;
    unsigned int          Value;
    // Table index that the handler dispatches, or 0. The handler then stops
    // before and after it.
    uint32_t              Child;
    // The handler releases its own reservation before it stops.
    int                   ReleaseSelf;
    // The handler stops its core for good after its first stop.
    int                   HaltCore;
    _Atomic(unsigned int) Calls;
};

// One thread that makes a call on a core. It stops each time it reaches Point. The
// test may change the fields while it is stopped.
struct __Worker {
    pthread_t       Thread;
    unsigned int    Core;
    enum __Point    Point;
    enum __Progress Progress;
    struct __Signal Arrived;
    struct __Signal Open;
    void          (*Call)(struct __Worker* worker);
    uuid_t          Id;
    uint32_t        Line;
    // Set while a dispatch loop shall start another walk.
    int             Repeat;
};

static struct SystemCpuCore g_cores[__TEST_CORES] = {
    { .State = CpuStateRunning, .Next = &g_cores[1] },
    { .State = CpuStateRunning, .Next = &g_cores[2] },
    { .State = CpuStateRunning, .Next = &g_cores[3] },
    { .State = CpuStateRunning, .Next = NULL }
};
static SystemMachine_t       g_machine = { .Processor.Cores = &g_cores[0] };
static _Atomic(unsigned int) g_liveEntries;
static _Atomic(int)          g_stressRuns;

static _Thread_local struct SystemCpuCore* t_core = &g_cores[0];
static _Thread_local struct __Worker*      t_worker;
static _Thread_local int                   t_interruptActive;
static _Thread_local unsigned int          t_spinlocksHeld;
static _Thread_local unsigned int          t_handlerCalls;
static _Thread_local unsigned int          t_handlerSum;

static void
__InitializeSignal(
    _Out_ struct __Signal* signal)
{
    CHECK(pthread_mutex_init(&signal->Lock, NULL) == 0);
    CHECK(pthread_cond_init(&signal->Raised, NULL) == 0);
    signal->Count = 0;
}

static void
__Raise(
    _In_ struct __Signal* signal)
{
    CHECK(pthread_mutex_lock(&signal->Lock) == 0);
    signal->Count++;
    CHECK(pthread_cond_signal(&signal->Raised) == 0);
    CHECK(pthread_mutex_unlock(&signal->Lock) == 0);
}

static void
__WaitFor(
    _In_ struct __Signal* signal)
{
    struct timespec limit;

    CHECK(clock_gettime(CLOCK_REALTIME, &limit) == 0);
    limit.tv_sec += __WAIT_LIMIT_SECONDS;
    CHECK(pthread_mutex_lock(&signal->Lock) == 0);
    while (signal->Count == 0) {
        CHECK_TEXT(pthread_cond_timedwait(&signal->Raised, &signal->Lock, &limit) == 0,
            "a thread did not get to the point that the test waits for");
    }
    signal->Count--;
    CHECK(pthread_mutex_unlock(&signal->Lock) == 0);
}

// Stops the calling thread if it is a worker that shall stop here.
static void
__PassPoint(
    _In_ enum __Point point)
{
    struct __Worker* worker = t_worker;

    if (worker == NULL || worker->Point != point) {
        return;
    }
    worker->Progress = __ProgressStopped;
    __Raise(&worker->Arrived);
    __WaitFor(&worker->Open);
}

static void*
__RunWorker(
    _In_ void* context)
{
    struct __Worker* worker = context;

    t_worker = worker;
    t_core = &g_cores[worker->Core];
    worker->Call(worker);
    CHECK(t_spinlocksHeld == 0 && !t_interruptActive);
    worker->Progress = __ProgressFinished;
    __Raise(&worker->Arrived);
    return NULL;
}

// Starts a worker. The caller has set Call and what the call needs.
static void
__StartWorker(
    _In_ struct __Worker* worker,
    _In_ unsigned int     core,
    _In_ enum __Point     point)
{
    worker->Core = core;
    worker->Point = point;
    __InitializeSignal(&worker->Arrived);
    __InitializeSignal(&worker->Open);
    CHECK(pthread_create(&worker->Thread, NULL, __RunWorker, worker) == 0);
}

// Waits until the worker stops or its call has returned.
static enum __Progress
__GetProgress(
    _In_ struct __Worker* worker)
{
    __WaitFor(&worker->Arrived);
    return worker->Progress;
}

// Lets a stopped worker go on to its next stop at point.
static void
__Continue(
    _In_ struct __Worker* worker,
    _In_ enum __Point     point)
{
    worker->Point = point;
    __Raise(&worker->Open);
}

// Lets a stopped worker run to its end.
static void
__FinishWorker(
    _In_ struct __Worker* worker)
{
    __Continue(worker, __PointNone);
    CHECK(__GetProgress(worker) == __ProgressFinished);
    CHECK(pthread_join(worker->Thread, NULL) == 0);
}

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* lock)
{
    CHECK(t_spinlocksHeld == 0);
    CHECK(pthread_mutex_lock(&lock->Native) == 0);
    t_spinlocksHeld++;
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* lock)
{
    CHECK(t_spinlocksHeld == 1);
    t_spinlocksHeld--;
    CHECK(pthread_mutex_unlock(&lock->Native) == 0);
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

SystemCpuCore_t*
CpuCoreCurrent(void)
{
    return t_core;
}

SystemCpuCore_t*
CpuCoreNext(
    _In_ SystemCpuCore_t* cpuCore)
{
    return cpuCore->Next;
}

CpuInterruptWalks_t*
CpuCoreInterruptWalks(
    _In_ SystemCpuCore_t* cpuCore)
{
    // Only the dispatch asks for its own counters in interrupt context without the
    // table lock.
    if (t_interruptActive && t_spinlocksHeld == 0) {
        __PassPoint(__PointCount);
    }
    return &cpuCore->Walks;
}

SystemCpuState_t
CpuCoreState(
    _In_ SystemCpuCore_t* cpuCore)
{
    SystemCpuState_t state = atomic_load_explicit(&cpuCore->State, memory_order_relaxed);

    return cpuCore == t_core && t_interruptActive ? state | CpuStateInterruptActive : state;
}

void
CpuCoreSetState(
    _In_ SystemCpuCore_t* cpuCore,
    _In_ SystemCpuState_t cpuState)
{
    CHECK(cpuCore == t_core && t_interruptActive && cpuState == CpuStateShutdown);
    atomic_store_explicit(&cpuCore->State, cpuState, memory_order_relaxed);
}

void
CpuCoreEnterInterrupt(
    _In_ Context_t* context)
{
    (void)context;
    CHECK(!t_interruptActive);
    t_interruptActive = 1;
}

Context_t*
CpuCoreExitInterrupt(
    _In_ Context_t* context)
{
    t_interruptActive = 0;
    return context;
}

void
ArchInterruptAcknowledge(
    _In_ uint32_t tableIndex)
{
    (void)tableIndex;
}

void
ArchThreadYield(void)
{
    CHECK_TEXT(!t_interruptActive, "a call in interrupt context waits");
    CHECK_TEXT(t_spinlocksHeld == 0, "a wait holds the table lock");
    __PassPoint(__PointYield);
    CHECK(sched_yield() == 0);
}

void
MemorySpaceSyncProcessPending(void)
{
}

void*
kmalloc(size_t size)
{
    void* memory = malloc(size);

    CHECK(memory != NULL);
    atomic_fetch_add(&g_liveEntries, 1);
    return memory;
}

void
kfree(void* memory)
{
    CHECK(atomic_fetch_sub(&g_liveEntries, 1) > 0);
    free(memory);
}

void*
dsalloc(size_t size)
{
    (void)size;
    CHECK(!"a leaf of the table is allocated");
    return NULL;
}

void
dsfree(void* memory)
{
    (void)memory;
    CHECK(!"a leaf of the table is freed");
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    CHECK_TEXT(level != OSSYSLOGLEVEL_ERROR && level != OSSYSLOGLEVEL_WARNING, format);
}

InterruptFunctionTable_t*
GetFastInterruptTable(void)
{
    static InterruptFunctionTable_t table;

    return &table;
}

void
InterruptBusHandlerInvoke(
    _In_Opt_ struct InterruptBusHandler* handler,
    _In_     InterruptFunctionTable_t*   table)
{
    (void)table;
    CHECK(handler == NULL);
}

uuid_t
InterruptCurrentOwner(void)
{
    return 2;
}

oserr_t
AcquireHandleReference(
    _In_      uuid_t       handleId,
    _In_      HandleType_t handleType,
    _Out_Opt_ void**       resourceOut)
{
    (void)handleId;
    (void)handleType;
    (void)resourceOut;
    return OS_ENOTSUPPORTED;
}

oserr_t
InterruptValidateResources(
    _In_ InterruptResourceTable_t* resources)
{
    return resources->Handler != NULL ? OS_EOK : OS_EINVALPARAMS;
}

// The mapping of a driver's memory. The model copies the device, so the memory of
// the handler is gone once the mapping is released.
oserr_t
InterruptResolveResources(
    _In_    uuid_t                    id,
    _In_    InterruptResourceTable_t* source,
    _InOut_ InterruptResourceTable_t* destination)
{
    struct __Device* mapping = malloc(sizeof(struct __Device));

    (void)id;
    CHECK(mapping != NULL);
    memset(mapping, 0, sizeof(struct __Device));
    mapping->Value = ((struct __Device*)source->MemoryResources[0].Address)->Value;
    destination->Handler = source->Handler;
    destination->MemoryResources[0].Address = (uintptr_t)mapping;
    return OS_EOK;
}

void
InterruptReleaseEvent(
    _InOut_ InterruptResourceTable_t* resources)
{
    (void)resources;
}

oserr_t
InterruptReleaseResources(
    _In_    uuid_t                    id,
    _InOut_ InterruptResourceTable_t* resources)
{
    (void)id;
    free((void*)resources->MemoryResources[0].Address);
    memset(resources, 0, sizeof(InterruptResourceTable_t));
    return OS_EOK;
}

oserr_t
InterruptMessageControllerLookup(
    _In_  uuid_t                        controllerId,
    _In_  int                           kernelHandlers,
    _Out_ SystemInterruptController_t** controllerOut)
{
    (void)controllerId;
    (void)kernelHandlers;
    (void)controllerOut;
    return OS_ENOENT;
}

unsigned int
InterruptMessageControllerCapacity(
    _In_ SystemInterruptController_t* controller)
{
    (void)controller;
    return 0;
}

oserr_t
InterruptControllerAllocateMessage(
    _In_  SystemInterruptController_t*   controller,
    _In_  uint32_t                       ordinal,
    _In_  unsigned int                   flags,
    _Out_ InterruptControllerResource_t* resource)
{
    (void)controller;
    (void)ordinal;
    (void)flags;
    (void)resource;
    return OS_ENOTSUPPORTED;
}

oserr_t
InterruptSelectRoute(
    _InOut_ InterruptDescriptor_t*         descriptor,
    _In_    unsigned int                   flags,
    _Out_   InterruptControllerResource_t* resource)
{
    resource->Line = descriptor->Line;
    resource->Flags = flags;
    resource->TableIndex = (uuid_t)descriptor->Line;
    return OS_EOK;
}

oserr_t
InterruptControllerSetEnabled(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  enable)
{
    (void)resource;
    if (!enable) {
        __PassPoint(__PointDisable);
    }
    return OS_EOK;
}

oserr_t
InterruptControllerRelease(
    _In_ const InterruptControllerResource_t* resource,
    _In_ int                                  retire)
{
    (void)resource;
    (void)retire;
    return OS_EOK;
}

oserr_t
InterruptControllerCheckOneShot(
    _In_ const InterruptControllerResource_t* resource)
{
    (void)resource;
    return OS_ENOTSUPPORTED;
}

void
InterruptControllerMaskLine(
    _In_ const InterruptControllerResource_t* resource)
{
    (void)resource;
}

void
InterruptControllerUnmaskLine(
    _In_ const InterruptControllerResource_t* resource)
{
    (void)resource;
}

// Stops the core for good, as ProcessorHaltHandler does. The worker counts as stopped,
// and never goes on. It ends with the process.
static void
__HaltCore(void)
{
    CpuCoreSetState(CpuCoreCurrent(), CpuStateShutdown);
    t_worker->Progress = __ProgressStopped;
    __Raise(&t_worker->Arrived);
    for (;;) {
        (void)pause();
    }
}

// Reads the device before and after each stop. Never answers handled, so a walk
// always goes on to the next entry of the slot.
static irqstatus_t
__DeviceHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    struct __Device* device = context;

    (void)table;
    t_handlerCalls++;
    atomic_fetch_add_explicit(&device->Calls, 1, memory_order_relaxed);
    if (device->ReleaseSelf) {
        CHECK(InterruptUnregister(device->Id) == OS_EOK);
    }
    __PassPoint(__PointHandler);
    t_handlerSum += device->Value;
    if (device->HaltCore) {
        __HaltCore();
    }
    if (device->Child != 0) {
        InterruptHandleDirect(device->Child);
        __PassPoint(__PointHandler);
        t_handlerSum += device->Value;
    }
    return IRQSTATUS_NOT_HANDLED;
}

static irqstatus_t
__MappedHandler(
    _In_ InterruptFunctionTable_t* table,
    _In_ void*                     context)
{
    InterruptResourceTable_t* resources = context;

    return __DeviceHandler(table, (void*)resources->MemoryResources[0].Address);
}

// Reserves a line for a new device, and binds and enables its handler. With
// INTERRUPT_KERNEL the handler gets the device itself, else it gets a mapping.
static struct __Device*
__CreateDevice(
    _In_ int          line,
    _In_ unsigned int flags)
{
    InterruptDescriptor_t descriptor = { .Line = line };
    struct __Device*      device = malloc(sizeof(struct __Device));

    CHECK(device != NULL);
    memset(device, 0, sizeof(struct __Device));
    device->Value = 1;
    descriptor.Context = device;
    if (flags & INTERRUPT_KERNEL) {
        descriptor.ResourceTable.Handler = __DeviceHandler;
    } else {
        descriptor.ResourceTable.Handler = __MappedHandler;
        descriptor.ResourceTable.MemoryResources[0].Address = (uintptr_t)device;
    }
    CHECK(InterruptReserve(&descriptor, flags, &device->Id) == OS_EOK);
    CHECK(InterruptBind(device->Id, &descriptor.ResourceTable, NULL) == OS_EOK);
    CHECK(InterruptSetEnabled(device->Id, 1) == OS_EOK);
    return device;
}

// Releases the reservation of a device, then frees what its handler reads.
static void
__DestroyDevice(
    _In_ struct __Device* device)
{
    CHECK(InterruptUnregister(device->Id) == OS_EOK);
    free(device);
}

// Every reservation is gone, and no core is inside a walk.
static void
__CheckEmpty(void)
{
    CHECK(InterruptReclaimRetired() == OS_EOK);
    CHECK(g_retiredInterrupts == NULL && atomic_load(&g_liveEntries) == 0);
    for (unsigned int i = 0; i < __TEST_CORES; i++) {
        CHECK(atomic_load(&g_cores[i].Walks.Depth) == 0);
    }
    for (int line = __LINE_FIRST; line <= __LINE_THIRD; line++) {
        CHECK(InterruptGetPenalty(line) == 0);
    }
}

static void
__CallDispatch(
    _In_ struct __Worker* worker)
{
    do {
        InterruptHandle(NULL, worker->Line);
    } while (worker->Repeat);
}

static void
__CallDisable(
    _In_ struct __Worker* worker)
{
    CHECK(InterruptSetEnabled(worker->Id, 0) == OS_EOK);
}

static void
__CallRelease(
    _In_ struct __Worker* worker)
{
    CHECK(InterruptUnregister(worker->Id) == OS_EOK);
}

// Starts a worker that takes an interrupt on a core, and waits until its handler
// has stopped.
static void
__StartHandler(
    _In_ struct __Worker* worker,
    _In_ unsigned int     core,
    _In_ uint32_t         line)
{
    worker->Call = __CallDispatch;
    worker->Line = line;
    __StartWorker(worker, core, __PointHandler);
    CHECK(__GetProgress(worker) == __ProgressStopped);
}

// A handler runs on one core. A disable on another core waits for it, whichever core
// it is, and returns once the handler is done.
static void
__TestWait(void)
{
    for (unsigned int core = 0; core < __TEST_CORES; core++) {
        struct __Device* device = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
        struct __Worker  reader = { 0 };
        struct __Worker  writer = { .Call = __CallDisable, .Id = device->Id };

        __StartHandler(&reader, core, __LINE_FIRST);
        __StartWorker(&writer, (core + 1) % __TEST_CORES, __PointYield);
        for (unsigned int i = 0; i < 3; i++) {
            CHECK_TEXT(__GetProgress(&writer) == __ProgressStopped, "a wait ends while a handler runs on a core");
            __Continue(&writer, __PointYield);
        }
        CHECK_TEXT(__GetProgress(&writer) == __ProgressStopped, "a wait ends while a handler runs on a core");
        __FinishWorker(&reader);
        __FinishWorker(&writer);
        __DestroyDevice(device);
        __CheckEmpty();
    }
}

// The interrupt comes just before the entry is marked as disabled, so its walk still
// calls the handler. The disable has to look at the cores after that change.
static void
__TestChangeFirst(void)
{
    struct __Device* device = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
    struct __Worker  reader = { 0 };
    struct __Worker  writer = { .Call = __CallDisable, .Id = device->Id };

    __StartWorker(&writer, 0, __PointDisable);
    CHECK(__GetProgress(&writer) == __ProgressStopped);
    __StartHandler(&reader, 1, __LINE_FIRST);
    __Continue(&writer, __PointYield);
    CHECK_TEXT(__GetProgress(&writer) == __ProgressStopped, "a wait looks at the cores before the change");
    __FinishWorker(&reader);
    __FinishWorker(&writer);
    __DestroyDevice(device);
    __CheckEmpty();
}

// An interrupt that is not counted yet has loaded nothing. The entry is released and
// freed before the walk goes on, and the walk then finds an empty slot.
static void
__TestCountFirst(void)
{
    struct __Device* device = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
    struct __Worker  reader = { .Call = __CallDispatch, .Line = __LINE_FIRST };
    struct __Worker  writer = { .Call = __CallRelease, .Id = device->Id };

    __StartWorker(&reader, 1, __PointCount);
    CHECK(__GetProgress(&reader) == __ProgressStopped);
    __StartWorker(&writer, 0, __PointYield);
    CHECK_TEXT(__GetProgress(&writer) == __ProgressFinished, "a wait sees a walk that is not counted yet");
    CHECK(pthread_join(writer.Thread, NULL) == 0);
    CHECK(atomic_load_explicit(&device->Calls, memory_order_relaxed) == 0);
    free(device);
    __FinishWorker(&reader);
    __CheckEmpty();
}

// Two cores are always busy. Each ends its walk and starts the next one while the
// other is inside a handler, so the cores are never idle at the same time. Every
// time the writer looks, both are inside a walk.
static void
__TestNeverIdle(void)
{
    struct __Device* device = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
    struct __Device* released = __CreateDevice(__LINE_SECOND, INTERRUPT_KERNEL);
    struct __Worker  readers[2] = { { .Repeat = 1 }, { .Repeat = 1 } };
    struct __Worker  writer = { .Call = __CallRelease, .Id = released->Id };
    unsigned int     looks = 0;

    __StartHandler(&readers[0], 1, __LINE_FIRST);
    __StartHandler(&readers[1], 2, __LINE_FIRST);
    __StartWorker(&writer, 0, __PointYield);
    while (__GetProgress(&writer) == __ProgressStopped) {
        CHECK_TEXT(++looks < __LOOK_LIMIT, "a wait does not end while the cores are never idle together");
        for (unsigned int i = 0; i < 2; i++) {
            CHECK(atomic_load(&g_cores[2 - i].Walks.Depth) == 1);
            __Continue(&readers[i], __PointHandler);
            CHECK(__GetProgress(&readers[i]) == __ProgressStopped);
        }
        __Continue(&writer, __PointYield);
    }
    CHECK(looks != 0 && pthread_join(writer.Thread, NULL) == 0);
    CHECK(InterruptGetPenalty(__LINE_SECOND) == 0);
    free(released);

    for (unsigned int i = 0; i < 2; i++) {
        readers[i].Repeat = 0;
        __FinishWorker(&readers[i]);
    }
    __DestroyDevice(device);
    __CheckEmpty();
}

// A handler dispatches another interrupt, as the parent of a cascade does. The end
// of the inner walk is not the end of the outer one, which still uses its device. A
// disable waits once, so the writer can't stop in a second wait after a wrong end.
static void
__TestNested(void)
{
    struct __Device* parent = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
    struct __Device* child = __CreateDevice(__LINE_SECOND, INTERRUPT_KERNEL);
    struct __Worker  reader = { 0 };
    struct __Worker  writer = { .Call = __CallDisable, .Id = parent->Id };

    parent->Child = __LINE_SECOND;
    __StartHandler(&reader, 1, __LINE_FIRST);
    __StartWorker(&writer, 0, __PointYield);
    CHECK(__GetProgress(&writer) == __ProgressStopped);

    // The reader stops in the child, and then in the parent after the inner walk.
    __Continue(&reader, __PointHandler);
    CHECK(__GetProgress(&reader) == __ProgressStopped);
    CHECK(atomic_load(&g_cores[1].Walks.Depth) == 2);
    __Continue(&reader, __PointHandler);
    CHECK(__GetProgress(&reader) == __ProgressStopped);
    for (unsigned int i = 0; i < 3; i++) {
        __Continue(&writer, __PointYield);
        CHECK_TEXT(__GetProgress(&writer) == __ProgressStopped, "a wait ends with an inner walk");
    }
    CHECK(atomic_load(&g_cores[1].Walks.Depth) == 1);
    __FinishWorker(&reader);
    __FinishWorker(&writer);
    __DestroyDevice(parent);
    __DestroyDevice(child);
    __CheckEmpty();
}

// Core 1 is stopped for good inside a walk, first while a disable waits for it and then
// before a release begins. Neither waits for the end of that walk, which never comes.
// The disable still waits for core 2, whose handler runs. The release frees the entry
// and the device that the walk of core 1 used.
static void
__TestHalted(void)
{
    struct __Device* halt = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
    struct __Device* device = __CreateDevice(__LINE_SECOND, INTERRUPT_KERNEL);
    struct __Worker  halted = { 0 };
    struct __Worker  reader = { 0 };
    struct __Worker  writer = { .Call = __CallDisable, .Id = device->Id };
    struct __Worker  releaser = { .Call = __CallRelease, .Id = halt->Id };

    halt->HaltCore = 1;
    __StartHandler(&halted, 1, __LINE_FIRST);
    __StartHandler(&reader, 2, __LINE_SECOND);
    __StartWorker(&writer, 0, __PointYield);
    CHECK_TEXT(__GetProgress(&writer) == __ProgressStopped, "a wait ends while a handler runs on a core");

    __Continue(&halted, __PointNone);
    CHECK(__GetProgress(&halted) == __ProgressStopped);
    CHECK(CpuCoreState(&g_cores[1]) == CpuStateShutdown && atomic_load(&g_cores[1].Walks.Depth) == 1);
    for (unsigned int i = 0; i < 3; i++) {
        __Continue(&writer, __PointYield);
        CHECK_TEXT(__GetProgress(&writer) == __ProgressStopped, "a wait ends while a handler runs on a core");
    }
    __FinishWorker(&reader);
    __Continue(&writer, __PointYield);
    CHECK_TEXT(__GetProgress(&writer) == __ProgressFinished, "a wait does not end for a core that is stopped for good");
    CHECK(pthread_join(writer.Thread, NULL) == 0);

    __StartWorker(&releaser, 0, __PointYield);
    CHECK_TEXT(__GetProgress(&releaser) == __ProgressFinished, "a wait does not end for a core that is stopped for good");
    CHECK(pthread_join(releaser.Thread, NULL) == 0);
    free(halt);
    __DestroyDevice(device);
    CHECK(g_retiredInterrupts == NULL && atomic_load(&g_liveEntries) == 0);
}

// A disable waits for core 2 and has passed core 1. A handler on core 1 then releases
// its own reservation, and its walk still uses the entry. The end of the wait must
// not free that entry.
static void
__TestRetiredLater(void)
{
    struct __Device* device = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
    struct __Device* later = __CreateDevice(__LINE_SECOND, INTERRUPT_KERNEL);
    struct __Worker  readers[2] = { 0 };
    struct __Worker  writer = { .Call = __CallDisable, .Id = device->Id };

    later->ReleaseSelf = 1;
    __StartHandler(&readers[1], 2, __LINE_FIRST);
    __StartWorker(&writer, 0, __PointYield);
    CHECK(__GetProgress(&writer) == __ProgressStopped);
    __StartHandler(&readers[0], 1, __LINE_SECOND);
    __FinishWorker(&readers[1]);
    __FinishWorker(&writer);
    CHECK_TEXT(g_retiredInterrupts != NULL && g_retiredInterrupts->Id == later->Id,
        "a wait frees an entry that was retired after it looked at the cores");
    CHECK(InterruptGetPenalty(__LINE_SECOND) != 0);

    __FinishWorker(&readers[0]);
    free(later);
    __DestroyDevice(device);
    __CheckEmpty();
}

// A handler releases its own reservation. Until its walk is over, a reclaim leaves the
// entry and its penalty alone and does not wait. After that it gives both back.
static void
__TestReclaim(void)
{
    for (unsigned int core = 0; core < __TEST_CORES; core++) {
        struct __Device* device = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL | INTERRUPT_EXCLUSIVE);
        struct __Worker  reader = { 0 };

        device->ReleaseSelf = 1;
        __StartHandler(&reader, core, __LINE_FIRST);
        CHECK_TEXT(InterruptReclaimRetired() == OS_EBUSY, "a reclaim runs while a core is inside a walk");
        CHECK(g_retiredInterrupts != NULL && InterruptGetPenalty(__LINE_FIRST) == INTERRUPT_NONE);
        __FinishWorker(&reader);
        free(device);

        CHECK(InterruptReclaimRetired() == OS_EOK && g_retiredInterrupts == NULL);
        CHECK_TEXT(InterruptGetPenalty(__LINE_FIRST) == 0, "the penalty of a freed entry is not given back");
        __CheckEmpty();
    }
}

// An entry with an InterruptGet reference stays allocated after the release that
// waited, without its penalty. The last InterruptPut frees it.
static void
__TestReference(void)
{
    struct __Device*   device = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
    uuid_t             id = device->Id;
    SystemInterrupt_t* entry = InterruptGet(id);

    CHECK(entry != NULL);
    __DestroyDevice(device);
    CHECK_TEXT(atomic_load(&g_liveEntries) == 1, "an entry is freed while it has a reference");
    CHECK(g_retiredInterrupts == entry && entry->Id == id && InterruptGetPenalty(__LINE_FIRST) == 0);
    InterruptPut(entry);
    __CheckEmpty();
}

// Takes interrupts on the first line, and on the second one, whose handler
// dispatches the first line again.
static void
__CallStressReader(
    _In_ struct __Worker* worker)
{
    (void)worker;
    while (atomic_load_explicit(&g_stressRuns, memory_order_relaxed)) {
        InterruptHandle(NULL, __LINE_FIRST);
        InterruptHandle(NULL, __LINE_SECOND);
    }
    CHECK(t_handlerCalls != 0 && t_handlerSum >= t_handlerCalls);
}

// Adds a handler to the first line and removes it again. Every second one belongs to
// a driver, whose mapping the unbind frees. The counter of the calls is relaxed, so
// it gives TSan no order between the handler and the free.
static void
__CallStressWriter(
    _In_ struct __Worker* worker)
{
    for (unsigned int i = 0; i < __STRESS_ROUNDS; i++) {
        int              kernel = (i + worker->Core) % 2 == 0;
        struct __Device* device = __CreateDevice(__LINE_FIRST, kernel ? INTERRUPT_KERNEL : 0);

        while (kernel && atomic_load_explicit(&device->Calls, memory_order_relaxed) == 0) {
            CHECK(sched_yield() == 0);
        }
        if (i % 3 == 0) {
            CHECK(InterruptSetEnabled(device->Id, 0) == OS_EOK);
            CHECK(InterruptUnbind(device->Id) == OS_EOK);
        }
        __DestroyDevice(device);
    }
}

static void
__TestStress(void)
{
    struct __Device* device = __CreateDevice(__LINE_FIRST, INTERRUPT_KERNEL);
    struct __Device* parent = __CreateDevice(__LINE_SECOND, INTERRUPT_KERNEL);
    struct __Worker  readers[__TEST_CORES] = { 0 };
    struct __Worker  writers[__STRESS_WRITERS] = { 0 };

    parent->Child = __LINE_FIRST;
    atomic_store(&g_stressRuns, 1);
    for (unsigned int i = 1; i < __TEST_CORES; i++) {
        readers[i].Call = __CallStressReader;
        __StartWorker(&readers[i], i, __PointNone);
    }

    // Core 0 takes no interrupts. The writers only need a core that no reader has.
    for (unsigned int i = 0; i < __STRESS_WRITERS; i++) {
        writers[i].Call = __CallStressWriter;
        __StartWorker(&writers[i], 0, __PointNone);
    }
    for (unsigned int i = 0; i < __STRESS_WRITERS; i++) {
        CHECK(pthread_join(writers[i].Thread, NULL) == 0);
    }
    atomic_store(&g_stressRuns, 0);
    for (unsigned int i = 1; i < __TEST_CORES; i++) {
        CHECK(pthread_join(readers[i].Thread, NULL) == 0);
        CHECK(atomic_load(&g_cores[i].Walks.Finished) != 0);
    }
    __DestroyDevice(parent);
    __DestroyDevice(device);
    __CheckEmpty();
}

static const struct {
    const char* Name;
    void      (*Run)(void);
} g_cases[] = {
    { "wait", __TestWait },
    { "change-first", __TestChangeFirst },
    { "count-first", __TestCountFirst },
    { "never-idle", __TestNeverIdle },
    { "nested", __TestNested },
    { "halted", __TestHalted },
    { "retired-later", __TestRetiredLater },
    { "reclaim", __TestReclaim },
    { "reference", __TestReference },
    { "stress", __TestStress }
};

// Runs the named case, or lists the cases.
int
main(int argc, char** argv)
{
    for (unsigned int i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            CHECK(InterruptTableConstruct() == OS_EOK);
            g_cases[i].Run();
            CHECK(t_spinlocksHeld == 0);
            return 0;
        }
    }
    return argc < 2 ? 0 : 2;
}
