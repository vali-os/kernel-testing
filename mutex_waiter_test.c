/* Exercise mutex waiters that lose the lock after being woken, and an unlock that
 * runs right before a waiter marks the mutex as pending. The spinlock of the mutex
 * must only be taken with interrupts off: a waiter spins on it with interrupts off,
 * and could then keep a preempted holder on the same core from running again. */
#include <stdatomic.h>

// The mutex sets its flags with atomic_fetch_or. The hook runs the owner in the gap
// between the failed try of a waiter and the flag.
static void __BeforeFlagIsSet(void);
#undef atomic_fetch_or
#define atomic_fetch_or(object, value) \
    (__BeforeFlagIsSet(), atomic_fetch_or_explicit(object, value, memory_order_seq_cst))

#ifndef MUTEX_SOURCE
#define MUTEX_SOURCE "../kernel/sync/mutex.c"
#endif
#include MUTEX_SOURCE
#include "../librt/libds/list.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "Mutex waiter check failed at line %d: %s\n", __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

static SystemMachine_t g_machine;
static Mutex_t         g_mutex;
static element_t       g_waiter;
static uuid_t          g_currentThread;
static int             g_blockCount;
static int             g_wakeCount;
static int             g_competingLocks;
static int             g_lockHeld;
static int             g_lockCount;
static int             g_disableCount;
static int             g_timeouts;
static OSTimestamp_t*  g_deadline;
static int             g_hookAfterBlocks;
static void          (*g_beforeFlag)(void);
static irqstate_t      g_interruptsEnabled;

// Runs the armed hook once, when the waiter has blocked g_hookAfterBlocks times.
static void
__BeforeFlagIsSet(void)
{
    void (*hook)(void) = g_beforeFlag;

    if (hook != NULL && g_blockCount == g_hookAfterBlocks) {
        g_beforeFlag = NULL;
        hook();
    }
}

uuid_t
ThreadCurrentHandle(void)
{
    return g_currentThread;
}

SystemMachine_t*
GetMachine(void)
{
    return &g_machine;
}

irqstate_t
ArchIrqStateDisable(void)
{
    irqstate_t previous = g_interruptsEnabled;

    g_interruptsEnabled = 0;
    g_disableCount++;
    return previous;
}

irqstate_t
ArchIrqStateRestore(
    _In_ irqstate_t state)
{
    irqstate_t previous = g_interruptsEnabled;

    g_interruptsEnabled = state;
    return previous;
}

void
SpinlockConstruct(
    _In_ Spinlock_t* lock)
{
    memset(lock, 0, sizeof(*lock));
}

void
SpinlockAcquire(
    _In_ Spinlock_t* lock)
{
    CHECK(lock == &g_mutex.Lock);
    if (g_interruptsEnabled) {
        fprintf(stderr, "The spinlock of the mutex is taken with interrupts on\n");
        exit(1);
    }
    CHECK(!g_lockHeld);
    g_lockHeld = 1;
    g_lockCount++;
}

void
SpinlockRelease(
    _In_ Spinlock_t* lock)
{
    CHECK(lock == &g_mutex.Lock);
    CHECK(g_lockHeld);
    g_lockHeld = 0;
}

void
SpinlockAcquireIrq(
    _In_ Spinlock_t* lock)
{
    CHECK(lock == &g_mutex.BlockQueue.lock);
    CHECK(atomic_load(&lock->Current) == 0);
    lock->IrqState = ArchIrqStateDisable();
    atomic_store(&lock->Current, 1);
}

void
SpinlockReleaseIrq(
    _In_ Spinlock_t* lock)
{
    CHECK(lock == &g_mutex.BlockQueue.lock);
    CHECK(atomic_load(&lock->Current) == 1);
    atomic_store(&lock->Current, 0);
    ArchIrqStateRestore(lock->IrqState);
}

oserr_t
SchedulerBlock(
    _In_ list_t*        queue,
    _In_ OSTimestamp_t* deadline)
{
    CHECK(queue == &g_mutex.BlockQueue);
    CHECK(deadline == g_deadline);
    CHECK(g_currentThread == 7);
    CHECK(g_lockHeld && !g_interruptsEnabled);
    if (atomic_load(&g_mutex.Owner) == UUID_INVALID) {
        fprintf(stderr, "A waiter sleeps on a free mutex: wait %d, %d wakes sent\n",
                g_blockCount + 1, g_wakeCount);
        exit(1);
    }
    CHECK(list_count(queue) == 0);
    CHECK(g_blockCount == g_wakeCount);
    list_append(queue, &g_waiter);
    g_blockCount++;
    return OS_EOK;
}

oserr_t
SchedulerQueueObject(
    _In_ SchedulerObject_t* object)
{
    CHECK((void*)object == &g_waiter);
    CHECK(g_lockHeld && !g_interruptsEnabled);
    CHECK(list_count(&g_mutex.BlockQueue) == 0);
    g_wakeCount++;
    return OS_EOK;
}

