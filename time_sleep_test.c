/* Check the Sleep and Time system calls (ScTimeSleep and ScSystemTime in
 * kernel/api/time.c) with fake clocks and a scripted SchedulerSleep.
 * Sleep takes an absolute deadline on the monotonic clock. It copies the
 * deadline from user memory once, and on an early wake it reports the time
 * left until the deadline, or zero once the deadline has passed. */
#ifndef TIME_SOURCE
#define TIME_SOURCE "../kernel/api/time.c"
#endif
#include TIME_SOURCE
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

// The monotonic clock, and the wall clock 8.5e8 seconds ahead of it, as on
// AMD64 after the RTC sync.
static OSTimestamp_t        g_monotonic;
static const OSTimestamp_t* g_sleptDeadline;
static OSTimestamp_t        g_sleptValue;
static OSTimestamp_t        g_monotonicAfterSleep;
static oserr_t              g_sleepResult;
static int                  g_sleeps;
static oserr_t              g_copyFromResult;
static oserr_t              g_copyToResult;
static int                  g_copiesTo;

void LogAppendMessage(enum OSSysLogLevel level, const char* format, ...) { (void)level; (void)format; }
void DebugPanic(int scope, Context_t* context, const char* message, ...) { abort(); }
uuid_t ArchGetProcessorCoreId(void) { return 0; }
Thread_t* ThreadCurrentForCore(uuid_t coreId) { return NULL; }
UInteger64_t* ThreadStartTime(Thread_t* thread) { abort(); }
void SystemTimerGetClockTick(UInteger64_t* tick) { tick->QuadPart = 0; }
void SystemTimerGetClockFrequency(UInteger64_t* frequency) { frequency->QuadPart = 1; }
oserr_t SystemTimerGetPerformanceFrequency(UInteger64_t* frequency) { return OS_ENOTSUPPORTED; }
oserr_t SystemTimerGetPerformanceTick(UInteger64_t* tick) { return OS_ENOTSUPPORTED; }
void SystemTimerGetTimestamp(tick_t* timestamp) { *timestamp = 0; }

void
SystemTimerGetMonotonicTime(
    _Out_ OSTimestamp_t* time)
{
    *time = g_monotonic;
}

void
SystemTimerGetWallClockTime(
    _Out_ OSTimestamp_t* time)
{
    *time = g_monotonic;
    time->Seconds += 850000000LL;
}

oserr_t
SchedulerSleep(
    _In_ OSTimestamp_t* deadline)
{
    g_sleeps++;
    g_sleptDeadline = deadline;
    g_sleptValue = *deadline;
    g_monotonic = g_monotonicAfterSleep;
    return g_sleepResult;
}

oserr_t
MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    if (g_copyFromResult == OS_EOK) {
        memcpy(kernelBuffer, userBuffer, length);
    }
    return g_copyFromResult;
}

oserr_t
MemorySpaceCopyToUser(
    _Out_ void*       userBuffer,
    _In_  const void* kernelBuffer,
    _In_  size_t      length)
{
    g_copiesTo++;
    if (g_copyToResult == OS_EOK) {
        memcpy(userBuffer, kernelBuffer, length);
    }
    return g_copyToResult;
}

static void
__Reset(void)
{
    g_monotonic = (OSTimestamp_t) { .Seconds = 10, .Nanoseconds = 0 };
    g_monotonicAfterSleep = g_monotonic;
    g_sleptDeadline = NULL;
    g_sleepResult = OS_EOK;
    g_sleeps = 0;
    g_copyFromResult = OS_EOK;
    g_copyToResult = OS_EOK;
    g_copiesTo = 0;
}

int
main(void)
{
    OSTimestamp_t deadline = { .Seconds = 12, .Nanoseconds = 500000000 };
    OSTimestamp_t remaining;
    OSTimestamp_t time;

    // A missing deadline and a deadline that cannot be read never sleep.
    __Reset();
    CHECK(ScTimeSleep(NULL, NULL) == OS_EINVALPARAMS && g_sleeps == 0);
    g_copyFromResult = OS_EINVALPARAMS;
    CHECK(ScTimeSleep(&deadline, &remaining) == OS_EINVALPARAMS && g_sleeps == 0);

    // A full sleep sleeps on a kernel copy of the deadline and reports nothing.
    __Reset();
    remaining = (OSTimestamp_t) { .Seconds = -7, .Nanoseconds = 0 };
    g_monotonicAfterSleep = deadline;
    CHECK(ScTimeSleep(&deadline, &remaining) == OS_EOK);
    CHECK(g_sleptDeadline != &deadline);
    CHECK(g_sleptValue.Seconds == 12 && g_sleptValue.Nanoseconds == 500000000);
    CHECK(remaining.Seconds == -7 && g_copiesTo == 0);

    // Woken 1.75 s before the deadline: 1.75 s are left.
    __Reset();
    g_sleepResult = OS_EINTERRUPTED;
    g_monotonicAfterSleep = (OSTimestamp_t) { .Seconds = 10, .Nanoseconds = 750000000 };
    CHECK(ScTimeSleep(&deadline, &remaining) == OS_EINTERRUPTED);
    CHECK(remaining.Seconds == 1 && remaining.Nanoseconds == 750000000);

    // Woken after the deadline had passed: nothing is left.
    __Reset();
    g_sleepResult = OS_EINTERRUPTED;
    g_monotonicAfterSleep = (OSTimestamp_t) { .Seconds = 13, .Nanoseconds = 0 };
    CHECK(ScTimeSleep(&deadline, &remaining) == OS_EINTERRUPTED);
    CHECK(remaining.Seconds == 0 && remaining.Nanoseconds == 0);

    // No remaining output, and a remaining output that cannot be written.
    __Reset();
    g_sleepResult = OS_EINTERRUPTED;
    CHECK(ScTimeSleep(&deadline, NULL) == OS_EINTERRUPTED && g_copiesTo == 0);
    g_copyToResult = OS_EINVALPARAMS;
    CHECK(ScTimeSleep(&deadline, &remaining) == OS_EINVALPARAMS && g_copiesTo == 1);

    // The monotonic source of the Time call is the clock of the deadlines.
    __Reset();
    CHECK(ScSystemTime(OSTimeSource_MONOTONIC, &time) == OS_EOK);
    CHECK(time.Seconds == 10 && time.Nanoseconds == 0);
    CHECK(ScSystemTime(OSTimeSource_UTC, &time) == OS_EOK);
    CHECK(time.Seconds == 850000010LL);

    puts("Sleep and Time system calls: monotonic deadlines, deadline copies and remaining time passed");
    return 0;
}
