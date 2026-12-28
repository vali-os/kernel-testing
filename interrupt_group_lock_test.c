/* Runs the interrupt groups (kernel/interrupts/group) with real threads, and checks
 * how operations on one group wait for each other: a second operation waits and
 * then runs, a released group stays allocated until the last waiting thread has let
 * go of it, the cleanup after a process waits for operations in flight, and the
 * acknowledge of a one-shot line waits for nobody.
 *
 * The mutex and the spinlock of the kernel are pthread mutexes here. The interrupt
 * core, the controllers and the bus handlers are small models. Threads stop at a
 * named point inside the models until the test lets them go on, so every case runs
 * in the same order each time and no case sleeps. */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// These replace <mutex.h> and <spinlock.h>.
#define __VALI_MUTEX_H__
#define __VALI_IRQ_SPINLOCK_H__
#define MUTEX_FLAG_PLAIN 0
#define OS_SPINLOCK_INIT { PTHREAD_MUTEX_INITIALIZER }

typedef struct Spinlock {
    pthread_mutex_t Native;
} Spinlock_t;

// Waiters counts the threads that wait in MutexLock. Marker stands for what the
// kernel's MutexUnlock reads after it has unlocked the mutex.
typedef struct Mutex {
    pthread_mutex_t      Native;
    _Atomic(unsigned int) Waiters;
    _Atomic(unsigned int) Marker;
} Mutex_t;

void SpinlockAcquireIrq(Spinlock_t* lock);
void SpinlockReleaseIrq(Spinlock_t* lock);
void MutexConstruct(Mutex_t* mutex, unsigned int configuration);
void MutexDestruct(Mutex_t* mutex);
void MutexLock(Mutex_t* mutex);
void MutexUnlock(Mutex_t* mutex);

#ifndef GROUP_SOURCE
#define GROUP_SOURCE "../kernel/interrupts/group/group.c"
#endif
#ifndef GROUP_BUS_SOURCE
#define GROUP_BUS_SOURCE "../kernel/interrupts/group/bus.c"
#endif
#ifndef GROUP_REAP_SOURCE
#define GROUP_REAP_SOURCE "../kernel/interrupts/group/reap.c"
#endif

// Every atomic_load in group.c reads the Enabled flag of a group. A thread can be
// stopped right after such a read, so between the two reads of the acknowledge. The
// headers of group.c come first, as their own atomic_load stays as it is.
#include <heap.h>
#include "internal.h"

static int __LoadEnabled(_Atomic(int)* enabled);

#pragma push_macro("atomic_load")
#undef atomic_load
#define atomic_load(object) __LoadEnabled(object)
#include GROUP_SOURCE
#pragma pop_macro("atomic_load")
#include GROUP_BUS_SOURCE
#include GROUP_REAP_SOURCE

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

#define __TEST_VECTORS 1024
#define __TEST_GROUPS  16
#define __TEST_DEVICE  42

// The places in the models where a thread can be stopped.
enum __Point {
    __PointNone,
    // In MutexLock, before the wait for a mutex that another thread holds.
    __PointWaiting,
    // In MutexLock, after this thread got the mutex.
    __PointLocked,
    // In MutexUnlock, after the mutex is free and before MutexUnlock returns.
    __PointUnlocked,
    // In SpinlockReleaseIrq, when this thread also holds the mutex of a group.
    __PointListingRead,
    // In group.c, after a read of the Enabled flag of a group.
    __PointEnabledRead,
    __PointSetEnabled,
    __PointUnbind,
    __PointRelease,
    __PointCheckUnbound
};

// Counts how often it was raised, and a thread can wait for that. The host's
// <semaphore.h> can't be used, as the kernel has a header with that name.
struct __Signal {
    pthread_mutex_t Lock;
    pthread_cond_t  Raised;
    unsigned int    Count;
};

// One thread that makes one call. Arrived is raised when it reaches Point, and it
// goes on when Open is raised.
struct __Worker {
    pthread_t       Thread;
    enum __Point    Point;
    struct __Signal Arrived;
    struct __Signal Open;
    uuid_t          Process;
    uuid_t          Handle;
    oserr_t       (*Call)(uuid_t handle);
    oserr_t         Status;
};

// The interrupt core changes a vector only for the thread that holds the mutex of
// its group. The fields are plain, so TSan reports two threads in one group.
struct __Vector {
    unsigned int Bound;
    unsigned int Enabled;
    unsigned int Released;
    unsigned int Detached;
};

// What g_groupLock guards, as it was when the lock was last released.
struct __GuardedState {
    struct __InterruptGroup*     Group;
    uint32_t                     Users;
    enum __InterruptGroupListing Listing;
};

static _Thread_local struct __Worker* t_worker;
static _Thread_local uuid_t           t_process;
static _Thread_local int              t_interruptActive;
static _Thread_local unsigned int     t_spinlocksHeld;
static _Thread_local unsigned int     t_mutexesHeld;
// Set while a call runs that must not wait for any group.
static _Thread_local int              t_mustNotWait;

