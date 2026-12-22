// Checks the SCI protocol of deviced (services/deviced/firmware/acpi/
// sci-registers.c, the rules at struct AcpiSciShared in sci.h) against a
// model of the PM1 and GPE registers, by going through every interleaving.
//
// There are three actors:
//   user   deviced: ACPICA's enable writes through AcpiSciRegistersAccess,
//          the rounds of the SCI job (AcpiSciRegistersRunRound with a model
//          of ACPICA's SCI handler) and the GPE methods the handler queued.
//   fast   the fast handler, AcpiSciFastHandler, on another CPU.
//   event  the hardware, which sets a status bit.
// sci-registers.c is built with __SCI_STEP calling TestStep, so every step
// of the protocol (each shared variable and each port access) is a point
// where the scheduler may switch actors. Each actor runs as a coroutine
// (ucontext) on its own stack, and only the one the scheduler picked runs.
// The runner builds the test with UBSan but not ASan, which does not follow
// switches between stacks.
//
// The scheduler replays the scenario from the start for every schedule and
// walks all of them depth first. In the coarse mode the fast handler runs
// whole at one point, which covers every point between two user steps where
// it can start, and a second run at any later point. In the fine mode the
// fast handler's own steps interleave with the user's too, inside a window:
// the writes of the scenario, or the round of the SCI job without ACPICA's
// handler. Outside the window the fast handler runs whole, as in the coarse
// mode.
//
// When the user has nothing to do and the line is still asserted, the
// interrupt must fire, so the scheduler runs the fast handler. The end
// checks:
//   - no writer still waits for a fast handler (Active is left above 0);
//   - the line is not asserted;
//   - every register has Masked 0 and hardware enable equal to Shadow;
//   - no signal is left;
//   - an event ACPICA enabled was dispatched, once (not lost, not twice).
// During the run:
//   - a fast handler that starts while the line is asserted answers handled
//     (otherwise the line would storm);
//   - a line that is still asserted when a fast handler is done fires again
//     at once, and a few runs must drop it (otherwise it storms);
//   - after each complete write of ACPICA, while no fast handler runs,
//     hardware enable is Shadow & ~Masked, and ACPICA reads back the value
//     it wrote to an enable register;
//   - a schedule ends within a bounded number of steps and rounds (no
//     livelock).
//
// The first argument picks the scenario. The runner sci_test.py runs them
// all and builds mutated copies of sci-registers.c.
#include <firmware/acpi/sci.h>
#include <os/syslog.h>
#include <assert.h>
#include <ucontext.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/******************************************************************************
 * The register model
 *****************************************************************************/

// The event blocks: PM1a event (status 0x600, enable 0x602) and GPE0 with
// two GPE registers (status 0x620-0x621, enable 0x622-0x623).
#define TEST_PM1_BASE   0x600
#define TEST_PM1_LENGTH 4
#define TEST_GPE_BASE   0x620
#define TEST_GPE_LENGTH 4

// The PM1 enable bits of the fixed events ACPICA handles, and the bit that
// is a disable bit (PCIEXP_WAKE_DIS), which must never change.
#define TEST_PM1_EVENTS      0x0721
#define TEST_PM1_POWERBUTTON 0x0100
#define TEST_PM1_RTC         0x0400
#define TEST_PM1_WAKE_DIS    0x4000

static uint8_t g_ports[0x10000];

// Status registers clear the bits written as 1. Everything else is plain.
static int
__IsStatusPort(uint32_t port)
{
    return (port >= TEST_PM1_BASE && port < TEST_PM1_BASE + TEST_PM1_LENGTH / 2) ||
           (port >= TEST_GPE_BASE && port < TEST_GPE_BASE + TEST_GPE_LENGTH / 2);
}

static uint32_t
__PortRead(uint32_t port, uint32_t bytes)
{
    uint32_t value = 0;

    for (uint32_t i = 0; i < bytes; i++) {
        value |= (uint32_t)g_ports[port + i] << (i * 8);
    }
    return value;
}

static void
__PortWrite(uint32_t port, uint32_t value, uint32_t bytes)
{
    uint8_t byte;

    for (uint32_t i = 0; i < bytes; i++) {
        byte = (uint8_t)(value >> (i * 8));
        if (__IsStatusPort(port + i)) {
            g_ports[port + i] &= (uint8_t)~byte;
        } else {
            g_ports[port + i] = byte;
        }
    }
}

/******************************************************************************
 * The scheduler
 *****************************************************************************/

enum __Actor {
    __ActorScheduler,
    __ActorUser,
    __ActorFast
};

enum __Mode {
    __ModeCoarse,
    __ModeFine
};

