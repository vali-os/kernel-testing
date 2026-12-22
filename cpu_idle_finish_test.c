// Run the production idle step and interrupt entry of kernel/components/cpu.c
// against a model of one core, and check that a thread that ended is finished
// before the core sleeps.
//
// The model has an interrupt flag and one raised interrupt. Every call the
// production code makes into the model is a point where the interrupt can be
// raised. With interrupts on it is taken at that point, with interrupts off it
// waits until they are turned on. The test runs the idle step once for each
// point, so the interrupt also lands between the check and the halt.
#include <ddk/ddkdefs.h>

#ifndef CPU_SOURCE
#define CPU_SOURCE "../kernel/components/cpu.c"
#endif
#include CPU_SOURCE
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s (interrupt at point %u)\n", __LINE__, #condition, g_raiseAt); exit(1); \
} } while (0)

// No interrupt is raised by the sweep.
#define NO_POINT 0

// More points than one idle step passes. The test checks that this holds.
#define POINT_COUNT 40

static SystemCpuCore_t g_core;
static Context_t       g_context;

// The modeled interrupt flag and the active mark of the core.
static int g_interruptsOn;
static int g_interruptActive;

// An interrupt that ends the thread g_endingThread, and one that a wake inside
// the finish sent to its own core.
static int    g_threadInterrupt;
static int    g_wakeInterrupt;
static uuid_t g_endingThread;

// The point of the sweep, and the number of the last point passed.
static unsigned int g_raiseAt;
static unsigned int g_point;

static unsigned int g_finishCalls;
static uuid_t       g_finishedId;
static unsigned int g_sleeps;
static unsigned int g_wakesTaken;

// The test sends no message to the core, so its queues stay unused.
void
queue_construct(
    _In_ queue_t* queue)
{
}

// Takes every raised interrupt, as a core does with interrupts on. The first
// one switches from g_endingThread to idle, as ThreadingAdvance does.
static void
__TakeInterrupts(void)
{
    while (g_interruptsOn && (g_threadInterrupt || g_wakeInterrupt)) {
        int endsThread = g_threadInterrupt;

        g_interruptsOn = 0;
        if (endsThread) {
            g_threadInterrupt = 0;
        } else {
            g_wakeInterrupt = 0;
            g_wakesTaken++;
        }

        CpuCoreEnterInterrupt(&g_context, 0);
        CHECK(g_core.PendingFinish == UUID_INVALID);
        if (endsThread) {
            CpuCoreDeferFinish(&g_core, g_endingThread);
        }
        CpuCoreExitInterrupt(&g_context, 0);
        g_interruptsOn = 1;
    }
}

// One point of the sweep, see the top of the file.
static void
__Point(void)
{
    g_point++;
    if (g_raiseAt != NO_POINT && g_point == g_raiseAt) {
        g_threadInterrupt = 1;
    }
    __TakeInterrupts();
}

uuid_t
ArchGetProcessorCoreId(void)
{
    __Point();
    return 1;
}

irqstate_t
InterruptDisable(void)
{
    irqstate_t previous;

    __Point();
    previous = (irqstate_t)g_interruptsOn;
    g_interruptsOn = 0;
    return previous;
}

// Only a mutation calls this. The production step leaves it to the halt.
irqstate_t
InterruptEnable(void)
{
    irqstate_t previous = (irqstate_t)g_interruptsOn;

    g_interruptsOn = 1;
    __Point();
    return previous;
}

void
InterruptSetActiveStatus(
    _In_ int active)
{
    // The mark must never change while an interrupt can read it.
    CHECK(!g_interruptsOn);
    CHECK(g_interruptActive != active);
    g_interruptActive = active;
}

void
InterruptsSetPriority(
    _In_ uint32_t priority)
{
}

void
ThreadingFinish(
    _In_ uuid_t threadId)
{
    // The slot is free before the finish, so the same reference can never be
    // released twice.
    CHECK(g_core.PendingFinish == UUID_INVALID);
    CHECK(!g_interruptsOn);
    __Point();

    // The finish wakes joiners and the janitor. A wake on an idle core yields
    // at once when the core is not marked as handling an interrupt. The idle
    // thread would then leave here with half of the finish done. With the mark
    // the wake sends an interrupt that waits until interrupts are on.
    CHECK(g_interruptActive);
    g_wakeInterrupt = 1;
    g_finishedId = threadId;
    g_finishCalls++;
}