static struct __GuardedState g_guarded[__TEST_GROUPS];
static unsigned int          g_guardedCount;
static struct __Vector       g_vectors[__TEST_VECTORS];
static _Atomic(unsigned int) g_vectorCount;
static _Atomic(unsigned int) g_liveGroups;
static _Atomic(unsigned int) g_busReferences;
static _Atomic(unsigned int) g_holdsEnded;
static _Atomic(int)          g_unbindFailures;
static _Atomic(int)          g_releaseFailures;
// Raised each time a thread has to wait for a mutex.
static struct __Signal       g_waiting;
// Raised each time a thread has to wait for g_groupLock.
static struct __Signal       g_spinning;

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

// Stops the calling thread if it is a worker that shall stop here. It stops once.
static void
__PassPoint(
    _In_ enum __Point point)
{
    struct __Worker* worker = t_worker;

    if (worker == NULL || worker->Point != point) {
        return;
    }
    t_worker = NULL;
    __Raise(&worker->Arrived);
    __WaitFor(&worker->Open);
}

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* lock)
{
    struct __InterruptGroup* group;
    unsigned int             i = 0;

    CHECK(t_spinlocksHeld == 0);
    if (pthread_mutex_trylock(&lock->Native) != 0) {
        __Raise(&g_spinning);
        CHECK(pthread_mutex_lock(&lock->Native) == 0);
    }
    t_spinlocksHeld++;

    CHECK(lock == &g_groupLock);
    for (group = g_groups; group != NULL; group = group->Next, i++) {
        CHECK_TEXT(i < g_guardedCount && g_guarded[i].Group == group, "the group list changed outside g_groupLock");
        CHECK_TEXT(g_guarded[i].Users == group->Users, "Users changed outside g_groupLock");
        CHECK_TEXT(g_guarded[i].Listing == group->Listing, "Listing changed outside g_groupLock");
    }
    CHECK_TEXT(i == g_guardedCount, "the group list changed outside g_groupLock");
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* lock)
{
    struct __InterruptGroup* group;

    CHECK(t_spinlocksHeld == 1);
    g_guardedCount = 0;
    for (group = g_groups; group != NULL; group = group->Next) {
        CHECK(g_guardedCount < __TEST_GROUPS);
        g_guarded[g_guardedCount++] = (struct __GuardedState) { group, group->Users, group->Listing };
    }
    t_spinlocksHeld--;
    CHECK(pthread_mutex_unlock(&lock->Native) == 0);
    if (t_mutexesHeld != 0) {
        __PassPoint(__PointListingRead);
    }
}

static int
__LoadEnabled(
    _In_ _Atomic(int)* enabled)
{
    int value = atomic_load(enabled);

    __PassPoint(__PointEnabledRead);
    return value;
}

void
MutexConstruct(
    _In_ Mutex_t*     mutex,
    _In_ unsigned int configuration)
{
    CHECK(configuration == MUTEX_FLAG_PLAIN);
    CHECK(pthread_mutex_init(&mutex->Native, NULL) == 0);
    atomic_init(&mutex->Waiters, 0);
    atomic_init(&mutex->Marker, 0);
}

void
MutexDestruct(
    _In_ Mutex_t* mutex)
{
    CHECK_TEXT(atomic_load(&mutex->Waiters) == 0, "a group is freed while a thread waits for it");
    CHECK_TEXT(pthread_mutex_trylock(&mutex->Native) == 0, "a group is freed while its mutex is held");
    CHECK(pthread_mutex_unlock(&mutex->Native) == 0);
    CHECK(pthread_mutex_destroy(&mutex->Native) == 0);
}

void
MutexLock(
    _In_ Mutex_t* mutex)
{
    CHECK_TEXT(t_spinlocksHeld == 0, "a mutex is locked with g_groupLock held");
    CHECK_TEXT(t_mutexesHeld == 0, "a thread locks a second group mutex");
    CHECK_TEXT(!t_mustNotWait, "a call that must not wait locks the mutex");
    CHECK(!t_interruptActive);

    if (pthread_mutex_trylock(&mutex->Native) != 0) {
        atomic_fetch_add(&mutex->Waiters, 1);
        __Raise(&g_waiting);
        __PassPoint(__PointWaiting);
        CHECK(pthread_mutex_lock(&mutex->Native) == 0);
        atomic_fetch_sub(&mutex->Waiters, 1);
    }
    t_mutexesHeld++;
    __PassPoint(__PointLocked);
}

void
MutexUnlock(
    _In_ Mutex_t* mutex)
{
    CHECK_TEXT(t_mutexesHeld == 1, "a mutex is unlocked that this thread does not hold");
    t_mutexesHeld--;
    CHECK(pthread_mutex_unlock(&mutex->Native) == 0);
    __PassPoint(__PointUnlocked);

    // The kernel's MutexUnlock reads the flags of the mutex here.
    CHECK(atomic_load(&mutex->Marker) == 0);
}