// Where an actor thread is.
enum __ThreadState {
    __ThreadNone,
    __ThreadReady,
    __ThreadIdle,
    __ThreadDone
};

#define MAX_DECISIONS 4096
#define MAX_STEPS     4000
#define MAX_ROUNDS    6
#define MAX_FORCED    6

struct __Decision {
    int Choice;
    int Count;
};

#define STACK_SIZE (256 * 1024)

static ucontext_t          g_schedulerContext;
static ucontext_t          g_userContext;
static ucontext_t          g_fastContext;
static char*               g_userStack;
static char*               g_fastStack;
static enum __Actor        g_current = __ActorScheduler;
static enum __ThreadState  g_userState;
static enum __ThreadState  g_fastState;
// Set while the user waits for a running fast handler (__SCI_WAIT_STEP). It
// can't go on until that handler is done, so it is not offered then.
static int                 g_userWaiting;
static enum __Mode         g_mode;
static int                 g_steps;

static struct __Decision   g_decisions[MAX_DECISIONS];
static int                 g_decisionCount;
static int                 g_prefixLength;
static const char*         g_scenarioName = "";

static void
__Fail(const char* format, ...)
{
    va_list arguments;

    fprintf(stderr, "FAIL: %s: ", g_scenarioName);
    va_start(arguments, format);
    vfprintf(stderr, format, arguments);
    va_end(arguments);
    fprintf(stderr, "\nschedule:");
    for (int i = 0; i < g_decisionCount && i < 80; i++) {
        fprintf(stderr, " %d/%d", g_decisions[i].Choice, g_decisions[i].Count);
    }
    fprintf(stderr, "\n");
    fflush(stderr);
    _exit(1);
}

// Hands the turn back to the scheduler and waits for the next one. The
// scheduler itself, and a fast handler in the coarse mode, never stop.
void
TestStep(void)
{
    ucontext_t* own;

    if (g_current == __ActorScheduler) {
        return;
    }
    g_steps++;
    own = g_current == __ActorUser ? &g_userContext : &g_fastContext;
    g_current = __ActorScheduler;
    if (swapcontext(own, &g_schedulerContext) != 0) {
        __Fail("switching to the scheduler failed");
    }
}

// A step of a writer that waits until no fast handler runs.
void
TestWaitStep(void)
{
    g_userWaiting = 1;
    TestStep();
    g_userWaiting = 0;
}

// Lets one actor run to its next step, or to its end.
static void
__Resume(enum __Actor actor)
{
    ucontext_t* context = actor == __ActorUser ? &g_userContext : &g_fastContext;

    g_current = actor;
    if (swapcontext(&g_schedulerContext, context) != 0) {
        __Fail("switching to an actor failed");
    }
    g_current = __ActorScheduler;
}

// Sets up an actor's coroutine. It returns to the scheduler when it ends.
static void
__StartActor(ucontext_t* context, char* stack, void (*entry)(void))
{
    if (getcontext(context) != 0) {
        __Fail("getcontext failed");
    }
    context->uc_stack.ss_sp = stack;
    context->uc_stack.ss_size = STACK_SIZE;
    context->uc_link = &g_schedulerContext;
    makecontext(context, entry, 0);
}

// Picks one of count options at a decision point: the recorded choice while
// replaying the prefix, otherwise the first one.
static int
__Decide(int count)
{
    int choice;

    if (count == 1) {
        return 0;
    }
    if (g_decisionCount >= MAX_DECISIONS) {
        __Fail("more than %d decisions", MAX_DECISIONS);
    }
    choice = g_decisionCount < g_prefixLength ? g_decisions[g_decisionCount].Choice : 0;
    g_decisions[g_decisionCount].Choice = choice;
    g_decisions[g_decisionCount].Count = count;
    g_decisionCount++;
    return choice;
}

// Moves to the next schedule. Returns 0 when every schedule was run.
static int
__NextSchedule(void)
{
    for (int i = g_decisionCount - 1; i >= 0; i--) {
        if (g_decisions[i].Choice + 1 < g_decisions[i].Count) {
            g_decisions[i].Choice++;
            g_prefixLength = i + 1;
            return 1;
        }
    }
    return 0;
}

/******************************************************************************
 * The SCI state and the fast handler's resources
 *****************************************************************************/

static struct AcpiSciShared     g_shared;
static struct AcpiSciState      g_state;
static InterruptResourceTable_t g_resources;
static int                      g_signals;
static int                      g_fastWrites;

static size_t
__ReadIoSpace(DeviceIo_t* io, size_t offset, size_t length)
{
    uint32_t value = __PortRead(io->Access.Port.Base + (uint32_t)offset, (uint32_t)length);

    TestStep();
    return value;
}