void
ArchProcessorIdle(void)
{
    // The contract of the hook: entered with interrupts off.
    CHECK(!g_interruptsOn);
    CHECK(!g_interruptActive);
    __Point();

    // A raised interrupt ends the halt at once. Without one the core sleeps,
    // and then no ended thread may wait.
    if (!g_threadInterrupt && !g_wakeInterrupt) {
        CHECK(g_core.PendingFinish == UUID_INVALID);
        g_sleeps++;
    }

    // The hook returns with interrupts on, after the interrupt that ended the halt.
    g_interruptsOn = 1;
    __Point();
}

void
_assert_panic(
    _In_ const char* message)
{
    printf("%s (interrupt at point %u)\n", message, g_raiseAt);
    exit(1);
}

// A core that runs its idle thread with interrupts on.
static void
__ResetCore(
    _In_ unsigned int raiseAt)
{
    __ConstructCpuCore(&g_core, 1, CpuStateRunning, 0);
    g_coreTable[1] = &g_core;

    g_interruptsOn = 1;
    g_interruptActive = 0;
    g_threadInterrupt = 0;
    g_wakeInterrupt = 0;
    g_raiseAt = raiseAt;
    g_point = 0;
    g_finishCalls = 0;
    g_finishedId = UUID_INVALID;
    g_sleeps = 0;
    g_wakesTaken = 0;
}

static void
__TestNothingWaits(void)
{
    __ResetCore(NO_POINT);
    CpuCoreIdleStep();
    CHECK(g_finishCalls == 0);
    CHECK(g_sleeps == 1);
    CHECK(g_interruptsOn);
}

static void
__TestFinishBeforeHalt(void)
{
    // The core switched from thread 7 to idle, and no other interrupt comes.
    __ResetCore(NO_POINT);
    g_core.PendingFinish = 7;
    CpuCoreIdleStep();
    CHECK(g_finishCalls == 1 && g_finishedId == 7);
    CHECK(g_core.PendingFinish == UUID_INVALID);

    // The wake inside the finish waited until the step turned interrupts on.
    CHECK(g_wakesTaken == 1);
    CHECK(g_interruptsOn && !g_interruptActive);

    CpuCoreIdleStep();
    CHECK(g_finishCalls == 1);
    CHECK(g_sleeps == 1);
}

static void
__TestInterruptAtEveryPoint(
    _In_ uuid_t firstThread)
{
    unsigned int expected = firstThread != UUID_INVALID ? 2 : 1;
    unsigned int points = 0;

    // Thread 8 ends in an interrupt at each point of one idle step in turn.
    // With firstThread an earlier thread already waits, so both must be
    // finished, one at a time.
    g_endingThread = 8;
    for (unsigned int point = 1; point <= POINT_COUNT; point++) {
        __ResetCore(point);
        g_core.PendingFinish = firstThread;
        CpuCoreIdleStep();
        if (g_point < point) {
            break;
        }
        points = point;

        // The interrupt can come as late as the end of the first step, and the
        // core must not have slept with the thread waiting (ArchProcessorIdle
        // checks that). The next step finishes it at the latest.
        CpuCoreIdleStep();
        CHECK(g_finishCalls == expected && g_finishedId == 8);
        CHECK(g_core.PendingFinish == UUID_INVALID);

        // Both threads are gone, so the core can sleep.
        g_sleeps = 0;
        CpuCoreIdleStep();
        CHECK(g_finishCalls == expected && g_sleeps == 1);
    }

    // The step passes a point on both sides of the check and of the halt.
    CHECK(points >= 4 && points < POINT_COUNT);
}

static void
__TestInterruptEntry(void)
{
    __ResetCore(NO_POINT);
    g_interruptsOn = 0;

    // The interrupt that switched away from thread 9 may still use its stack.
    // So may an interrupt nested in it.
    CpuCoreEnterInterrupt(&g_context, 0);
    CpuCoreDeferFinish(&g_core, 9);
    CpuCoreEnterInterrupt(&g_context, 0);
    CpuCoreExitInterrupt(&g_context, 0);
    CpuCoreExitInterrupt(&g_context, 0);
    CHECK(g_finishCalls == 0 && g_core.PendingFinish == 9);

    // When a busy thread runs next, the next outer entry finishes it.
    CpuCoreEnterInterrupt(&g_context, 0);
    CHECK(g_finishCalls == 1 && g_finishedId == 9);
    CpuCoreExitInterrupt(&g_context, 0);
    CpuCoreEnterInterrupt(&g_context, 0);
    CpuCoreExitInterrupt(&g_context, 0);
    CHECK(g_finishCalls == 1);
}

int
main(void)
{
    __TestNothingWaits();
    __TestInterruptAtEveryPoint(UUID_INVALID);
    __TestInterruptAtEveryPoint(7);
    __TestFinishBeforeHalt();
    __TestInterruptEntry();
    puts("CPU idle finish: an ended thread is finished before the core sleeps");
    return 0;
}