void*
kmalloc(size_t size)
{
    void* memory = malloc(size);

    CHECK(memory != NULL);
    atomic_fetch_add(&g_liveGroups, 1);
    return memory;
}

void
kfree(void* memory)
{
    CHECK(atomic_fetch_sub(&g_liveGroups, 1) > 0);
    free(memory);
}

void
LogAppendMessage(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    (void)level;
    (void)format;
}

uuid_t
InterruptCurrentOwner(void)
{
    return t_process;
}

int
InterruptGetActiveStatus(void)
{
    return t_interruptActive;
}

// Finds the vector of a reservation for a call that changes it. Only a thread
// that holds the mutex of the group may do that.
static struct __Vector*
__GetVector(
    _In_ uuid_t id)
{
    CHECK_TEXT(t_mutexesHeld == 1, "a vector is changed without the mutex of its group");
    CHECK(t_spinlocksHeld == 0);
    CHECK(id != UUID_INVALID && id <= atomic_load(&g_vectorCount));
    CHECK(g_vectors[id - 1].Released == 0);
    return &g_vectors[id - 1];
}

static oserr_t
__ReserveVector(
    _Out_ uuid_t* idOut)
{
    unsigned int index = atomic_fetch_add(&g_vectorCount, 1);

    CHECK(index < __TEST_VECTORS);
    memset(&g_vectors[index], 0, sizeof(g_vectors[index]));
    *idOut = index + 1;
    return OS_EOK;
}

oserr_t
InterruptReserve(
    _InOut_ InterruptDescriptor_t* descriptor,
    _In_    unsigned int           flags,
    _Out_   uuid_t*                idOut)
{
    (void)descriptor;
    (void)flags;
    return __ReserveVector(idOut);
}

oserr_t
InterruptReserveMessageController(
    _In_  struct SystemInterruptController* controller,
    _In_  uint32_t                          ordinal,
    _In_  unsigned int                      flags,
    _Out_ uuid_t*                           idOut,
    _Out_ InterruptMessage_t*               messageOut)
{
    (void)controller;
    (void)flags;
    *messageOut = (InterruptMessage_t) { .Address = 0xFEE00000, .Data = ordinal };
    return __ReserveVector(idOut);
}

oserr_t
InterruptAttachGroupFlag(
    _In_     uuid_t        id,
    _In_Opt_ _Atomic(int)* groupEnabled)
{
    (void)id;
    (void)groupEnabled;
    return OS_EOK;
}

oserr_t
InterruptBind(
    _In_     uuid_t                      id,
    _In_     InterruptResourceTable_t*   resources,
    _In_Opt_ struct InterruptBusHandler* busHandler)
{
    (void)resources;
    (void)busHandler;
    __GetVector(id)->Bound = 1;
    return OS_EOK;
}

oserr_t
InterruptUnbind(
    _In_ uuid_t id)
{
    struct __Vector* vector = __GetVector(id);

    __PassPoint(__PointUnbind);
    if (atomic_load(&g_unbindFailures) != 0) {
        atomic_fetch_sub(&g_unbindFailures, 1);
        return OS_EUNKNOWN;
    }
    vector->Bound = 0;
    return OS_EOK;
}

oserr_t
InterruptSetEnabled(
    _In_ uuid_t id,
    _In_ int    enable)
{
    struct __Vector* vector = __GetVector(id);

    __PassPoint(__PointSetEnabled);
    vector->Enabled = (unsigned int)enable;
    return OS_EOK;
}

oserr_t
InterruptCheckBound(
    _In_ uuid_t id)
{
    return __GetVector(id)->Bound ? OS_EOK : OS_EINVALPARAMS;
}

oserr_t
InterruptCheckUnbound(
    _In_ uuid_t id)
{
    struct __Vector* vector = __GetVector(id);

    __PassPoint(__PointCheckUnbound);
    return vector->Bound ? OS_EBUSY : OS_EOK;
}

oserr_t
InterruptRelease(
    _In_ uuid_t id,
    _In_ int    retire)
{
    struct __Vector* vector = __GetVector(id);

    (void)retire;
    CHECK(!vector->Bound && !vector->Enabled);
    __PassPoint(__PointRelease);
    if (atomic_load(&g_releaseFailures) != 0) {
        atomic_fetch_sub(&g_releaseFailures, 1);
        return OS_EUNKNOWN;
    }
    vector->Released = 1;
    return OS_EOK;
}

oserr_t
InterruptReap(
    _In_ uuid_t id,
    _In_ int    retire)
{
    struct __Vector* vector = __GetVector(id);

    (void)retire;
    vector->Bound = 0;
    vector->Enabled = 0;
    vector->Released = 1;
    return OS_EOK;
}

oserr_t
InterruptDetachBusHandler(
    _In_  uuid_t id,
    _Out_ int*   detachedOut)
{
    __GetVector(id)->Detached++;
    *detachedOut = 1;
    return OS_EOK;
}