static oserr_t
__WriteIoSpace(DeviceIo_t* io, size_t offset, size_t value, size_t length)
{
    __PortWrite(io->Access.Port.Base + (uint32_t)offset, (uint32_t)value, (uint32_t)length);
    g_fastWrites++;
    TestStep();
    return OS_EOK;
}

static oserr_t
__EventSignal(uuid_t handle)
{
    int raised = g_signals == 0;

    (void)handle;
    g_signals = 1;
    return raised ? OS_EINCOMPLETE : OS_EOK;
}

static void
__Trace(const char* format, ...)
{
    (void)format;
}

static InterruptFunctionTable_t g_table = {
    .ReadIoSpace = __ReadIoSpace,
    .WriteIoSpace = __WriteIoSpace,
    .EventSignal = __EventSignal,
    .Trace = __Trace
};

// The userspace side of deviced reaches the same ports through these.
size_t
DeviceIoRead(DeviceIo_t* io, size_t offset, size_t length)
{
    uint32_t value = __PortRead(io->Access.Port.Base + (uint32_t)offset, (uint32_t)length);

    TestStep();
    return value;
}

oserr_t
DeviceIoWrite(DeviceIo_t* io, size_t offset, size_t value, size_t length)
{
    __PortWrite(io->Access.Port.Base + (uint32_t)offset, (uint32_t)value, (uint32_t)length);
    TestStep();
    return OS_EOK;
}

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    if (getenv("SCI_TEST_VERBOSE") != NULL) {
        va_start(arguments, format);
        printf("log %u: ", level);
        vprintf(format, arguments);
        printf("\n");
        va_end(arguments);
    }
}

static uint32_t
__HardwareEnable(const struct AcpiSciRegister* reg)
{
    return __PortRead(g_state.Blocks[reg->Block].Base + reg->EnableOffset, reg->Width);
}

static uint32_t
__Status(const struct AcpiSciRegister* reg)
{
    return __PortRead(g_state.Blocks[reg->Block].Base + reg->StatusOffset, reg->Width);
}

static int
__LineAsserted(void)
{
    const struct AcpiSciRegister* reg;

    for (uint32_t i = 0; i < g_shared.RegisterCount; i++) {
        reg = &g_shared.Registers[i];
        if (__Status(reg) & __HardwareEnable(reg) & reg->Events) {
            return 1;
        }
    }
    return 0;
}

// Runs the fast handler and checks rule 1's answer: a handler that starts
// while the line is asserted must handle it, unless a writer dropped the
// line while it ran (fine mode), so the line is no longer asserted at its
// end.
static void
__RunFastHandler(void)
{
    int         asserted = __LineAsserted();
    irqstatus_t result;

    result = AcpiSciFastHandler(&g_table, &g_resources);
    if (asserted && __LineAsserted() && result != IRQSTATUS_HANDLED) {
        __Fail("the fast handler found nothing while the line was asserted (interrupt storm)");
    }
}

// A level line that is still asserted when a handler is done fires again at
// once. The handler must drop it within a few runs, or the line storms.
static void
__Refire(void)
{
    for (int i = 0; __LineAsserted(); i++) {
        if (i == MAX_FORCED) {
            __Fail("the line stays asserted after the fast handler ran (interrupt storm)");
        }
        __RunFastHandler();
    }
}

/******************************************************************************
 * The scenarios
 *****************************************************************************/

// One write or read of ACPICA, at a port, with a width in bits.
enum __OperationKind {
    __OperationWrite,
    __OperationEnable,
    __OperationDisable
};

struct __Operation {
    enum __OperationKind Kind;
    uint32_t             Port;
    uint32_t             Width;
    uint32_t             Value;
};

// A hardware event: a status bit that the event actor sets.
struct __Event {
    uint32_t Port;
    uint32_t Width;
    uint32_t Bits;
};

struct __Scenario {
    const char*        Name;
    enum __Mode        Mode;
    int                Pm1;
    int                Gpe;
    // Number of GPE registers (1 or 2). 0 means 2.
    int                GpeRegisters;
    // Initial state: enable in hardware and Shadow, Masked, status.
    uint32_t           Pm1Enable;
    uint32_t           Pm1Status;
    uint32_t           GpeEnable;
    uint32_t           GpeMasked;
    uint32_t           GpeStatus;
    uint32_t           GpeHardware;
    int                Signalled;
    struct __Operation Operations[4];
    int                OperationCount;
    struct __Event     Events[2];
    int                EventCount;
    int                FastBudget;
    // The fast handler must never write (nothing of ACPI is pending).
    int                SharedOnly;
    // Fine mode: the window is the first round of the SCI job, not the
    // writes.
    int                FineRound;
};

