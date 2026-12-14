/* Check SemaphoreWait (kernel/sync/semaphore.c) against a scripted FutexWait.
 * A wait that times out must return OS_ETIMEOUT and leave the semaphore as it
 * was. A wake, a changed value and a wait without a scheduler read the value
 * again. */
#ifndef SEMAPHORE_SOURCE
#define SEMAPHORE_SOURCE "../kernel/sync/semaphore.c"
#endif
#include SEMAPHORE_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// What each FutexWait call does: the value it stores in the semaphore before
// it returns, and the result it returns.
struct FutexStep {
    int     Value;
    oserr_t Result;
};

static Semaphore_t       g_semaphore;
static struct FutexStep  g_steps[8];
static int               g_stepCount;
static int               g_waits;
static OSTimestamp_t*    g_lastDeadline;

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }
void DebugPanic(int scope, Context_t* context, const char* message, ...) { abort(); }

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
    CHECK(asyncContext == NULL && futex == &g_semaphore.Value && flags == 0);
    CHECK(futex2 == NULL && count == 0 && operation == 0);
    CHECK(expectedValue == atomic_load(futex));
    CHECK(g_waits < g_stepCount);
    g_lastDeadline = deadline;
    atomic_store(futex, g_steps[g_waits].Value);
    return g_steps[g_waits++].Result;
}

oserr_t
FutexWake(
    _In_ _Atomic(int)* futex,
    _In_ int           count,
    _In_ int           flags)
{
    (void)futex;
    (void)count;
    (void)flags;
    return OS_EOK;
}

static void
__Reset(
    _In_ int value)
{
    SemaphoreConstruct(&g_semaphore, value, 4);
    memset(g_steps, 0, sizeof(g_steps));
    g_stepCount = 0;
    g_waits = 0;
    g_lastDeadline = NULL;
}

static void
__Step(
    _In_ int     value,
    _In_ oserr_t result)
{
    g_steps[g_stepCount].Value = value;
    g_steps[g_stepCount].Result = result;
    g_stepCount++;
}

int
main(void)
{
    OSTimestamp_t deadline = { .Seconds = 12, .Nanoseconds = 0 };

    // A free unit is taken without a wait.
    __Reset(2);
    CHECK(SemaphoreWait(&g_semaphore, NULL) == OS_EOK);
    CHECK(atomic_load(&g_semaphore.Value) == 1 && g_waits == 0);

    // The deadline passes before a unit is free: no unit is taken, and the
    // deadline reaches FutexWait as given.
    __Reset(0);
    __Step(0, OS_ETIMEOUT);
    CHECK(SemaphoreWait(&g_semaphore, &deadline) == OS_ETIMEOUT);
    CHECK(atomic_load(&g_semaphore.Value) == 0 && g_waits == 1 && g_lastDeadline == &deadline);

    // A wake without a free unit, a changed value and a wait before the
    // scheduler runs all read the value again. The unit is then taken.
    __Reset(0);
    __Step(0, OS_EOK);
    __Step(0, OS_EINTERRUPTED);
    __Step(0, OS_ENOTSUPPORTED);
    __Step(1, OS_EOK);
    CHECK(SemaphoreWait(&g_semaphore, &deadline) == OS_EOK);
    CHECK(atomic_load(&g_semaphore.Value) == 0 && g_waits == 4);

    // The value changed to a free unit before the thread could sleep.
    __Reset(0);
    __Step(1, OS_EINTERRUPTED);
    CHECK(SemaphoreWait(&g_semaphore, NULL) == OS_EOK);
    CHECK(atomic_load(&g_semaphore.Value) == 0 && g_waits == 1);

    puts("SemaphoreWait: free units, timeouts without a unit, wakes and changed values passed");
    return 0;
}