oserr_t
InterruptEndHold(
    _In_ uuid_t id)
{
    // The kernel logs a warning for this ID and returns OS_EINVALPARAMS.
    CHECK_TEXT(id != UUID_INVALID, "an acknowledge uses the ID of a vector that is gone");
    CHECK(t_spinlocksHeld == 0 && t_mutexesHeld == 0);
    atomic_fetch_add(&g_holdsEnded, 1);
    return OS_EOK;
}

oserr_t
InterruptMessageControllerLookup(
    _In_  uuid_t                        controllerId,
    _In_  int                           kernelHandlers,
    _Out_ SystemInterruptController_t** controllerOut)
{
    static int controller;

    (void)controllerId;
    (void)kernelHandlers;
    *controllerOut = (SystemInterruptController_t*)(void*)&controller;
    return OS_EOK;
}

uint32_t
InterruptMessageControllerCapacity(
    _In_ SystemInterruptController_t* controller)
{
    (void)controller;
    return __TEST_VECTORS;
}

InterruptMessageLateWrites_t
InterruptMessageControllerLateWrites(
    _In_ SystemInterruptController_t* controller)
{
    (void)controller;
    return InterruptMessageLateWritesDropped;
}

oserr_t
InterruptLineSourceValidate(
    _In_  uuid_t controllerId,
    _In_  int    line,
    _Out_ int*   systemLineOut)
{
    (void)controllerId;
    *systemLineOut = line;
    return OS_EOK;
}

oserr_t
InterruptBusHandlerAcquire(
    _In_  uuid_t                       handle,
    _Out_ struct InterruptBusHandler** handlerOut)
{
    static int handler;

    (void)handle;
    atomic_fetch_add(&g_busReferences, 1);
    *handlerOut = (struct InterruptBusHandler*)(void*)&handler;
    return OS_EOK;
}

void
InterruptBusHandlerPut(
    _In_Opt_ struct InterruptBusHandler* handler)
{
    if (handler != NULL) {
        CHECK(atomic_fetch_sub(&g_busReferences, 1) > 0);
    }
}

void
InterruptBusHandlerReleaseProcess(
    _In_  uuid_t        process,
    _Out_ unsigned int* releasedOut,
    _Out_ unsigned int* failedOut)
{
    (void)process;
    CHECK(t_mutexesHeld == 0);
    *releasedOut = 0;
    *failedOut = 0;
}

// The calls that the workers make.
static oserr_t
__Enable(
    _In_ uuid_t handle)
{
    return InterruptGroupSetEnabled(InterruptGroupCallerProcess, handle, 1);
}

static oserr_t
__Disable(
    _In_ uuid_t handle)
{
    return InterruptGroupDisable(InterruptGroupCallerProcess, handle);
}

static oserr_t
__Release(
    _In_ uuid_t handle)
{
    return InterruptGroupRelease(InterruptGroupCallerProcess, handle);
}

static oserr_t
__Bind(
    _In_ uuid_t handle)
{
    InterruptResourceTable_t resources = { 0 };

    return InterruptGroupBind(InterruptGroupCallerProcess, handle, 0, &resources);
}

static oserr_t
__GetMessage(
    _In_ uuid_t handle)
{
    InterruptMessage_t message;

    return InterruptGroupGetMessage(InterruptGroupCallerProcess, handle, 0, &message);
}

// The bus calls of process 2 for a group of process 4.
static oserr_t
__BusAttach(
    _In_ uuid_t handle)
{
    InterruptBusVector_t        vector = { .Completion = 1 };
    InterruptBusAttachRequest_t request = {
        .Allocation = handle, .Principal = 4, .Device = __TEST_DEVICE, .ControllerID = 1, .Count = 1, .Vectors = &vector
    };

    return InterruptGroupBusAttach(&request);
}

static oserr_t
__BusClose(
    _In_ uuid_t handle)
{
    return InterruptGroupBusClose(handle, 4, __TEST_DEVICE);
}

// The cleanup after a process ended. The handle is the process.
static oserr_t
__EndProcess(
    _In_ uuid_t process)
{
    InterruptReleaseProcess(process);
    return OS_EOK;
}

static void*
__RunWorker(
    _In_ void* context)
{
    struct __Worker* worker = context;

    t_worker = worker;
    t_process = worker->Process;
    worker->Status = worker->Call(worker->Handle);
    CHECK_TEXT(t_mutexesHeld == 0, "a call returns with the mutex of its group locked");
    CHECK(t_spinlocksHeld == 0);
    CHECK_TEXT(worker->Point != __PointWaiting || t_worker == NULL,
        "a call does not wait for a group that another thread holds");
    return NULL;
}

static void
__StartWorker(
    _Out_ struct __Worker* worker,
    _In_  uuid_t           process,
    _In_  oserr_t        (*call)(uuid_t handle),
    _In_  uuid_t           handle,
    _In_  enum __Point     point)
{
    memset(worker, 0, sizeof(*worker));
    worker->Process = process;
    worker->Call = call;
    worker->Handle = handle;
    worker->Point = point;
    __InitializeSignal(&worker->Arrived);
    __InitializeSignal(&worker->Open);
    CHECK(pthread_create(&worker->Thread, NULL, __RunWorker, worker) == 0);
}