oserr_t
SchedulerGetTimeoutReason(void)
{
    if (g_timeouts > 0) {
        g_timeouts--;
        return OS_ETIMEOUT;
    }
    CHECK(g_wakeCount == g_blockCount);
    return OS_EOK;
}

void
ArchThreadYield(void)
{
    CHECK(g_currentThread == 7);
    CHECK(!g_lockHeld && g_interruptsEnabled);

    // The scheduler takes a waiter out of the queue when its deadline passes.
    if (g_timeouts > 0) {
        CHECK(list_remove(&g_mutex.BlockQueue, &g_waiter) == 0);
        return;
    }

    // Run the current holder until it wakes the blocked thread.
    g_currentThread = atomic_load(&g_mutex.Owner);
    CHECK(g_currentThread != UUID_INVALID && g_currentThread != 7);
    MutexUnlock(&g_mutex);
    CHECK(g_wakeCount == g_blockCount);
    CHECK(list_count(&g_mutex.BlockQueue) == 0);

    // A competing thread may take the lock before the waiter resumes.
    if (g_competingLocks > 0) {
        g_currentThread = 11;
        MutexLock(&g_mutex);
        CHECK(atomic_load(&g_mutex.Owner) == 11);
        g_competingLocks--;
    }
    g_currentThread = 7;
}

static void
__Prepare(
    _In_ int coreCount,
    _In_ int competingLocks)
{
    atomic_store(&g_machine.NumberOfActiveCores, coreCount);
    MutexConstruct(&g_mutex, MUTEX_FLAG_PLAIN);
    memset(&g_waiter, 0, sizeof(g_waiter));
    g_waiter.value = &g_waiter;
    g_blockCount = 0;
    g_wakeCount = 0;
    g_competingLocks = competingLocks;
    g_interruptsEnabled = 1;
    g_beforeFlag = NULL;
    g_timeouts = 0;
    g_deadline = NULL;
}

static void
__TestWaiter(
    _In_ int coreCount,
    _In_ int competingLocks)
{
    __Prepare(coreCount, competingLocks);

    g_currentThread = 9;
    MutexLock(&g_mutex);
    CHECK(atomic_load(&g_mutex.Owner) == 9);
    g_currentThread = 7;
    MutexLock(&g_mutex);

    CHECK(g_blockCount == competingLocks + 1);
    CHECK(g_wakeCount == g_blockCount);
    CHECK(atomic_load(&g_mutex.Owner) == 7);
    CHECK(g_mutex.ReferenceCount == 1);
    CHECK(list_count(&g_mutex.BlockQueue) == 0);
    CHECK(!g_lockHeld && g_interruptsEnabled);
    MutexUnlock(&g_mutex);
    CHECK(atomic_load(&g_mutex.Owner) == UUID_INVALID);
    CHECK(g_mutex.ReferenceCount == 0);
    printf("Mutex waiter: %d cores, %d competing locks passed\n", coreCount, competingLocks);
}

static bool
__IsPending(void)
{
    return (atomic_load(&g_mutex.Flags) & MUTEX_FLAG_PENDING) != 0;
}

// The owner unlocks and finds no flag, so it takes no spinlock and wakes nobody.
static void
__OwnerUnlocksUnseen(void)
{
    int lockCount = g_lockCount;

    CHECK(g_currentThread == 7 && !__IsPending());
    g_currentThread = atomic_load(&g_mutex.Owner);
    MutexUnlock(&g_mutex);
    CHECK(g_lockCount == lockCount);
    g_currentThread = 7;
}

// The first half of an unlock. Another waiter is queued, so the owner sees the flag
// and waits for the spinlock that thread 7 holds.
static void
__OwnerFreesMutex(void)
{
    CHECK(__IsPending() && g_lockHeld);
    atomic_store(&g_mutex.Owner, UUID_INVALID);
}

// The owner unlocks after the last failed try of thread 7 and before the flag is
// set. competingLocks says how often thread 7 was woken in vain before that.
static void
__TestUnlockBeforeFlag(
    _In_ int coreCount,
    _In_ int competingLocks)
{
    int lockCount;
    int disableCount;

    __Prepare(coreCount, competingLocks);
    g_hookAfterBlocks = competingLocks;
    g_beforeFlag = __OwnerUnlocksUnseen;

    g_currentThread = 9;
    MutexLock(&g_mutex);
    g_currentThread = 7;
    MutexLock(&g_mutex);

    CHECK(g_beforeFlag == NULL);
    CHECK(atomic_load(&g_mutex.Owner) == 7 && g_mutex.ReferenceCount == 1);
    CHECK(g_blockCount == competingLocks && g_wakeCount == competingLocks);
    CHECK(list_count(&g_mutex.BlockQueue) == 0);
    CHECK(!g_lockHeld && g_interruptsEnabled);

    // Nobody waits, so the unlock must not take the spinlock or touch the interrupts.
    CHECK(!__IsPending());
    lockCount = g_lockCount;
    disableCount = g_disableCount;
    MutexUnlock(&g_mutex);
    CHECK(g_disableCount == disableCount && g_interruptsEnabled);
    CHECK(g_lockCount == lockCount && atomic_load(&g_mutex.Owner) == UUID_INVALID);
    printf("Mutex waiter: %d cores, unlock before the flag of wait %d passed\n", coreCount, competingLocks + 1);
}