static const struct __Scenario* g_scenario;
static int                      g_operationsDone;
static int                      g_eventsDone;
static int                      g_fastStarts;
static uint32_t                 g_methodGpe;
static int                      g_dispatched[2];
static int                      g_injected[2];
static int                      g_rounds;
// Fine mode: set while a fast handler may start step by step.
static int                      g_fineOpen;

// Checks that hardware enable is Shadow & ~Masked for every register. Only
// valid while no fast handler runs and no write is under way.
static void
__CheckSettled(const char* where)
{
    const struct AcpiSciRegister* reg;
    uint32_t                      expected;

    for (uint32_t i = 0; i < g_shared.RegisterCount; i++) {
        reg = &g_shared.Registers[i];
        expected = (uint32_t)atomic_load(&reg->Shadow) & ~(uint32_t)atomic_load(&reg->Masked);
        if (__HardwareEnable(reg) != expected) {
            __Fail("%s: register %u enable 0x%x, expected Shadow 0x%x & ~Masked 0x%x", where, i,
                   __HardwareEnable(reg), atomic_load(&reg->Shadow), atomic_load(&reg->Masked));
        }
    }
}

static uint32_t
__AcpiRead(uint32_t port, uint32_t width)
{
    uint32_t value = 0;

    if (AcpiSciRegistersAccess(&g_state, port, width, &value, 0) != OS_EOK) {
        __Fail("reading port 0x%x was refused", port);
    }
    return value;
}

// The value ACPICA reads back from the enable byte at port: Shadow of the
// register that holds it, read without a step of the protocol. Returns -1 for
// a port that is no enable byte.
static int
__ShadowByte(uint32_t port)
{
    const struct AcpiSciRegister* reg;
    uint32_t                      enable;

    for (uint32_t i = 0; i < g_shared.RegisterCount; i++) {
        reg = &g_shared.Registers[i];
        enable = g_state.Blocks[reg->Block].Base + reg->EnableOffset;
        if (port >= enable && port < enable + reg->Width) {
            return (int)((atomic_load(&reg->Shadow) >> ((port - enable) * 8)) & 0xFF);
        }
    }
    return -1;
}

static void
__AcpiWrite(uint32_t port, uint32_t width, uint32_t value)
{
    uint32_t written = value;
    int      byte;

    if (AcpiSciRegistersAccess(&g_state, port, width, &value, 1) != OS_EOK) {
        __Fail("writing port 0x%x was refused", port);
    }
    // ACPICA must read back what it wrote to an enable register (rule 5).
    for (uint32_t i = 0; i < width / 8; i++) {
        byte = __ShadowByte(port + i);
        if (byte >= 0 && (uint32_t)byte != ((written >> (i * 8)) & 0xFF)) {
            __Fail("ACPICA wrote 0x%x to port 0x%x and reads 0x%x back", (written >> (i * 8)) & 0xFF, port + i, byte);
        }
    }
    if (g_fastState != __ThreadReady) {
        __CheckSettled("after a write of ACPICA");
    }
}

static void
__RunOperation(const struct __Operation* operation)
{
    uint32_t value;

    switch (operation->Kind) {
        case __OperationWrite:
            __AcpiWrite(operation->Port, operation->Width, operation->Value);
            return;
        case __OperationEnable:
            value = __AcpiRead(operation->Port, operation->Width);
            __AcpiWrite(operation->Port, operation->Width, value | operation->Value);
            return;
        case __OperationDisable:
            value = __AcpiRead(operation->Port, operation->Width);
            __AcpiWrite(operation->Port, operation->Width, value & ~operation->Value);
            return;
    }
}

// Takes the event counter (TakeSignal of the round).
static void
__TakeSignal(void* context)
{
    (void)context;
    g_signals = 0;
}

static void
__RunHandler(void* context);

// The fine window of a round covers it without ACPICA's handler.
static void
__RunHandlerOutsideWindow(void* context)
{
    int open = g_fineOpen;

    g_fineOpen = 0;
    __RunHandler(context);
    g_fineOpen = open;
}

// A model of ACPICA's SCI handler (AcpiEvSciXruptHandler): through the OS
// layer it reads status and enable. A pending PM1 event has its status
// cleared and is dispatched. A pending GPE is disabled and its method
// queued, which clears the status and enables it again later.
static void
__RunHandler(void* context)
{
    uint32_t status;
    uint32_t enable;
    uint32_t pending;

    (void)context;
    if (g_scenario->Pm1) {
        status = __AcpiRead(TEST_PM1_BASE, 16);
        enable = __AcpiRead(TEST_PM1_BASE + 2, 16);
        pending = status & enable & TEST_PM1_EVENTS;
        if (pending) {
            __AcpiWrite(TEST_PM1_BASE, 16, pending);
            g_dispatched[0]++;
        }
    }
    if (g_scenario->Gpe) {
        status = __AcpiRead(TEST_GPE_BASE, 8);
        enable = __AcpiRead(TEST_GPE_BASE + 2, 8);
        pending = status & enable & ~g_methodGpe;
        if (pending) {
            __AcpiWrite(TEST_GPE_BASE + 2, 8, enable & ~pending);
            g_methodGpe |= pending;
            g_dispatched[1]++;
        }
    }
}