// Starts a worker and returns when it has stopped at its point.
static void
__StartHolder(
    _Out_ struct __Worker* worker,
    _In_  uuid_t           process,
    _In_  oserr_t        (*call)(uuid_t handle),
    _In_  uuid_t           handle,
    _In_  enum __Point     point)
{
    __StartWorker(worker, process, call, handle, point);
    __WaitFor(&worker->Arrived);
}

static void
__LetGo(
    _In_ struct __Worker* worker)
{
    __Raise(&worker->Open);
}

// Starts a worker and returns when it waits for a mutex. The worker goes on by
// itself when it gets the mutex.
static void
__StartWaiter(
    _Out_ struct __Worker* worker,
    _In_  uuid_t           process,
    _In_  oserr_t        (*call)(uuid_t handle),
    _In_  uuid_t           handle)
{
    __StartHolder(worker, process, call, handle, __PointWaiting);
    __LetGo(worker);
    __WaitFor(&g_waiting);
}

static oserr_t
__Join(
    _In_ struct __Worker* worker)
{
    CHECK(pthread_join(worker->Thread, NULL) == 0);
    return worker->Status;
}

// Makes a group with one message vector for the process and binds it.
static uuid_t
__CreateGroup(
    _In_ uuid_t process)
{
    const InterruptGroupRequest_t request = {
        .ControllerID = 1, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceMessage
    };
    InterruptGroupResult_t        result;

    t_process = process;
    CHECK(InterruptGroupCreate(&request, 0, &result) == OS_EOK);
    CHECK(__Bind(result.Handle) == OS_EOK);
    return result.Handle;
}

// Makes a group of process 4 that is attached to process 2 as its bus.
static uuid_t
__CreateAttachedGroup(void)
{
    uuid_t handle = __CreateGroup(4);

    CHECK(InterruptGroupDisable(InterruptGroupCallerProcess, handle) == OS_EOK);
    t_process = 2;
    CHECK(__BusAttach(handle) == OS_EOK);
    return handle;
}

static struct __InterruptGroup*
__GetGroup(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group;

    SpinlockAcquireIrq(&g_groupLock);
    group = __FindGroup(handle);
    SpinlockReleaseIrq(&g_groupLock);
    return group;
}

static uint32_t
__GetUsers(
    _In_ uuid_t handle)
{
    struct __InterruptGroup* group;
    uint32_t                 users;

    SpinlockAcquireIrq(&g_groupLock);
    group = __FindGroup(handle);
    CHECK(group != NULL);
    users = group->Users;
    SpinlockReleaseIrq(&g_groupLock);
    return users;
}

// A second operation waits for the first one and then succeeds.
static void
__TestWait(void)
{
    struct __Worker first;
    struct __Worker second;
    struct __Worker third;
    uuid_t          handle = __CreateGroup(2);

    __StartHolder(&first, 2, __Enable, handle, __PointSetEnabled);
    __StartWaiter(&second, 2, __GetMessage, handle);
    __StartWaiter(&third, 2, __Disable, handle);
    CHECK(__GetUsers(handle) == 3);
    __LetGo(&first);
    CHECK(__Join(&first) == OS_EOK);
    CHECK(__Join(&second) == OS_EOK);
    CHECK(__Join(&third) == OS_EOK);
    CHECK(__GetUsers(handle) == 0 && !atomic_load(&__GetGroup(handle)->Enabled));
    CHECK(!g_vectors[0].Bound && !g_vectors[0].Enabled);
    CHECK(__Release(handle) == OS_EOK);
}

// The group is released while a thread waits for it. The release returns and
// leaves the group allocated, and the waiting thread frees it.
static void
__TestReleased(void)
{
    struct __Worker holder;
    struct __Worker waiter;
    uuid_t          handle = __CreateGroup(2);

    __StartHolder(&holder, 2, __Release, handle, __PointRelease);
    __StartHolder(&waiter, 2, __GetMessage, handle, __PointWaiting);
    __LetGo(&holder);
    CHECK(__Join(&holder) == OS_EOK);
    CHECK(atomic_load(&g_liveGroups) == 1 && __GetGroup(handle) == NULL);
    CHECK(__GetMessage(handle) == OS_ENOENT);
    __LetGo(&waiter);
    CHECK_TEXT(__Join(&waiter) == OS_ENOENT, "a thread that waited for a released group does not get OS_ENOENT");
    CHECK_TEXT(atomic_load(&g_liveGroups) == 0, "the last thread does not free a released group");
}