// Thread 7 takes the mutex on the try after the flag, while another thread waits.
// The flag must stay, as the unlock of thread 7 has to wake that thread.
static void
__TestOtherWaiter(void)
{
    __Prepare(1, 0);
    g_currentThread = 9;
    MutexLock(&g_mutex);
    atomic_store(&g_mutex.Flags, MUTEX_FLAG_PENDING);
    list_append(&g_mutex.BlockQueue, &g_waiter);
    g_hookAfterBlocks = 0;
    g_beforeFlag = __OwnerFreesMutex;

    g_currentThread = 7;
    MutexLock(&g_mutex);
    CHECK(atomic_load(&g_mutex.Owner) == 7 && g_blockCount == 0);
    CHECK(list_count(&g_mutex.BlockQueue) == 1 && g_wakeCount == 0);

    MutexUnlock(&g_mutex);
    CHECK(g_wakeCount == 1 && list_count(&g_mutex.BlockQueue) == 0);
    CHECK(!__IsPending() && !g_lockHeld);
    puts("Mutex waiter: the flag stays for another waiter passed");
}

// The unlock wakes a waiter and leaves the interrupts the way the caller had them.
static void
__TestUnlockInterrupts(
    _In_ irqstate_t state)
{
    __Prepare(1, 0);
    g_currentThread = 9;
    MutexLock(&g_mutex);
    atomic_store(&g_mutex.Flags, MUTEX_FLAG_PENDING);
    list_append(&g_mutex.BlockQueue, &g_waiter);

    g_interruptsEnabled = state;
    MutexUnlock(&g_mutex);
    CHECK(g_wakeCount == 1 && !g_lockHeld && !__IsPending());
    CHECK(g_interruptsEnabled == state);
    printf("Mutex waiter: unlock with interrupts %s passed\n", state ? "on" : "off");
}

// The timed lock, once with a wake-up and once with a deadline that passes.
static void
__TestTimedLock(
    _In_ int timeouts)
{
    OSTimestamp_t deadline = { .Seconds = 1 };

    __Prepare(1, 0);
    MutexConstruct(&g_mutex, MUTEX_FLAG_TIMED);
    g_deadline = &deadline;
    g_timeouts = timeouts;
    g_currentThread = 9;
    MutexLock(&g_mutex);
    g_currentThread = 7;
    CHECK(MutexLockTimed(&g_mutex, &deadline) == (timeouts ? OS_ETIMEOUT : OS_EOK));
    CHECK(atomic_load(&g_mutex.Owner) == (timeouts ? 9 : 7));
    CHECK(g_blockCount == 1 && list_count(&g_mutex.BlockQueue) == 0);
    CHECK(!g_lockHeld && g_interruptsEnabled);

    g_currentThread = atomic_load(&g_mutex.Owner);
    MutexUnlock(&g_mutex);
    CHECK(atomic_load(&g_mutex.Owner) == UUID_INVALID);
    CHECK(!g_lockHeld && g_interruptsEnabled);
    printf("Mutex waiter: timed lock with a %s passed\n", timeouts ? "timeout" : "wake-up");
}

// The destruct wakes a waiter and leaves the interrupts the way the caller had them.
static void
__TestDestruct(
    _In_ irqstate_t state)
{
    __Prepare(1, 0);
    list_append(&g_mutex.BlockQueue, &g_waiter);

    g_interruptsEnabled = state;
    MutexDestruct(&g_mutex);
    CHECK(g_wakeCount == 1 && list_count(&g_mutex.BlockQueue) == 0);
    CHECK(!g_lockHeld && g_interruptsEnabled == state);
    printf("Mutex waiter: destruct with interrupts %s passed\n", state ? "on" : "off");
}

int
main(
    _In_ int    argc,
    _In_ char** argv)
{
    // An argument runs one case alone, to see its result on its own.
    if (argc > 1) {
        if (strcmp(argv[1], "destruct") == 0) {
            __TestDestruct(1);
        } else if (strcmp(argv[1], "unlock") == 0) {
            __TestUnlockInterrupts(1);
        } else {
            __TestUnlockBeforeFlag(1, atoi(argv[1]));
        }
        return 0;
    }

    __TestWaiter(1, 0);
    __TestWaiter(4, 0);
    __TestWaiter(1, 1);
    __TestWaiter(4, 1);
    __TestWaiter(4, 8);
    __TestUnlockBeforeFlag(1, 0);
    __TestUnlockBeforeFlag(4, 0);
    __TestUnlockBeforeFlag(1, 1);
    __TestUnlockBeforeFlag(4, 3);
    __TestOtherWaiter();
    __TestUnlockInterrupts(1);
    __TestUnlockInterrupts(0);
    __TestTimedLock(0);
    __TestTimedLock(1);
    __TestDestruct(1);
    __TestDestruct(0);
    return 0;
}