// A GPE method (_Lxx): clears the status, then enables the GPE again, as
// ACPICA's AcpiEvFinishGpe does.
static void
__RunMethod(void)
{
    uint32_t bits = g_methodGpe;
    uint32_t enable;

    __AcpiWrite(TEST_GPE_BASE, 8, bits);
    enable = __AcpiRead(TEST_GPE_BASE + 2, 8);
    __AcpiWrite(TEST_GPE_BASE + 2, 8, enable | bits);
    g_methodGpe = 0;
}

static int
__UserHasWork(void)
{
    return g_operationsDone < g_scenario->OperationCount || g_signals || g_methodGpe;
}

// The user: ACPICA's writes, then the rounds of the SCI job and the
// methods, for as long as the scheduler gives it work. It never ends; the
// scheduler leaves it at a step when the schedule is done.
static void
__UserThread(void)
{
    struct AcpiSciRound round = { .TakeSignal = __TakeSignal, .RunHandler = __RunHandlerOutsideWindow };

    for (;;) {
        if (g_operationsDone < g_scenario->OperationCount) {
            g_fineOpen = g_mode == __ModeFine && !g_scenario->FineRound;
            __RunOperation(&g_scenario->Operations[g_operationsDone++]);
            g_fineOpen = 0;
        } else if (g_signals) {
            if (++g_rounds > MAX_ROUNDS) {
                __Fail("more than %d rounds of the SCI job (livelock)", MAX_ROUNDS);
            }
            g_fineOpen = g_mode == __ModeFine && g_scenario->FineRound && g_rounds == 1;
            AcpiSciRegistersRunRound(&g_state, &round);
            g_fineOpen = 0;
            if (g_fastState != __ThreadReady) {
                __CheckSettled("after a round of the SCI job");
            }
        } else if (g_methodGpe) {
            __RunMethod();
        } else {
            g_userState = __ThreadIdle;
        }
        TestStep();
    }
}

static void
__FastThread(void)
{
    __RunFastHandler();
    g_fastState = __ThreadDone;
}

static void
__SetRegister(struct AcpiSciRegister* reg, uint8_t block, uint8_t width, uint16_t status, uint16_t enable,
              uint16_t events)
{
    reg->Block = block;
    reg->Width = width;
    reg->StatusOffset = status;
    reg->EnableOffset = enable;
    reg->Events = events;
}

static void
__Setup(const struct __Scenario* scenario)
{
    struct AcpiSciRegister* reg;
    struct AcpiSciRegister* gpe;

    memset(g_ports, 0, sizeof(g_ports));
    memset(&g_shared, 0, sizeof(g_shared));
    memset(g_state.Blocks, 0, sizeof(g_state.Blocks));
    memset(&g_resources, 0, sizeof(g_resources));
    g_state.Shared = &g_shared;
    g_state.BlockCount = 0;

    if (scenario->Pm1) {
        g_state.Blocks[g_state.BlockCount] = (struct AcpiSciBlock) { .Base = TEST_PM1_BASE, .Length = TEST_PM1_LENGTH };
        reg = &g_shared.Registers[g_shared.RegisterCount++];
        __SetRegister(reg, (uint8_t)g_state.BlockCount, 2, 0, 2, TEST_PM1_EVENTS);
        __PortWrite(TEST_PM1_BASE + 2, scenario->Pm1Enable, 2);
        g_ports[TEST_PM1_BASE] = (uint8_t)scenario->Pm1Status;
        g_ports[TEST_PM1_BASE + 1] = (uint8_t)(scenario->Pm1Status >> 8);
        atomic_store(&reg->Shadow, (uint16_t)scenario->Pm1Enable);
        g_state.BlockCount++;
    }
    if (scenario->Gpe) {
        g_state.Blocks[g_state.BlockCount] = (struct AcpiSciBlock) { .Base = TEST_GPE_BASE, .Length = TEST_GPE_LENGTH };
        reg = &g_shared.Registers[g_shared.RegisterCount++];
        __SetRegister(reg, (uint8_t)g_state.BlockCount, 1, 0, 2, 0xFF);
        gpe = reg;
        if (scenario->GpeRegisters != 1) {
            reg = &g_shared.Registers[g_shared.RegisterCount++];
            __SetRegister(reg, (uint8_t)g_state.BlockCount, 1, 1, 3, 0xFF);
        }
        atomic_store(&gpe->Shadow, (uint16_t)scenario->GpeEnable);
        atomic_store(&gpe->Masked, (uint16_t)scenario->GpeMasked);
        g_ports[TEST_GPE_BASE + 2] = (uint8_t)scenario->GpeHardware;
        g_ports[TEST_GPE_BASE] = (uint8_t)scenario->GpeStatus;
        g_state.BlockCount++;
    }
    for (uint32_t i = 0; i < g_state.BlockCount; i++) {
        g_state.Blocks[i].Io.Type = DeviceIoPortBased;
        g_state.Blocks[i].Io.Access.Port.Base = g_state.Blocks[i].Base;
        g_state.Blocks[i].Io.Access.Port.Length = g_state.Blocks[i].Length;
        g_resources.IoResources[i] = &g_state.Blocks[i].Io;
    }
    g_resources.MemoryResources[0].Address = (uintptr_t)&g_shared;
    g_resources.MemoryResources[0].Length = sizeof(g_shared);

    g_signals = scenario->Signalled;
    g_fastWrites = 0;
    g_operationsDone = 0;
    g_eventsDone = 0;
    g_fastStarts = 0;
    g_methodGpe = 0;
    g_rounds = 0;
    g_steps = 0;
    g_userWaiting = 0;
    g_fineOpen = 0;
    memset(g_dispatched, 0, sizeof(g_dispatched));
    memset(g_injected, 0, sizeof(g_injected));
    // A status at the start counts as a raised event.
    if (scenario->GpeStatus) {
        g_injected[1]++;
    }
    if (scenario->Pm1Status) {
        g_injected[0]++;
    }
}