// The thread that releases the group is still inside MutexUnlock when the waiting
// thread is done. The mutex must stay allocated until it returns.
static void
__TestUnlock(void)
{
    struct __Worker holder;
    struct __Worker releaser;
    struct __Worker waiter;
    uuid_t          handle = __CreateGroup(2);

    // The first thread holds the mutex until both others wait for it.
    __StartHolder(&holder, 2, __GetMessage, handle, __PointLocked);
    __StartWorker(&releaser, 2, __Release, handle, __PointUnlocked);
    __WaitFor(&g_waiting);
    __StartHolder(&waiter, 2, __GetMessage, handle, __PointWaiting);
    __LetGo(&holder);
    CHECK(__Join(&holder) == OS_EOK);

    __WaitFor(&releaser.Arrived);
    __LetGo(&waiter);
    CHECK(__Join(&waiter) == OS_ENOENT);
    CHECK_TEXT(atomic_load(&g_liveGroups) == 1, "a group is freed while a thread is still in MutexUnlock");
    __LetGo(&releaser);
    CHECK(__Join(&releaser) == OS_EOK && atomic_load(&g_liveGroups) == 0);
}

// Several threads wait for a group that is released.
static void
__TestWaiters(void)
{
    struct __Worker holder;
    struct __Worker waiters[4];
    uuid_t          handle = __CreateGroup(2);

    __StartHolder(&holder, 2, __Release, handle, __PointRelease);
    __StartWaiter(&waiters[0], 2, __GetMessage, handle);
    __StartWaiter(&waiters[1], 2, __Disable, handle);
    __StartWaiter(&waiters[2], 2, __Release, handle);
    __StartWaiter(&waiters[3], 2, __Enable, handle);
    CHECK(__GetUsers(handle) == 5);
    __LetGo(&holder);
    CHECK(__Join(&holder) == OS_EOK);
    for (int i = 0; i < 4; i++) {
        CHECK(__Join(&waiters[i]) == OS_ENOENT);
    }
    CHECK(atomic_load(&g_liveGroups) == 0 && g_vectors[0].Released == 1);
}

// A release that fails lets the next thread in, and the group stays in the list.
static void
__TestReleaseFails(void)
{
    struct __Worker first;
    struct __Worker second;
    struct __Worker third;
    uuid_t          handle = __CreateGroup(2);

    atomic_store(&g_unbindFailures, 1);
    __StartHolder(&first, 2, __Release, handle, __PointUnbind);
    __StartHolder(&second, 2, __Release, handle, __PointWaiting);
    __LetGo(&first);
    CHECK(__Join(&first) == OS_EUNKNOWN && __GetGroup(handle) != NULL);

    atomic_store(&g_releaseFailures, 1);
    __LetGo(&second);
    CHECK(__Join(&second) == OS_EUNKNOWN && __GetUsers(handle) == 0);

    __StartWorker(&third, 2, __Release, handle, __PointNone);
    CHECK(__Join(&third) == OS_EOK && atomic_load(&g_liveGroups) == 0);
}

// Process 2 ends while other threads still work on its groups, and on groups of
// process 4 that it is the bus of. The cleanup visits the groups by handle and
// waits for each operation in turn.
static void
__TestProcessEnd(void)
{
    struct __Worker disable;
    struct __Worker release;
    struct __Worker owner;
    struct __Worker close;
    struct __Worker cleanup;
    uuid_t          disabled = __CreateGroup(2);
    uuid_t          released = __CreateGroup(2);
    uuid_t          idle = __CreateGroup(2);
    uuid_t          attached = __CreateAttachedGroup();
    uuid_t          closed = __CreateAttachedGroup();

    __StartHolder(&disable, 2, __Disable, disabled, __PointSetEnabled);
    __StartHolder(&release, 2, __Release, released, __PointRelease);
    __StartHolder(&owner, 4, __Disable, attached, __PointSetEnabled);
    __StartHolder(&close, 2, __BusClose, closed, __PointCheckUnbound);
    __StartWaiter(&cleanup, UUID_INVALID, __EndProcess, 2);

    // The group is cleaned up after the operation that was running on it.
    __LetGo(&disable);
    CHECK(__Join(&disable) == OS_EOK);

    // The next group is released by the other thread, and the walk goes on.
    __WaitFor(&g_waiting);
    CHECK(__GetGroup(disabled) == NULL && __GetGroup(idle) != NULL);
    __LetGo(&release);
    CHECK(__Join(&release) == OS_EOK);

    __WaitFor(&g_waiting);
    CHECK_TEXT(__GetGroup(idle) == NULL, "the cleanup ends at a group that another thread released");
    CHECK(__GetGroup(released) == NULL);
    CHECK(atomic_load(&g_busReferences) == 2);
    __LetGo(&owner);
    CHECK(__Join(&owner) == OS_EOK);

    __WaitFor(&g_waiting);
    CHECK(atomic_load(&g_busReferences) == 1);
    __LetGo(&close);
    CHECK(__Join(&close) == OS_EOK);
    CHECK(__Join(&cleanup) == OS_EOK);

    // Every group of the process is gone. The others are closed, and each lost
    // its callback once.
    CHECK_TEXT(atomic_load(&g_liveGroups) == 2, "the cleanup leaves a group of the ended process");
    CHECK(atomic_load(&g_busReferences) == 0);
    CHECK(g_vectors[3].Detached == 1);
    CHECK_TEXT(g_vectors[4].Detached == 0, "the cleanup works on a group that its bus has closed");
    CHECK(__GetGroup(attached)->Bus.State == __InterruptBusAttachmentClosed);
    CHECK(__GetGroup(closed)->Bus.State == __InterruptBusAttachmentClosed);
    CHECK(__GetUsers(attached) == 0 && __GetUsers(closed) == 0);
    t_process = 4;
    CHECK(__Release(attached) == OS_EOK && __Release(closed) == OS_EOK);
}

