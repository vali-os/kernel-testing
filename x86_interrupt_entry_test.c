// Run the C entry of the x86 interrupts (kernel/arch/x86/interrupts/entry.c)
// with the production InterruptHandle (kernel/interrupts/core/dispatch.c) and
// the production interrupt accounting (kernel/components/cpu.c) against a model
// of one core and its local APIC.
//
// The model has the interrupt flag, the task priority register (TPR), the
// vectors that wait and the vectors in service. The local APIC delivers a
// waiting vector when interrupts are on and its priority class (vector / 16) is
// above the class of the TPR and of every vector in service. The model tries to
// deliver after every step that can allow a new interrupt, so a vector is taken
// at the first point where the hardware would take it. Every step is written to
// a log, which the tests compare as a whole.
//
// x86_interrupt_entry_test.py builds the test with and without
// __OSCONFIG_NESTED_INTERRUPTS.
#include <ddk/ddkdefs.h>

#ifndef CPU_SOURCE
#define CPU_SOURCE "../kernel/components/cpu.c"
#endif
#ifndef DISPATCH_SOURCE
#define DISPATCH_SOURCE "../kernel/interrupts/core/dispatch.c"
#endif
#ifndef ENTRY_SOURCE
#define ENTRY_SOURCE "../kernel/arch/x86/interrupts/entry.c"
#endif
#include CPU_SOURCE
#undef __TRACE
#include DISPATCH_SOURCE
#include ENTRY_SOURCE
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition) do { if (!(condition)) { \
    printf("line %d: %s\nlog: %s\n", __LINE__, #condition, g_log); exit(1); \
} } while (0)

// The vectors of the tests, each in a higher priority class than the last.
#define VECTOR_LOW  0x40
#define VECTOR_MID  0x51
#define VECTOR_HIGH 0x62

// The TPR while the interrupted thread runs, and the queues of the two threads
// that the scheduler can select. CpuCoreSetCurrentThread gives a thread the
// priority 61 - queue.
#define THREAD_PRIORITY 7
#define NEXT_QUEUE      21
#define NEXT_PRIORITY   40

sparse_array_t g_interruptTable;

static SystemCpuCore_t g_core;
static Context_t       g_context;
static Context_t       g_nextContext;
static Thread_t*       g_idleThread = (Thread_t*)0x1000;
static Thread_t*       g_nextThread = (Thread_t*)0x2000;

// The model of the core and its local APIC.
static int      g_interruptsOn;
static uint32_t g_tpr;
static int      g_waiting[256];
static int      g_inService[256];
static int      g_depth;

static char g_log[1024];

// What the handler of VECTOR_MID does: raise a vector, and select a thread like
// the scheduler does.
static int       g_raiseVector;
static Thread_t* g_selectThread;

static void
__Log(
    _In_ const char* step,
    _In_ uint32_t    value)
{
    size_t length = strlen(g_log);

    snprintf(g_log + length, sizeof(g_log) - length, "%s%s:%x", length ? " " : "", step, value);
}

// Takes every vector that the local APIC delivers now, the highest first. The
// stub in _irq.s calls the entry with interrupts off, and the return from the
// interrupt turns them on again.
static void
__Deliver(void)
{
    int inService = 0;

    for (int vector = 0; vector < 256; vector++) {
        if (g_inService[vector]) {
            inService = vector;
        }
    }

    for (int vector = 255; vector >= 32 && g_interruptsOn; vector--) {
        if (!g_waiting[vector] || (vector >> 4) <= (int)(g_tpr >> 4) || (vector >> 4) <= (inService >> 4)) {
            continue;
        }

        g_waiting[vector] = 0;
        g_inService[vector] = 1;
        g_interruptsOn = 0;
        g_depth++;
        __Log("take", (uint32_t)vector);
        X86InterruptHandle(&g_context, (uint32_t)vector);
        CHECK(!g_interruptsOn);
        g_depth--;
        __Log("iret", (uint32_t)vector);
        g_interruptsOn = 1;
        __Deliver();
        return;
    }
}

uint32_t
ApicGetTaskPriority(void)
{
    return g_tpr;
}

void
ApicSetTaskPriority(
    _In_ uint32_t priority)
{
    // The entry only changes the TPR with interrupts off.
    CHECK(!g_interruptsOn);
    g_tpr = priority;
    __Log("tpr", priority);
}

// The EOI takes the highest vector out of service.
void
ArchInterruptAcknowledge(
    _In_ uint32_t tableIndex)
{
    // The handlers and the EOI run at the vector that is handled.
    CHECK(g_tpr == tableIndex);
    CHECK(g_inService[tableIndex]);
    g_inService[tableIndex] = 0;
    __Log("eoi", tableIndex);
    __Deliver();
}

irqstate_t
ArchIrqStateEnable(void)
{
    irqstate_t previous = (irqstate_t)g_interruptsOn;

    g_interruptsOn = 1;
    __Log("sti", g_tpr);
    __Deliver();
    return previous;
}

irqstate_t
ArchIrqStateDisable(void)
{
    irqstate_t previous = (irqstate_t)g_interruptsOn;

    g_interruptsOn = 0;
    return previous;
}

// InterruptHandle looks the slot of the vector up here, so this is where the
// handlers of the vector run.
void*
sparse_array_lookup(
    _In_ sparse_array_t* array,
    _In_ size_t          index)
{
    CHECK(g_tpr == index);
    CHECK(InterruptGetActiveStatus());
    CHECK(g_core.InterruptNesting == g_depth);
    __Log("run", (uint32_t)index);

    // Only VECTOR_MID raises another vector and selects a thread.
    if (index == VECTOR_MID) {
        if (g_raiseVector) {
            g_waiting[g_raiseVector] = 1;
            __Deliver();
            CHECK(g_tpr == index);
        }
        if (g_selectThread != NULL) {
            CpuCoreSetCurrentThread(&g_core, g_selectThread);
            CpuCoreSetInterruptContext(&g_core, &g_nextContext);
        }
    }
    return NULL;
}

unsigned int
ThreadFlags(
    _In_ Thread_t* thread)
{
    return thread == g_idleThread ? THREADING_IDLE : 0;
}

SchedulerObject_t*
ThreadSchedulerHandle(
    _In_ Thread_t* thread)
{
    return (SchedulerObject_t*)thread;
}

int
SchedulerObjectGetQueue(
    _In_ SchedulerObject_t* object)
{
    CHECK(object == (SchedulerObject_t*)g_nextThread);
    return NEXT_QUEUE;
}

uuid_t
ArchGetProcessorCoreId(void)
{
    return 1;
}

void
ReadVolatileMemory(
    _In_ const volatile void* pointer,
    _In_ volatile void*       out,
    _In_ size_t               length)
{
    memcpy((void*)out, (const void*)pointer, length);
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
InterruptReadEnter(void)
{
}

void
InterruptReadExit(void)
{
}

// Dispatch asks for the table before it looks for a handler.
InterruptFunctionTable_t*
GetFastInterruptTable(void)
{
    return NULL;
}

// No slot has a handler entry and no thread ends, so none of these is reached.

void
InterruptBusHandlerInvoke(
    _In_Opt_ struct InterruptBusHandler* handler,
    _In_     InterruptFunctionTable_t*   table)
{
    abort();
}

void
InterruptHandleOneShot(
    _In_ InterruptTableEntry_t* slot,
    _In_ SystemInterrupt_t*     first)
{
    abort();
}

void
ThreadingFinish(
    _In_ uuid_t threadId)
{
    abort();
}

void
_assert_panic(
    _In_ const char* message)
{
    printf("%s\nlog: %s\n", message, g_log);
    exit(1);
}

// A core that runs a thread at THREAD_PRIORITY. The value stored for the last
// thread is another one, so a value that is not stored at the entry shows.
static void
__ResetCore(void)
{
    memset(&g_core, 0, sizeof(g_core));
    g_core.State = CpuStateRunning;
    g_core.PendingFinish = UUID_INVALID;
    g_core.InterruptPriority = 0x33;
    g_coreTable[1] = &g_core;

    memset(g_waiting, 0, sizeof(g_waiting));
    memset(g_inService, 0, sizeof(g_inService));
    g_interruptsOn = 0;
    g_tpr = THREAD_PRIORITY;
    g_depth = 0;
    g_raiseVector = 0;
    g_selectThread = NULL;
    g_log[0] = '\0';
}

// Raises VECTOR_MID on the running thread. Returns the context that the entry
// restores.
static Context_t*
__Interrupt(void)
{
    Context_t* resumed;

    g_inService[VECTOR_MID] = 1;
    g_depth = 1;
    resumed = X86InterruptHandle(&g_context, VECTOR_MID);
    CHECK(!g_interruptsOn);
    CHECK(g_core.InterruptNesting == 0 && !InterruptGetActiveStatus());
    g_depth = 0;
    __Log("iret", VECTOR_MID);
    g_interruptsOn = 1;
    __Deliver();
    return resumed;
}

#ifdef __OSCONFIG_NESTED_INTERRUPTS
#define STI " sti:51"
#else
#define STI ""
#endif

// The TPR holds the vector while the handlers run and the EOI is sent, and
// gets the value of the interrupted thread back.
static void
__TestSameThread(void)
{
    __ResetCore();
    CHECK(__Interrupt() == &g_context);
    CHECK(!strcmp(g_log, "tpr:51" STI " run:51 eoi:51 tpr:7 iret:51"));
    CHECK(g_tpr == THREAD_PRIORITY && CpuCorePriority(&g_core) == THREAD_PRIORITY);
}

// The scheduler selects another thread in the interrupt. The TPR gets the
// priority of that thread, which is 0 for the idle thread.
static void
__TestThreadSwitch(void)
{
    __ResetCore();
    g_selectThread = g_nextThread;
    CHECK(__Interrupt() == &g_nextContext);
    CHECK(!strcmp(g_log, "tpr:51" STI " run:51 eoi:51 tpr:28 iret:51"));
    CHECK(g_tpr == NEXT_PRIORITY);

    __ResetCore();
    g_selectThread = g_idleThread;
    CHECK(__Interrupt() == &g_nextContext);
    CHECK(!strcmp(g_log, "tpr:51" STI " run:51 eoi:51 tpr:0 iret:51"));
    CHECK(g_tpr == 0);
}

// A vector of a higher class nests in the handler when the kernel is built
// with nested interrupts, and waits for the return otherwise. The end of the
// nested interrupt gives the TPR the vector of the outer one, not the priority
// of a thread. The priority kept by the outer entry stays as it is.
static void
__TestHigherVector(void)
{
    __ResetCore();
    g_raiseVector = VECTOR_HIGH;
    g_selectThread = g_nextThread;
    CHECK(__Interrupt() == &g_nextContext);
#ifdef __OSCONFIG_NESTED_INTERRUPTS
    CHECK(!strcmp(g_log, "tpr:51 sti:51 run:51 take:62 tpr:62 sti:62 run:62 eoi:62 tpr:51 iret:62 "
                         "eoi:51 tpr:28 iret:51"));
#else
    CHECK(!strcmp(g_log, "tpr:51 run:51 eoi:51 tpr:28 iret:51 take:62 tpr:62 run:62 eoi:62 tpr:28 iret:62"));
#endif
    CHECK(g_tpr == NEXT_PRIORITY);

    // Without a switch the interrupted thread gets its own value back.
    __ResetCore();
    g_raiseVector = VECTOR_HIGH;
    CHECK(__Interrupt() == &g_context);
    CHECK(g_tpr == THREAD_PRIORITY && CpuCorePriority(&g_core) == THREAD_PRIORITY);
}

// A vector of a lower class waits until the outer interrupt has returned. That
// also holds after the EOI, when only the TPR still holds the vector back.
static void
__TestLowerVector(void)
{
    __ResetCore();
    g_raiseVector = VECTOR_LOW;
    CHECK(__Interrupt() == &g_context);
#ifdef __OSCONFIG_NESTED_INTERRUPTS
    CHECK(!strcmp(g_log, "tpr:51 sti:51 run:51 eoi:51 tpr:7 iret:51 take:40 tpr:40 sti:40 run:40 eoi:40 tpr:7 iret:40"));
#else
    CHECK(!strcmp(g_log, "tpr:51 run:51 eoi:51 tpr:7 iret:51 take:40 tpr:40 run:40 eoi:40 tpr:7 iret:40"));
#endif
    CHECK(g_tpr == THREAD_PRIORITY);
}

int
main(void)
{
    __TestSameThread();
    __TestThreadSwitch();
    __TestHigherVector();
    __TestLowerVector();
#ifdef __OSCONFIG_NESTED_INTERRUPTS
    puts("x86 interrupt entry with nested interrupts: raised to the vector, nested and outer exits, thread switch passed");
#else
    puts("x86 interrupt entry: raised to the vector, outer exits, thread switch passed");
#endif
    return 0;
}