static void
__InjectEvent(const struct __Event* event)
{
    uint32_t value = __PortRead(event->Port, event->Width / 8);

    // Status bits are set by hardware, not written, so the model sets them
    // directly.
    for (uint32_t i = 0; i < event->Width / 8; i++) {
        g_ports[event->Port + i] = (uint8_t)((value | event->Bits) >> (i * 8));
    }
    g_injected[event->Port == TEST_PM1_BASE ? 0 : 1]++;
}

static void
__CheckEnd(void)
{
    const struct AcpiSciRegister* reg;
    uint32_t                      shadow;

    // A writer that still waits for Active to reach 0 waits for ever: no
    // fast handler runs, so nothing lowers Active. It also holds the write
    // lock, and the next schedule would block on that lock on this same
    // thread.
    if (g_userWaiting) {
        __Fail("a writer waits for a fast handler that is not running (Active %u)",
               (unsigned int)atomic_load(&g_shared.Active));
    }
    if (__LineAsserted()) {
        __Fail("the line is still asserted at the end");
    }
    if (g_signals) {
        __Fail("a signal is left at the end");
    }
    for (uint32_t i = 0; i < g_shared.RegisterCount; i++) {
        reg = &g_shared.Registers[i];
        shadow = atomic_load(&reg->Shadow);
        if (atomic_load(&reg->Masked) != 0) {
            __Fail("register %u keeps masked bits 0x%x with nobody signalled (lost event)", i,
                   atomic_load(&reg->Masked));
        }
        if (__HardwareEnable(reg) != shadow) {
            __Fail("register %u enable 0x%x, ACPICA wrote 0x%x", i, __HardwareEnable(reg), shadow);
        }
        // An event that ACPICA has enabled and that still has status was
        // never handled.
        if (__Status(reg) & shadow & reg->Events) {
            __Fail("register %u: event 0x%x is enabled and pending at the end (lost event)", i,
                   __Status(reg) & shadow & reg->Events);
        }
    }
    for (int i = 0; i < 2; i++) {
        if (g_dispatched[i] > g_injected[i]) {
            __Fail("block %d: %d events dispatched for %d raised (dispatched twice)", i, g_dispatched[i],
                   g_injected[i]);
        }
    }
    if (g_scenario->Pm1) {
        reg = &g_shared.Registers[0];
        if ((__HardwareEnable(reg) & TEST_PM1_WAKE_DIS) != (g_scenario->Pm1Enable & TEST_PM1_WAKE_DIS)) {
            __Fail("PCIEXP_WAKE_DIS changed");
        }
    }
    if (g_scenario->SharedOnly && g_fastWrites != 0) {
        __Fail("the fast handler wrote %d times with nothing pending", g_fastWrites);
    }
}