// A group is released while only the cleanup waits for it. The cleanup found the
// group without a handle, and it must be counted like every other thread.
static void
__TestProcessEndReleased(void)
{
    struct __Worker release;
    struct __Worker cleanup;
    uuid_t          handle = __CreateGroup(2);

    __StartHolder(&release, 2, __Release, handle, __PointRelease);
    __StartHolder(&cleanup, UUID_INVALID, __EndProcess, 2, __PointWaiting);
    CHECK(__GetUsers(handle) == 2);
    __LetGo(&release);
    CHECK(__Join(&release) == OS_EOK && atomic_load(&g_liveGroups) == 1);
    __LetGo(&cleanup);
    CHECK(__Join(&cleanup) == OS_EOK && atomic_load(&g_liveGroups) == 0);
}

// Makes a one-shot group with one line for process 2, and binds and enables it.
static uuid_t
__CreateOneShotGroup(void)
{
    const InterruptGroupRequest_t request = {
        .Flags = INTERRUPT_ONESHOT, .Minimum = 1, .Optimal = 1, .Kind = InterruptSourceLine
    };
    InterruptGroupResult_t        result;

    t_process = 2;
    CHECK(InterruptGroupCreate(&request, 0, &result) == OS_EOK);
    CHECK(__Bind(result.Handle) == OS_EOK && __Enable(result.Handle) == OS_EOK);
    CHECK(atomic_load(&g_holdsEnded) == 0);
    return result.Handle;
}

// The acknowledge of an enabled one-shot group returns while another thread holds
// the mutex of the group.
static void
__TestAcknowledge(void)
{
    struct __Worker holder;
    uuid_t          handle = __CreateOneShotGroup();

    __StartHolder(&holder, 2, __GetMessage, handle, __PointLocked);
    t_mustNotWait = 1;
    CHECK(__Enable(handle) == OS_EOK && atomic_load(&g_holdsEnded) == 1);
    t_process = 3;
    CHECK(__Enable(handle) == OS_EPERMISSIONS && atomic_load(&g_holdsEnded) == 1);
    t_mustNotWait = 0;
    CHECK(__GetUsers(handle) == 1);
    __LetGo(&holder);
    CHECK(__Join(&holder) == OS_ENOTSUPPORTED);
    t_process = 2;
    CHECK(__Release(handle) == OS_EOK);
}

// The group is released while an acknowledge is between its read of the Enabled flag
// and its read of the vector ID. The acknowledge holds g_groupLock there, so the ID
// must stay until it is done.
static void
__TestAcknowledgeOrder(void)
{
    struct __Worker releaser;
    struct __Worker acknowledger;
    uuid_t          handle = __CreateOneShotGroup();

    // The release has the mutex, and its next use of g_groupLock is for the vector.
    __StartHolder(&releaser, 2, __Release, handle, __PointListingRead);
    __StartHolder(&acknowledger, 2, __Enable, handle, __PointEnabledRead);
    __LetGo(&releaser);
    __WaitFor(&g_spinning);
    __LetGo(&acknowledger);
    CHECK_TEXT(__Join(&acknowledger) == OS_EOK && atomic_load(&g_holdsEnded) == 1,
        "a vector loses its ID while an acknowledge holds g_groupLock");
    CHECK(__Join(&releaser) == OS_EOK && atomic_load(&g_liveGroups) == 0);
}

// Acknowledges until the group is gone.
static oserr_t
__AcknowledgeUntilGone(
    _In_ uuid_t handle)
{
    oserr_t status;

    do {
        status = __Enable(handle);
        CHECK_TEXT(status == OS_EOK || status == OS_ENOENT, "an acknowledge during a release gets another answer");
    } while (status == OS_EOK);
    return status;
}

// One thread acknowledges in a loop while another releases the group. The main thread
// looks at the count with a relaxed read. It then gives TSan no order between the
// acknowledges and the release, so only the locks of the kernel can.
static void
__TestAcknowledgeRelease(void)
{
    struct __Worker releaser;
    struct __Worker acknowledger;
    uuid_t          handle;

    for (int round = 0; round < 50; round++) {
        atomic_store(&g_holdsEnded, 0);
        handle = __CreateOneShotGroup();
        __StartHolder(&releaser, 2, __Release, handle, __PointListingRead);
        __StartWorker(&acknowledger, 2, __AcknowledgeUntilGone, handle, __PointNone);
        while (atomic_load_explicit(&g_holdsEnded, memory_order_relaxed) == 0) {
            CHECK(sched_yield() == 0);
        }
        __LetGo(&releaser);
        CHECK(__Join(&releaser) == OS_EOK && __Join(&acknowledger) == OS_ENOENT);
        CHECK(atomic_load(&g_liveGroups) == 0);
    }
}