// Runs one schedule from the start.
static void
__RunSchedule(void)
{
    int       options[3];
    int       count;
    int       choice;
    int       forced = 0;

    g_decisionCount = 0;
    __Setup(g_scenario);
    g_userState = __ThreadReady;
    g_fastState = __ThreadNone;
    g_current = __ActorScheduler;
    __StartActor(&g_userContext, g_userStack, __UserThread);

    for (;;) {
        if (g_steps > MAX_STEPS) {
            __Fail("more than %d steps (livelock)", MAX_STEPS);
        }
        if (g_userState == __ThreadIdle && __UserHasWork()) {
            g_userState = __ThreadReady;
        }

        // Outside the fine window a fast handler that is under way runs to
        // its end before the user goes on.
        count = 0;
        if (g_userState == __ThreadReady && !(g_userWaiting && atomic_load(&g_shared.Active) != 0) &&
            !(g_fastState == __ThreadReady && !g_fineOpen)) {
            options[count++] = __ActorUser;
        }
        if (g_fastState == __ThreadReady ||
            (g_fastStarts < g_scenario->FastBudget && (g_mode == __ModeCoarse || g_fineOpen))) {
            options[count++] = __ActorFast;
        }
        if (g_eventsDone < g_scenario->EventCount) {
            options[count++] = __ActorScheduler;
        }

        if (count == 0) {
            // Nothing is left to choose. A line that is still asserted fires.
            if (__LineAsserted()) {
                if (++forced > MAX_FORCED) {
                    __Fail("the line stays asserted (interrupt storm)");
                }
                __RunFastHandler();
                continue;
            }
            break;
        }

        choice = options[__Decide(count)];
        if (choice == __ActorUser) {
            __Resume(__ActorUser);
        } else if (choice == __ActorScheduler) {
            __InjectEvent(&g_scenario->Events[g_eventsDone++]);
        } else if (g_fastState == __ThreadReady) {
            __Resume(__ActorFast);
            if (g_fastState == __ThreadDone) {
                g_fastState = __ThreadNone;
                __Refire();
            }
        } else if (g_mode == __ModeCoarse) {
            g_fastStarts++;
            __RunFastHandler();
            __Refire();
        } else {
            g_fastStarts++;
            g_fastState = __ThreadReady;
            __StartActor(&g_fastContext, g_fastStack, __FastThread);
            __Resume(__ActorFast);
            if (g_fastState == __ThreadDone) {
                g_fastState = __ThreadNone;
                __Refire();
            }
        }
    }

    // The user waits at a step. Its coroutine is set up again for the next
    // schedule, so it needs no end.
    __CheckEnd();
}

#define GPE_STATUS  TEST_GPE_BASE
#define GPE_ENABLE  (TEST_GPE_BASE + 2)
#define PM1_STATUS  TEST_PM1_BASE
#define PM1_ENABLE  (TEST_PM1_BASE + 2)