// An acknowledge that finds no vector is an ordinary enable. After a release that
// failed half way it is refused until the cleanup is done. The kernel never leaves a
// group enabled without its vector, so the test sets that state itself.
static void
__TestAcknowledgeGone(void)
{
    struct __InterruptGroup* group;
    uuid_t                   handle = __CreateOneShotGroup();
    uuid_t                   id;

    group = __GetGroup(handle);
    SpinlockAcquireIrq(&g_groupLock);
    id = group->Vectors[0].Id;
    group->Vectors[0].Id = UUID_INVALID;
    SpinlockReleaseIrq(&g_groupLock);
    CHECK(__Enable(handle) == OS_EOK && atomic_load(&g_holdsEnded) == 0);
    SpinlockAcquireIrq(&g_groupLock);
    group->Vectors[0].Id = id;
    SpinlockReleaseIrq(&g_groupLock);

    atomic_store(&g_releaseFailures, 1);
    CHECK(__Release(handle) == OS_EUNKNOWN);
    CHECK(__Enable(handle) == OS_EBUSY && atomic_load(&g_holdsEnded) == 0);
    CHECK(__Release(handle) == OS_EOK && __Enable(handle) == OS_ENOENT);
}

// A process that may not use the group, and an interrupt handler, are refused at
// once while another thread holds the group.
static void
__TestRefused(void)
{
    oserr_t       (*calls[])(uuid_t) = { __Bind, __GetMessage, __Enable, __Disable, __Release };
    struct __Worker holder;
    uuid_t          handle = __CreateGroup(2);

    __StartHolder(&holder, 2, __GetMessage, handle, __PointLocked);
    t_mustNotWait = 1;
    for (unsigned int i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        t_process = 3;
        CHECK(calls[i](handle) == OS_EPERMISSIONS);
        t_process = 2;
        t_interruptActive = 1;
        CHECK(calls[i](handle) == OS_EINVALPARAMS);
        t_interruptActive = 0;
    }
    t_mustNotWait = 0;
    CHECK(__GetUsers(handle) == 1);
    __LetGo(&holder);
    CHECK(__Join(&holder) == OS_EOK);
    CHECK(__Release(handle) == OS_EOK);
}

// Many rounds without a fixed order, mainly for TSan: three threads change one
// group, while a fourth releases it or the process ends.
static oserr_t
__ChangeGroup(
    _In_ uuid_t handle)
{
    oserr_t status = OS_EOK;

    for (int i = 0; i < 4 && status != OS_ENOENT; i++) {
        (void)__Bind(handle);
        (void)__Enable(handle);
        (void)__GetMessage(handle);
        status = __Disable(handle);
        CHECK(status == OS_EOK || status == OS_ENOENT);
    }
    return status;
}

static void
__TestRounds(void)
{
    struct __Worker workers[4];
    uuid_t          handle;

    for (int round = 0; round < 200; round++) {
        handle = __CreateGroup(2);
        for (int i = 0; i < 3; i++) {
            __StartWorker(&workers[i], 2, __ChangeGroup, handle, __PointNone);
        }
        if (round % 2 == 0) {
            __StartWorker(&workers[3], 2, __Release, handle, __PointNone);
        } else {
            __StartWorker(&workers[3], UUID_INVALID, __EndProcess, 2, __PointNone);
        }
        for (int i = 0; i < 3; i++) {
            CHECK(__Join(&workers[i]) == OS_EOK || workers[i].Status == OS_ENOENT);
        }
        CHECK(__Join(&workers[3]) == OS_EOK);
        CHECK(atomic_load(&g_liveGroups) == 0);
    }
}

static const struct {
    const char* Name;
    void      (*Run)(void);
} g_cases[] = {
    { "wait",                 __TestWait },
    { "released",             __TestReleased },
    { "unlock",               __TestUnlock },
    { "waiters",              __TestWaiters },
    { "release-fails",        __TestReleaseFails },
    { "process-end",          __TestProcessEnd },
    { "process-end-released", __TestProcessEndReleased },
    { "acknowledge",          __TestAcknowledge },
    { "acknowledge-order",    __TestAcknowledgeOrder },
    { "acknowledge-release",  __TestAcknowledgeRelease },
    { "acknowledge-gone",     __TestAcknowledgeGone },
    { "refused",              __TestRefused },
    { "rounds",               __TestRounds }
};

// Runs the named case, or lists the cases.
int
main(int argc, char** argv)
{
    for (unsigned int i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            __InitializeSignal(&g_waiting);
            __InitializeSignal(&g_spinning);
            g_cases[i].Run();
            CHECK(g_groups == NULL && atomic_load(&g_liveGroups) == 0);
            CHECK(t_mutexesHeld == 0 && t_spinlocksHeld == 0);
            return 0;
        }
    }
    return argc < 2 ? 0 : 2;
}