static const struct __Scenario g_scenarios[] = {
    // ACPICA enables a GPE while its event can come at any point.
    { .Name = "enable", .Mode = __ModeCoarse, .Gpe = 1,
      .Operations = { { __OperationEnable, GPE_ENABLE, 8, 0x01 } }, .OperationCount = 1,
      .Events = { { GPE_STATUS, 8, 0x01 } }, .EventCount = 1, .FastBudget = 2 },
    // ACPICA disables an enabled GPE while its event can come at any point.
    { .Name = "disable", .Mode = __ModeCoarse, .Gpe = 1, .GpeEnable = 0x01, .GpeHardware = 0x01,
      .Operations = { { __OperationDisable, GPE_ENABLE, 8, 0x01 }, { __OperationEnable, GPE_ENABLE, 8, 0x01 } },
      .OperationCount = 2, .Events = { { GPE_STATUS, 8, 0x01 } }, .EventCount = 1, .FastBudget = 2 },
    // A GPE is pending and enabled at the start, and ACPICA enables another.
    { .Name = "pending", .Mode = __ModeCoarse, .Gpe = 1, .GpeEnable = 0x01, .GpeHardware = 0x01,
      .GpeStatus = 0x01, .Operations = { { __OperationEnable, GPE_ENABLE, 8, 0x02 } }, .OperationCount = 1,
      .FastBudget = 2 },
    // The SCI job gives back a masked GPE that is still pending.
    { .Name = "give-back", .Mode = __ModeCoarse, .Gpe = 1, .GpeEnable = 0x01, .GpeMasked = 0x01,
      .GpeStatus = 0x01, .Signalled = 1, .Events = { { GPE_STATUS, 8, 0x02 } }, .EventCount = 1,
      .Operations = { { __OperationEnable, GPE_ENABLE, 8, 0x02 } }, .OperationCount = 1, .FastBudget = 2 },
    // The power button, with RTC enabled by ACPICA and PCIEXP_WAKE_DIS set.
    { .Name = "power-button", .Mode = __ModeCoarse, .Pm1 = 1,
      .Pm1Enable = TEST_PM1_POWERBUTTON | TEST_PM1_WAKE_DIS,
      .Operations = { { __OperationEnable, PM1_ENABLE, 16, TEST_PM1_RTC } }, .OperationCount = 1,
      .Events = { { PM1_STATUS, 16, TEST_PM1_POWERBUTTON } }, .EventCount = 1, .FastBudget = 2 },
    // PM1 and GPE together, with an event in each.
    { .Name = "two-blocks", .Mode = __ModeCoarse, .Pm1 = 1, .Gpe = 1, .Pm1Enable = TEST_PM1_POWERBUTTON,
      .Operations = { { __OperationEnable, GPE_ENABLE, 8, 0x01 } }, .OperationCount = 1,
      .Events = { { PM1_STATUS, 16, TEST_PM1_POWERBUTTON }, { GPE_STATUS, 8, 0x01 } }, .EventCount = 2,
      .FastBudget = 1 },
    // A shared line: the fast handler runs with nothing of ACPI pending.
    { .Name = "shared", .Mode = __ModeCoarse, .Pm1 = 1, .Gpe = 1, .Pm1Enable = TEST_PM1_POWERBUTTON,
      .Operations = { { __OperationEnable, GPE_ENABLE, 8, 0x01 }, { __OperationDisable, GPE_ENABLE, 8, 0x01 } },
      .OperationCount = 2, .FastBudget = 3, .SharedOnly = 1 },
    // The fine mode: the steps of the fast handler interleave with those of
    // an enable write while the GPE is pending.
    { .Name = "fine-enable", .Mode = __ModeFine, .Gpe = 1, .GpeRegisters = 1, .GpeStatus = 0x01,
      .Operations = { { __OperationWrite, GPE_ENABLE, 8, 0x01 } }, .OperationCount = 1, .FastBudget = 1 },
    // ... of a disable write while the GPE is pending and enabled.
    { .Name = "fine-disable", .Mode = __ModeFine, .Gpe = 1, .GpeRegisters = 1, .GpeEnable = 0x01,
      .GpeHardware = 0x01, .GpeStatus = 0x01, .Operations = { { __OperationWrite, GPE_ENABLE, 8, 0x00 } },
      .OperationCount = 1, .FastBudget = 1 },
    // ... of a round of the SCI job: a masked GPE is given back while
    // another one is pending and enabled.
    { .Name = "fine-give-back", .Mode = __ModeFine, .Gpe = 1, .GpeRegisters = 1, .GpeEnable = 0x03,
      .GpeHardware = 0x02, .GpeMasked = 0x01, .GpeStatus = 0x03, .Signalled = 1, .FastBudget = 1,
      .FineRound = 1 },
    // ... of a write of the high byte of PM1 enable (a byte of a 16-bit
    // register) while the power button is pending.
    { .Name = "fine-pm1", .Mode = __ModeFine, .Pm1 = 1, .Pm1Enable = TEST_PM1_POWERBUTTON | TEST_PM1_WAKE_DIS,
      .Pm1Status = TEST_PM1_POWERBUTTON,
      .Operations = { { __OperationWrite, PM1_ENABLE + 1, 8,
                        (TEST_PM1_POWERBUTTON | TEST_PM1_RTC | TEST_PM1_WAKE_DIS) >> 8 } },
      .OperationCount = 1, .FastBudget = 1 },
};

int
main(int argc, char** argv)
{
    long schedules = 0;

    if (argc != 2) {
        fprintf(stderr, "usage: sci_test <scenario>\n");
        return 2;
    }

    for (size_t i = 0; i < sizeof(g_scenarios) / sizeof(g_scenarios[0]); i++) {
        if (strcmp(argv[1], g_scenarios[i].Name)) {
            continue;
        }
        g_scenario = &g_scenarios[i];
        g_scenarioName = g_scenario->Name;
        g_mode = g_scenario->Mode;
        if (mtx_init(&g_state.WriteLock, mtx_plain) != thrd_success) {
            fprintf(stderr, "creating the write lock failed\n");
            return 1;
        }
        g_userStack = malloc(STACK_SIZE);
        g_fastStack = malloc(STACK_SIZE);
        if (g_userStack == NULL || g_fastStack == NULL) {
            fprintf(stderr, "allocating the stacks failed\n");
            return 1;
        }
        g_prefixLength = 0;
        do {
            __RunSchedule();
            schedules++;
        } while (__NextSchedule());
        printf("%s: %ld schedules passed\n", g_scenario->Name, schedules);
        return 0;
    }
    fprintf(stderr, "unknown scenario %s\n", argv[1]);
    return 2;
}
