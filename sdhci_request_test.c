/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Host test for the SDHCI request engine (request.c and recovery.c), the
 * interrupt handling (interrupt.c) and the worker (worker.c). The fakes of
 * every outside call are in sdhci_fake_host.inc.
 *
 * On top of them this file scripts the hardware:
 * - A plan per command write says which status bits the host raises and
 *   when, and what the response registers hold.
 * - Script events latch status bits, change other registers, or start and
 *   end a fast handler call that runs "on another CPU" at a chosen time.
 * - A command written while Execute Tuning is set is a tuning command. It
 *   goes to the tuning model of sdhci_fake_host.inc instead of a plan, and
 *   Buffer Read Ready is latched g_tuningBlockDelayUs later when its block
 *   arrives.
 * - __Run drives SDHCIWorkerRunOnce the way the worker loop would: it moves
 *   the fake clock to the next wake or script event, latches what is due,
 *   delivers the interrupt by calling the real fast handler with a fake
 *   function table, then runs the next step.
 */

#include "sdhci_fake_host.inc"

#define BUFFER_ADDRESS   0x20000000ULL
#define BLOCK_SIZE       512U
#define MAX_SCRIPT       64U
#define MAX_COMMANDS     8U
#define MAX_READS        256U
#define MAX_REPLIES      4U
#define MAX_TUNING       64U
#define RUN_LIMIT_US     10000000ULL

// Present state of a slot with a stable card and every line free and high.
#define PRESENT_IDLE (SDHCI_PRESENT_CARD_INSERTED | SDHCI_PRESENT_CARD_STABLE | \
                      SDHCI_PRESENT_WRITE_ENABLED | SDHCI_PRESENT_DAT_LEVEL_MASK | SDHCI_PRESENT_CMD_LEVEL)

#define CC SDHCI_INT_COMMAND_COMPLETE
#define TC SDHCI_INT_TRANSFER_COMPLETE
#define BRR SDHCI_INT_BUFFER_READ_READY
// Card detect bits. The PCI slot watches CR while a card is
// present and CI while none is.
#define CR SDHCI_INT_CARD_REMOVAL
#define CI SDHCI_INT_CARD_INSERTION

enum ScriptAction {
    // Latch Value into the interrupt status register (only enabled bits).
    ScriptStatus,
    // Store Value into the register at Offset with Width bytes.
    ScriptPoke,
    // A fast handler call starts on another CPU (Running goes up).
    ScriptHandlerEnter,
    // That call saves Value into Pending and returns (Running goes down).
    ScriptHandlerLeave
};

struct ScriptEvent {
    uint64_t          AtUs;
    enum ScriptAction Action;
    uint32_t          Offset;
    uint32_t          Width;
    uint32_t          Value;
    bool              Pending;
};

struct Reply {
    uint32_t DelayUs;
    uint32_t Status;
};

// What the fake host does after the Nth command write.
struct CommandPlan {
    struct Reply Replies[MAX_REPLIES];
    uint32_t     ReplyCount;
    uint32_t     Response[4];
};

struct ExpectedWrite {
    uint32_t Offset;
    uint32_t Width;
    uint32_t Value;
};

struct TestWork {
    SDWork_t Work;
    char     Name;
    uint32_t Runs;
    uint32_t RunsBeforeStop;
};

static SDHCIController_t  g_controller;
static struct ScriptEvent g_script[MAX_SCRIPT];
static uint32_t           g_scriptCount;
static struct CommandPlan g_plans[MAX_COMMANDS];
static uint32_t           g_commandCount;
static uint32_t           g_commandWords[MAX_COMMANDS];
static uint32_t           g_commandArguments[MAX_COMMANDS];
static uint64_t           g_commandTimes[MAX_COMMANDS];
static bool               g_deliverInterrupts;
static uint32_t           g_delayLimitHz;
static uint64_t           g_statusReads[MAX_READS];
static uint32_t           g_statusReadCount;
// Tuning commands: the command word, the block size word and the time of
// each write, and the delay of Buffer Read Ready after it.
static uint32_t           g_tuningWords[MAX_TUNING];
static uint32_t           g_tuningBlockWords[MAX_TUNING];
static uint64_t           g_tuningTimes[MAX_TUNING];
static uint32_t           g_tuningCount;
static uint32_t           g_tuningBlockDelayUs;
static struct DMASegment  g_segments[600];

static uint32_t           g_completions;
static SDRequest_t*       g_completed;
static SDResult_t         g_result;
static uint64_t           g_completedAtUs;
// Number of events recorded when the last request completed.
static uint32_t           g_completedEvent;
static bool               g_inSubmit;
static void             (*g_onComplete)(SDRequest_t* request);
static char               g_order[32];
static uint32_t           g_orderLength;
// Set while the test's Complete function runs.
static bool               g_inComplete;
// Re-tuning event model. g_retuneLatched is set when the host latches
// SDHCI_INT_RETUNING and cleared when a tuning starts (Execute Tuning).
// With g_retuneStaysSet the bit stays set in the status register until
// then, whatever is written to clear it, while its status enable bit is
// set. Without it, the bit is write-one-to-clear like the others.
static bool               g_retuneStaysSet;
static bool               g_retuneLatched;

// ---------------------------------------------------------------------------
// Scripted hardware
// ---------------------------------------------------------------------------

static void
__AddScript(
    _In_ uint64_t          atUs,
    _In_ enum ScriptAction action,
    _In_ uint32_t          offset,
    _In_ uint32_t          width,
    _In_ uint32_t          value)
{
    uint32_t kept = 0;
    uint32_t i;

    // Drop events that already happened, keeping the order of the rest.
    for (i = 0; i < g_scriptCount; i++) {
        if (g_script[i].Pending) {
            g_script[kept++] = g_script[i];
        }
    }
    g_scriptCount = kept;
    assert(g_scriptCount < MAX_SCRIPT);
    g_script[g_scriptCount++] = (struct ScriptEvent) { atUs, action, offset, width, value, true };
}

static void
__AddStatus(
    _In_ uint64_t atUs,
    _In_ uint32_t status)
{
    __AddScript(atUs, ScriptStatus, 0, 0, status);
}

static void
__AddPoke(
    _In_ uint64_t atUs,
    _In_ uint32_t offset,
    _In_ uint32_t width,
    _In_ uint32_t value)
{
    __AddScript(atUs, ScriptPoke, offset, width, value);
}

static void
__ApplyEvent(
    _In_ const struct ScriptEvent* event)
{
    SDHCIInterruptShared_t* shared = &g_controller.Interrupt.Shared;
    uint32_t                enabled;

    switch (event->Action) {
        case ScriptStatus:
            // The host latches only the bits the status enable register allows.
            enabled = __LoadRegister(SDHCI_INTERRUPT_ENABLE, 4);
            __StoreRegister(SDHCI_INTERRUPT_STATUS, 4,
                __LoadRegister(SDHCI_INTERRUPT_STATUS, 4) | (event->Value & enabled));
            if ((event->Value & enabled & SDHCI_INT_RETUNING) != 0) {
                g_retuneLatched = true;
            }
            break;
        case ScriptPoke:
            __StoreRegister(event->Offset, event->Width, event->Value);
            break;
        case ScriptHandlerEnter:
            atomic_fetch_add(&shared->Running, 1);
            break;
        case ScriptHandlerLeave:
            atomic_fetch_or(&shared->Pending, event->Value);
            atomic_fetch_sub(&shared->Running, 1);
            break;
    }
}

static void
__LatchDue(void)
{
    uint32_t i;

    for (i = 0; i < g_scriptCount; i++) {
        if (g_script[i].Pending && g_script[i].AtUs <= g_nowUs) {
            g_script[i].Pending = false;
            __ApplyEvent(&g_script[i]);
        }
    }
}

static uint64_t
__NextScriptUs(void)
{
    uint64_t next = SDHCI_WAKE_NEVER;
    uint32_t i;

    for (i = 0; i < g_scriptCount; i++) {
        if (g_script[i].Pending && g_script[i].AtUs < next) {
            next = g_script[i].AtUs;
        }
    }
    return next;
}

static void
__OnRead(
    _In_ uint32_t offset)
{
    __LatchDue();
    if (offset == SDHCI_INTERRUPT_STATUS) {
        assert(g_statusReadCount < MAX_READS);
        g_statusReads[g_statusReadCount++] = g_nowUs;
    }
}

// The re-tuning model after a register write: a tuning start ends the
// host's request, and a bit that stays set comes back after the fast
// handler's acknowledge. The worker never writes the bit to the status
// register.
static void
__ModelRetune(
    _In_ uint32_t offset,
    _In_ uint32_t value)
{
    if (offset == SDHCI_HOST_CONTROL2 && (value & SDHCI_HOST_CONTROL2_EXEC_TUNING) != 0) {
        g_retuneLatched = false;
    }
    if (g_retuneStaysSet && g_retuneLatched &&
        (__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) & SDHCI_INT_RETUNING) != 0) {
        __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, __LoadRegister(SDHCI_INTERRUPT_STATUS, 4) | SDHCI_INT_RETUNING);
    }
}

static void
__OnWrite(
    _In_ uint32_t offset,
    _In_ uint32_t width,
    _In_ uint32_t value)
{
    const struct CommandPlan* plan;
    uint32_t                  i;

    __ModelRetune(offset, value);

    // The upper half of a 32-bit write at 0x0C, or a 16-bit write at 0x0E,
    // starts a command.
    if (!(offset == SDHCI_TRANSFER_MODE_COMMAND && width == 4) && !(offset == SDHCI_COMMAND && width == 2)) {
        return;
    }

    // A tuning command raises Buffer Read Ready when its block arrives, and
    // nothing else (see SDHCI_INT_TUNING_BLOCK).
    if ((__LoadRegister(SDHCI_HOST_CONTROL2, 2) & SDHCI_HOST_CONTROL2_EXEC_TUNING) != 0) {
        assert(width == 4 && g_tuningCount < MAX_TUNING);
        g_tuningWords[g_tuningCount] = value;
        g_tuningBlockWords[g_tuningCount] = __LoadRegister(SDHCI_BLOCK_SIZE_COUNT, 4);
        g_tuningTimes[g_tuningCount] = g_nowUs;
        g_tuningCount++;
        if (__TuningCommandWritten()) {
            __AddStatus(g_nowUs + g_tuningBlockDelayUs, BRR);
        }
        return;
    }
    assert(g_commandCount < MAX_COMMANDS);
    plan = &g_plans[g_commandCount];
    g_commandWords[g_commandCount] = width == 4 ? value : value << SDHCI_COMMAND_WORD_SHIFT;
    g_commandArguments[g_commandCount] = __LoadRegister(SDHCI_ARGUMENT, 4);
    g_commandTimes[g_commandCount] = g_nowUs;
    for (i = 0; i < SDHCI_RESPONSE_COUNT; i++) {
        __StoreRegister(SDHCI_RESPONSE(i), 4, plan->Response[i]);
    }
    for (i = 0; i < plan->ReplyCount; i++) {
        __AddStatus(g_nowUs + plan->Replies[i].DelayUs, plan->Replies[i].Status);
    }
    g_commandCount++;
}

static void
__OnLineReset(void)
{
    uint32_t i;

    // A line reset aborts the command, so its later replies never come.
    for (i = 0; i < g_scriptCount; i++) {
        if (g_script[i].Action == ScriptStatus) {
            g_script[i].Pending = false;
        }
    }
}

static void
__Plan(
    _In_ uint32_t command,
    _In_ uint32_t delayUs,
    _In_ uint32_t status)
{
    struct CommandPlan* plan = &g_plans[command];

    assert(plan->ReplyCount < MAX_REPLIES);
    plan->Replies[plan->ReplyCount++] = (struct Reply) { delayUs, status };
}

static void
__PlanResponse(
    _In_ uint32_t command,
    _In_ uint32_t word0,
    _In_ uint32_t word1,
    _In_ uint32_t word2,
    _In_ uint32_t word3)
{
    g_plans[command].Response[0] = word0;
    g_plans[command].Response[1] = word1;
    g_plans[command].Response[2] = word2;
    g_plans[command].Response[3] = word3;
}

// ---------------------------------------------------------------------------
// Fast handler function table
// ---------------------------------------------------------------------------

static size_t
__FastRead(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      length)
{
    uint32_t value;

    assert(ioSpace == &g_controller.Registers);
    assert(length == 4);
    value = __LoadRegister((uint32_t)offset, 4);
    __Record(EventFastRead, (uint32_t)offset, 4, value);
    return value;
}

static oserr_t
__FastWrite(
    _In_ DeviceIo_t* ioSpace,
    _In_ size_t      offset,
    _In_ size_t      value,
    _In_ size_t      length)
{
    assert(ioSpace == &g_controller.Registers);
    assert(length == 4);
    __Record(EventFastWrite, (uint32_t)offset, 4, (uint32_t)value);
    if (!__StoreStatusWrite((uint32_t)offset, 4, (uint32_t)value)) {
        __StoreRegister((uint32_t)offset, 4, (uint32_t)value);
    }
    __ModelRetune((uint32_t)offset, (uint32_t)value);
    return OS_EOK;
}

// What the fake EventSignal returns. The kernel returns OS_EINCOMPLETE when
// it raised the event counter and OS_EOK when it was already raised.
static oserr_t g_signalResult = OS_EOK;

static oserr_t
__FastSignal(
    _In_ uuid_t handle)
{
    assert(handle == EVENT_DESCRIPTOR);
    __Record(EventSignal, 0, 0, 0);
    g_signals++;
    return g_signalResult;
}

static void
__FastTrace(
    _In_ const char* format, ...)
{
    (void)format;
}

static InterruptFunctionTable_t g_functionTable = {
    .ReadIoSpace = __FastRead,
    .WriteIoSpace = __FastWrite,
    .EventSignal = __FastSignal,
    .Trace = __FastTrace
};

static irqstatus_t
__CallFastHandler(void)
{
    assert(g_handlerResources.Handler == SDHCIFastInterrupt);
    return g_handlerResources.Handler(&g_functionTable, &g_handlerResources);
}

static void
__DeliverInterrupt(void)
{
    uint32_t asserted;

    // The line is up while an enabled status bit is set.
    asserted = __LoadRegister(SDHCI_INTERRUPT_STATUS, 4) & __LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4);
    if (!g_deliverInterrupts || !g_interruptEnabled || asserted == 0) {
        return;
    }
    if (__CallFastHandler() == IRQSTATUS_HANDLED) {
        SDHCIInterruptDeferred(&g_controller);
    }
}

// ---------------------------------------------------------------------------
// Worker driving
// ---------------------------------------------------------------------------

static SDHCIWake_t
__Step(void)
{
    SDHCIWake_t wake;

    __LatchDue();
    __DeliverInterrupt();
    SDHCIWorkerRunOnce(&g_controller, &wake);
    return wake;
}

static void
__Run(void)
{
    uint64_t    limit = g_nowUs + RUN_LIMIT_US;
    uint64_t    next;
    SDHCIWake_t wake;

    // Like the worker loop: step, then wait for the wake or for the next
    // thing the hardware does, whichever comes first.
    for (;;) {
        wake = __Step();
        if (g_controller.Request.Active == NULL && g_controller.Worker.Work == NULL &&
            !SDHCIEventPending(&g_controller)) {
            return;
        }
        next = wake.AtUs;
        if (__NextScriptUs() < next) {
            next = __NextScriptUs();
        }
        assert(next != SDHCI_WAKE_NEVER);
        if (next > g_nowUs) {
            g_nowUs = next;
        }
        assert(g_nowUs < limit);
    }
}

static void
__Complete(
    _In_ SDRequest_t* request)
{
    // Complete runs on the worker, outside Submit and outside the lock.
    assert(!g_inSubmit);
    assert(g_lockDepth == 0);
    assert(g_controller.Request.Active == NULL);
    g_inComplete = true;
    g_completions++;
    g_completed = request;
    g_result = request->Result;
    g_completedAtUs = g_nowUs;
    g_completedEvent = g_eventCount;
    if (g_onComplete != NULL) {
        g_onComplete(request);
    }
    g_inComplete = false;
}

static oserr_t
__Submit(
    _In_ SDRequest_t* request)
{
    oserr_t status;

    g_inSubmit = true;
    status = g_controller.Host.Operations->Submit(&g_controller.Host, request);
    g_inSubmit = false;
    return status;
}

static oserr_t
__Stop(
    _In_ SDRequest_t* request)
{
    return g_controller.Host.Operations->Stop(&g_controller.Host, request);
}

static SDRequest_t
__Command(
    _In_ uint8_t             opcode,
    _In_ uint32_t            argument,
    _In_ enum SDResponseType responseType)
{
    SDRequest_t request;

    memset(&request, 0, sizeof(request));
    request.Opcode = opcode;
    request.Argument = argument;
    request.ResponseType = responseType;
    request.CommandTimeoutUs = 1000;
    request.DataTimeoutUs = SDResponseHasBusy(responseType) ? 5000 : 0;
    request.Complete = __Complete;
    return request;
}

static SDRequest_t
__Data(
    _In_ uint8_t              opcode,
    _In_ enum SDDataDirection direction,
    _In_ uint32_t             blocks,
    _In_ enum SDStopPolicy    stopPolicy)
{
    SDRequest_t request = __Command(opcode, 0x1000, SDResponseR1);

    request.Direction = direction;
    request.StopPolicy = stopPolicy;
    request.BlockSize = BLOCK_SIZE;
    request.BlockCount = blocks;
    request.DataTimeoutUs = 100000;
    g_segments[0] = (struct DMASegment) { BUFFER_ADDRESS, (uint64_t)BLOCK_SIZE * blocks };
    request.Data.Segments = g_segments;
    request.Data.SegmentCount = 1;
    request.Data.Length = (uint64_t)BLOCK_SIZE * blocks;
    return request;
}

static uint32_t
__TestWriteDelayUs(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           cardClockHz)
{
    // Like BCM2711: a delay at or below the limit, the stopped clock included.
    (void)controller;
    return g_delayLimitHz != 0 && cardClockHz <= g_delayLimitHz ? 10U : 0U;
}

static void
__ResetTest(void)
{
    memset(g_script, 0, sizeof(g_script));
    g_scriptCount = 0;
    memset(g_plans, 0, sizeof(g_plans));
    g_commandCount = 0;
    g_deliverInterrupts = true;
    g_delayLimitHz = 0;
    g_statusReadCount = 0;
    g_tuningCount = 0;
    g_tuningBlockDelayUs = 20;
    g_completions = 0;
    g_completed = NULL;
    // Line resets finish at once unless a case asks otherwise, so the
    // completion times below are exact.
    g_lineResetBusyReads = 0;
    memset(&g_result, 0, sizeof(g_result));
    g_completedAtUs = 0;
    g_inSubmit = false;
    g_inComplete = false;
    g_onComplete = NULL;
    memset(g_order, 0, sizeof(g_order));
    g_orderLength = 0;
    g_retuneStaysSet = false;
    g_retuneLatched = false;
}

// Every SDHCI_SLOT_* bit, and the bits the test slot keeps from the PCI
// slot's board values. SDHCI_BOARD_MMC_HS200 and SDHCI_BOARD_MMC_HS400_ES in
// g_boardFlags are added, as the PCI slot never sets them. The set leaves
// out SDHCI_BOARD_SIGNAL_SWITCH, which the PCI slot sets, so a test slot
// lists one signaling voltage unless the test adds the flag.
#define BOARD_FLAGS_ALL (SDHCI_BOARD_CARD_DETECT | SDHCI_BOARD_WRITE_PROTECT)
static uint32_t g_boardFlags;

static oserr_t
__DescribeTestBoard(
    _In_  SDHCIController_t*         controller,
    _In_  const SDHCICapabilities_t* capabilities,
    _Out_ SDHCIBoardValues_t*         valuesOut)
{
    oserr_t status;

    status = g_sdhciPciBoard.DescribeBoard(controller, capabilities, valuesOut);
    valuesOut->Flags &= g_boardFlags;
    valuesOut->Flags |= g_boardFlags & (SDHCI_BOARD_MMC_HS200 | SDHCI_BOARD_MMC_HS400_ES);
    return status;
}

static void
__PrepareWith(
    _In_ uint32_t capabilities,
    _In_ uint32_t boardFlags)
{
    __DefaultHost();
    __SetHost(SDHCI_SPEC_300, capabilities);
    __ResetTest();
    g_variant.WriteDelayUs = __TestWriteDelayUs;
    g_boardFlags = boardFlags;
    g_board.DescribeBoard = __DescribeTestBoard;
    __Prepare(&g_controller);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
}

static void
__PrepareOnly(
    _In_ uint32_t capabilities)
{
    __PrepareWith(capabilities, BOARD_FLAGS_ALL);
}

static void
__StartPrepared(void)
{
    assert(SDHCIControllerStart(&g_controller, EVENT_DESCRIPTOR) == OS_EOK);
    g_onRead = __OnRead;
    g_onWrite = __OnWrite;
    g_onLineReset = __OnLineReset;
}

static void
__SetupWith(
    _In_ uint32_t capabilities)
{
    __PrepareOnly(capabilities);
    __StartPrepared();
}

static void
__Setup(void)
{
    __SetupWith(__DefaultCapabilities());
}

// A host like BCM2711: no card detect, so polling never meets a card detect
// bit in the signal enable register.
static void
__SetupWithoutCardDetect(void)
{
    __PrepareWith(__DefaultCapabilities(), BOARD_FLAGS_ALL & ~SDHCI_BOARD_CARD_DETECT);
    __StartPrepared();
}

static void
__Teardown(void)
{
    assert(g_controller.Request.Active == NULL);
    assert(SDHCIWorkerStop(&g_controller) == OS_EOK);
    __DestroyAll(&g_controller);
}

static void
__ExpectWrites(
    _In_ uint32_t                    start,
    _In_ const struct ExpectedWrite* expected,
    _In_ uint32_t                    count)
{
    uint32_t found = 0;
    uint32_t i;

    // Exactly these writes, in this order, with these widths and values.
    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind != EventWrite) {
            continue;
        }
        assert(found < count);
        assert(g_events[i].Offset == expected[found].Offset);
        assert(g_events[i].Width == expected[found].Width);
        assert(g_events[i].Value == expected[found].Value);
        found++;
    }
    assert(found == count);
}

static uint32_t
__WritesSince(
    _In_ uint32_t start)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = start; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventWrite) {
            count++;
        }
    }
    return count;
}

static int
__FindInterruptCall(
    _In_ enum InterruptCall call)
{
    uint32_t i;

    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventInterrupt && g_events[i].Offset == (uint32_t)call) {
            return (int)i;
        }
    }
    return -1;
}

static uint32_t
__CommandOf(
    _In_ uint32_t index)
{
    return g_commandWords[index] >> SDHCI_COMMAND_WORD_SHIFT;
}

static uint32_t
__ModeOf(
    _In_ uint32_t index)
{
    return g_commandWords[index] & 0xFFFFU;
}

static void
__ExpectResult(
    _In_ oserr_t  status,
    _In_ uint32_t transportErrors)
{
    assert(g_completions == 1);
    assert(g_result.Status == status);
    assert(g_result.TransportErrors == transportErrors);
}

static void
__Note(
    _In_ char name)
{
    assert(g_orderLength + 1 < sizeof(g_order));
    g_order[g_orderLength++] = name;
}

// ---------------------------------------------------------------------------
// Submit checks
// ---------------------------------------------------------------------------

static void
__ExpectRejected(
    _In_ SDRequest_t* request,
    _In_ oserr_t      expected)
{
    uint32_t mark = g_eventCount;
    uint32_t completions = g_completions;

    assert(__Submit(request) == expected);
    assert(__WritesSince(mark) == 0);
    assert(g_controller.Request.Active != request);
    assert(g_completions == completions);
}

static void
__TestSubmitChecks(void)
{
    SDRequest_t request;
    SDRequest_t other;
    uint32_t    i;
    uint32_t    mark;

    __Setup();

    // Every field outside the contract or the limits.
    request = __Command(13, 0, SDResponseR1); request.Complete = NULL; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Command(64, 0, SDResponseR1); __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Command(13, 0, (enum SDResponseType)9); __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Command(13, 0, SDResponseR1); request.Direction = (enum SDDataDirection)5;
    __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Command(13, 0, SDResponseR1); request.StopPolicy = (enum SDStopPolicy)5;
    __ExpectRejected(&request, OS_EINVALPARAMS);
    // A tuning request: this host lists no timing that needs tuning, so it
    // refuses the request by name (__TestTuningRefused has the others).
    request = __Command(21, 0, SDResponseR1);
    request.Direction = SDDataTuning;
    request.BlockSize = 128;
    request.BlockCount = 1;
    request.DataTimeoutUs = 150000;
    __ExpectRejected(&request, OS_EINVALPARAMS);
    assert(strstr(g_log, "CMD21 refused: tuning request, and this host lists no timing that needs tuning") != NULL);
    request = __Command(13, 0, SDResponseR1); request.CommandTimeoutUs = 0; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Command(13, 0, SDResponseR1); request.BlockSize = 512; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Command(13, 0, SDResponseR1); request.Data.Length = 512; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Command(13, 0, SDResponseR1); request.StopPolicy = SDStopCmd12; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Command(7, 0, SDResponseR1b); request.DataTimeoutUs = 0; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(17, SDDataRead, 1, SDStopNone); request.DataTimeoutUs = 0; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(17, SDDataRead, 1, SDStopNone); request.BlockSize = 0; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(17, SDDataRead, 1, SDStopNone); request.BlockSize = 1024; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(18, SDDataRead, 1, SDStopCmd12); request.BlockCount = 0; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(18, SDDataRead, 1, SDStopCmd12); request.BlockCount = 65536; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(17, SDDataRead, 1, SDStopNone); request.Data.Segments = NULL; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(17, SDDataRead, 1, SDStopNone); request.Data.SegmentCount = 0; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(17, SDDataRead, 1, SDStopNone); request.Data.Length = 1024; __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(18, SDDataRead, 2, SDStopNone); __ExpectRejected(&request, OS_EINVALPARAMS);

    // The ADMA build rejects a misaligned segment and more segments than
    // the table holds (513 entries in a 4 KiB 32-bit table is one too many).
    request = __Data(17, SDDataRead, 1, SDStopNone);
    g_segments[0].Address = BUFFER_ADDRESS + 2;
    __ExpectRejected(&request, OS_EINVALPARAMS);
    request = __Data(18, SDDataRead, 513, SDStopCmd12);
    request.BlockSize = 4;
    request.Data.Length = 513 * 4;
    request.Data.SegmentCount = 513;
    for (i = 0; i < 513; i++) {
        g_segments[i] = (struct DMASegment) { BUFFER_ADDRESS + i * 8, 4 };
    }
    __ExpectRejected(&request, OS_EINVALPARAMS);
    assert(strstr(g_log, "building the ADMA table") != NULL);

    // A host that needs Auto CMD12 rejects an explicit stop.
    g_controller.Host.Limits.Flags |= SD_HOST_FLAG_AUTO_CMD12_REQUIRED;
    request = __Data(18, SDDataRead, 2, SDStopCmd12);
    __ExpectRejected(&request, OS_EINVALPARAMS);
    g_controller.Host.Limits.Flags &= ~SD_HOST_FLAG_AUTO_CMD12_REQUIRED;

    // No card in a slot with card detect.
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE & ~SDHCI_PRESENT_CARD_INSERTED);
    request = __Command(13, 0, SDResponseR1);
    __ExpectRejected(&request, OS_ENOENT);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);

    // A failed controller.
    g_controller.Health = SDHCIHealthFailed;
    __ExpectRejected(&request, OS_EDEVFAULT);
    g_controller.Health = SDHCIHealthWorking;

    // An accepted request writes no register and does not complete inside
    // Submit. A second one is busy.
    mark = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    assert(__WritesSince(mark) == 0 && g_completions == 0);
    other = __Command(13, 0, SDResponseR1);
    __ExpectRejected(&other, OS_EBUSY);
    __Plan(0, 100, CC);
    __Run();
    __ExpectResult(OS_EOK, 0);
    __Teardown();

    // A controller whose interrupt is not set up.
    __PrepareOnly(__DefaultCapabilities());
    request = __Command(13, 0, SDResponseR1);
    __ExpectRejected(&request, OS_EINVALPARAMS);
    __Teardown();
    printf("SDHCI submit checks passed\n");
}

// ---------------------------------------------------------------------------
// Programming order and command encoding
// ---------------------------------------------------------------------------

static void
__TestProgrammingOrder(void)
{
    SDRequest_t      request;
    SDHCIAdmaEntry_t entry;
    uint32_t         table;
    uint32_t         mark;

    // A command without data: clear stale status, arm, argument, then the
    // combined transfer mode and command write. The card removal bit stays
    // in the signal enable register the whole time.
    __Setup();
    request = __Command(13, 0x12340000, SDResponseR1);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    mark = g_eventCount;
    __Run();
    {
        // The fast handler acknowledges command complete with its own write
        // (a fast write, not in this list). The fence at the end switches
        // signals off and clears the status.
        const struct ExpectedWrite expected[] = {
            { SDHCI_INTERRUPT_STATUS, 4, SDHCI_INT_HANDLED },
            { SDHCI_INTERRUPT_SIGNAL, 4, SDHCI_INT_HANDLED | CR },
            { SDHCI_ARGUMENT, 4, 0x12340000 },
            { SDHCI_TRANSFER_MODE_COMMAND, 4, 0x0D1AU << 16 },
            { SDHCI_INTERRUPT_SIGNAL, 4, CR },
            { SDHCI_INTERRUPT_STATUS, 4, SDHCI_INT_HANDLED }
        };
        __ExpectWrites(mark, expected, 6);
        assert(__Find(EventFastWrite, SDHCI_INTERRUPT_STATUS, CC, mark) > 0);
    }
    __ExpectResult(OS_EOK, 0);
    assert(g_result.HardwareStopped && g_result.ConfirmedBytes == 0);
    __Teardown();

    // A single-block read: the descriptor table is built in Submit, then the
    // ADMA address, timeout, block size and count, argument, command.
    __Setup();
    table = (uint32_t)g_controller.Dma.Table.DeviceAddress;
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 100, CC);
    __Plan(0, 400, TC);
    assert(__Submit(&request) == OS_EOK);
    assert(g_controller.Dma.Table.EntryCount == 1);
    assert(SDHCIAdmaTableReadEntry(&g_controller.Dma.Table, 0, &entry) == OS_EOK);
    assert(entry.Address == BUFFER_ADDRESS && entry.LengthField == BLOCK_SIZE);
    assert(entry.Attributes == (SDHCI_ADMA_ATTRIBUTE_VALID | SDHCI_ADMA_ATTRIBUTE_END | SDHCI_ADMA_ACTION_TRANSFER));
    mark = g_eventCount;
    assert(__Step().AtUs != SDHCI_WAKE_NEVER);
    {
        const struct ExpectedWrite expected[] = {
            { SDHCI_INTERRUPT_STATUS, 4, SDHCI_INT_HANDLED },
            { SDHCI_INTERRUPT_SIGNAL, 4, SDHCI_INT_HANDLED | CR },
            { SDHCI_ADMA_ADDRESS, 4, table },
            { SDHCI_TIMEOUT_CONTROL, 1, SDHCI_TIMEOUT_VALUE_MAXIMUM },
            { SDHCI_BLOCK_SIZE_COUNT, 4, BLOCK_SIZE | (1U << 16) },
            { SDHCI_ARGUMENT, 4, 0x1000 },
            { SDHCI_TRANSFER_MODE_COMMAND, 4, (0x113AU << 16) | 0x0011U }
        };
        __ExpectWrites(mark, expected, 7);
    }
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_result.ConfirmedBytes == BLOCK_SIZE && g_result.HardwareStopped);
    __Teardown();

    // An eight-block write with Auto CMD12: no read bit, block count and
    // multiple blocks set, Auto CMD12 selected.
    __Setup();
    request = __Data(25, SDDataWrite, 8, SDStopAutoCmd12);
    __Plan(0, 100, CC);
    __Plan(0, 900, TC);
    assert(__Submit(&request) == OS_EOK);
    mark = g_eventCount;
    __Run();
    assert(__Find(EventWrite, SDHCI_BLOCK_SIZE_COUNT, BLOCK_SIZE | (8U << 16), mark) > 0);
    assert(g_commandWords[0] == ((0x193AU << 16) | 0x0027U));
    assert(g_commandCount == 1);
    __ExpectResult(OS_EOK, 0);
    assert(g_result.ConfirmedBytes == 8 * BLOCK_SIZE);
    __Teardown();

    // The 64-bit format writes the high address word before the low word.
    __SetupWith(__DefaultCapabilities() | SDHCI_CAPS_64BIT_V3);
    assert(g_controller.Dma.Format == SDHCIAdmaFormat64);
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 100, CC | TC);
    assert(__Submit(&request) == OS_EOK);
    mark = g_eventCount;
    __Run();
    assert(__Find(EventWrite, SDHCI_ADMA_ADDRESS_HIGH, 0, mark) > 0);
    assert(__Find(EventWrite, SDHCI_ADMA_ADDRESS_HIGH, 0, mark) <
           __Find(EventWrite, SDHCI_ADMA_ADDRESS, (uint32_t)g_controller.Dma.Table.DeviceAddress, mark));
    __ExpectResult(OS_EOK, 0);
    __Teardown();
    printf("SDHCI programming order passed\n");
}

static void
__TestCommandEncoding(void)
{
    struct {
        uint8_t             Opcode;
        enum SDResponseType Type;
        uint32_t            Bits;
    } cases[] = {
        { 0,  SDResponseNone, 0x0000 },
        { 13, SDResponseR1,   0x0D1A },
        { 7,  SDResponseR1b,  0x071B },
        { 2,  SDResponseR2,   0x0209 },
        { 41, SDResponseR3,   0x2902 },
        { 3,  SDResponseR6,   0x031A },
        { 8,  SDResponseR7,   0x081A },
        // A CMD12 the card layer sends itself also gets the abort type.
        { 12, SDResponseR1b,  0x0CDB }
    };
    SDRequest_t request;
    uint32_t    i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __Setup();
        request = __Command(cases[i].Opcode, 0, cases[i].Type);
        __Plan(0, 100, SDResponseHasBusy(cases[i].Type) ? (CC | TC) : CC);
        assert(__Submit(&request) == OS_EOK);
        __Run();
        assert(__CommandOf(0) == cases[i].Bits && __ModeOf(0) == 0);
        __ExpectResult(OS_EOK, 0);
        __Teardown();
    }
    printf("SDHCI command encoding passed\n");
}

// ---------------------------------------------------------------------------
// Completion
// ---------------------------------------------------------------------------

static void
__RunRead(
    _In_ uint32_t first,
    _In_ uint32_t firstDelayUs,
    _In_ uint32_t second,
    _In_ uint32_t secondDelayUs)
{
    SDRequest_t request;

    __Setup();
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, firstDelayUs, first);
    if (second != 0) {
        __Plan(0, secondDelayUs, second);
    }
    assert(__Submit(&request) == OS_EOK);
    __Run();
}

static void
__TestCompletion(void)
{
    SDRequest_t request;
    uint64_t    start;

    // Command and transfer complete in either order and together.
    __RunRead(CC, 100, TC, 300);
    __ExpectResult(OS_EOK, 0);
    assert(g_result.ConfirmedBytes == BLOCK_SIZE && g_result.HardwareStopped);
    __Teardown();
    __RunRead(TC, 100, CC, 300);
    __ExpectResult(OS_EOK, 0);
    assert(g_completedAtUs >= g_commandTimes[0] + 300);
    __Teardown();
    __RunRead(CC | TC, 100, 0, 0);
    __ExpectResult(OS_EOK, 0);
    __Teardown();

    // An error in the same snapshot as success wins, in either phase.
    __RunRead(CC | TC | SDHCI_INT_DATA_CRC, 100, 0, 0);
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_DATA_CRC);
    assert(g_result.ConfirmedBytes == 0 && g_result.HardwareStopped);
    __Teardown();
    __RunRead(CC, 100, TC | SDHCI_INT_DATA_CRC, 300);
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_DATA_CRC);
    assert(g_result.ConfirmedBytes == 0);
    __Teardown();
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC | SDHCI_INT_COMMAND_CRC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_COMMAND_CRC);
    __Teardown();

    // R1b waits for busy release after the response.
    __Setup();
    request = __Command(7, 0x10000, SDResponseR1b);
    __Plan(0, 100, CC);
    __Plan(0, 2500, TC);
    assert(__Submit(&request) == OS_EOK);
    start = g_nowUs;
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_completedAtUs == start + 2500);
    __Teardown();

    // Busy that never ends: the data deadline counts from the response, and
    // DAT0 held low makes it a busy timeout.
    __Setup();
    request = __Command(7, 0x10000, SDResponseR1b);
    __Plan(0, 100, CC);
    __AddPoke(g_nowUs + 100, SDHCI_PRESENT_STATE, 4, PRESENT_IDLE & ~SDHCI_PRESENT_DAT0_LEVEL);
    assert(__Submit(&request) == OS_EOK);
    start = g_nowUs;
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_BUSY_TIMEOUT);
    assert(g_completedAtUs == start + 100 + request.DataTimeoutUs);
    __Teardown();

    // The hardware data timeout on a command without data is a busy timeout.
    __Setup();
    request = __Command(7, 0x10000, SDResponseR1b);
    __Plan(0, 100, CC);
    __Plan(0, 300, SDHCI_INT_DATA_TIMEOUT);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_BUSY_TIMEOUT);
    __Teardown();
    printf("SDHCI completion passed\n");
}

static void
__TestResponses(void)
{
    SDRequest_t request;

    // 48-bit: response register 0 is the card status, the rest is zero.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    request.CardErrorMask = 0xFFF90008U;
    __PlanResponse(0, 0x80000900U, 0x11111111U, 0x22222222U, 0x33333333U);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_result.Response[0] == 0x80000900U);
    assert(g_result.Response[1] == 0 && g_result.Response[2] == 0 && g_result.Response[3] == 0);
    assert(g_result.CardErrors == 0x80000000U);
    __Teardown();

    // R3 carries the OCR. The card error mask does not apply.
    __Setup();
    request = __Command(41, 0x40300000, SDResponseR3);
    request.CardErrorMask = 0xFFFFFFFFU;
    __PlanResponse(0, 0xC0FF8000U, 0, 0, 0);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    assert(g_result.Response[0] == 0xC0FF8000U && g_result.CardErrors == 0);
    __Teardown();

    // R2: the registers hold card bits 127:8 in bits 119:0. Normalized, the
    // value is shifted up by 8 and stored with bits 127:96 first.
    __Setup();
    request = __Command(2, 0, SDResponseR2);
    request.CardErrorMask = 0xFFFFFFFFU;
    __PlanResponse(0, 0x11223344U, 0x55667788U, 0x99AABBCCU, 0x00DDEEFFU);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_result.Response[0] == 0xDDEEFF99U);
    assert(g_result.Response[1] == 0xAABBCC55U);
    assert(g_result.Response[2] == 0x66778811U);
    assert(g_result.Response[3] == 0x22334400U);
    assert(SDResponseBits(g_result.Response, 120, 8) == 0xDDU);
    assert(SDResponseBits(g_result.Response, 8, 8) == 0x44U);
    assert(g_result.CardErrors == 0);
    __Teardown();
    printf("SDHCI responses passed\n");
}

// ---------------------------------------------------------------------------
// Stop commands
// ---------------------------------------------------------------------------

static void
__TestAutoCmd12(void)
{
    SDRequest_t request;
    uint32_t    mark;

    // Its response comes from response register 3.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopAutoCmd12);
    request.CardErrorMask = 0x80000000U;
    __PlanResponse(0, 0x900, 0, 0, 0x80000900U);
    __Plan(0, 100, CC);
    __Plan(0, 600, TC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(__ModeOf(0) == 0x0037U && g_commandCount == 1);
    assert(g_result.StopResponse == 0x80000900U && g_result.CardErrors == 0x80000000U);
    assert(g_result.StopStatus == OS_EOK && g_result.ConfirmedBytes == 4 * BLOCK_SIZE);
    __Teardown();

    // An Auto CMD12 timeout: stop status from the Auto CMD status register,
    // line reset, then an explicit CMD12 since the card may still send.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopAutoCmd12);
    __Plan(0, 100, CC);
    __AddPoke(g_nowUs + 600, SDHCI_AUTO_CMD_STATUS, 2, SDHCI_AUTO_CMD_TIMEOUT);
    __Plan(0, 600, SDHCI_INT_AUTO_CMD);
    __PlanResponse(1, 0x900, 0, 0, 0);
    __Plan(1, 50, CC);
    __Plan(1, 200, TC);
    assert(__Submit(&request) == OS_EOK);
    mark = g_eventCount;
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_STOP);
    assert(g_result.StopStatus == OS_ETIMEOUT && g_result.HardwareStopped);
    assert(g_result.ConfirmedBytes == 0);
    assert(g_commandCount == 2 && __CommandOf(1) == 0x0CDBU && g_commandArguments[1] == 0);
    assert(__Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_COMMAND | SDHCI_RESET_DATA, mark) > 0);
    assert(g_result.StopResponse == 0x900);
    __Teardown();

    // CRC, end bit, index and not executed are faults.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopAutoCmd12);
    __Plan(0, 100, CC);
    __AddPoke(g_nowUs + 600, SDHCI_AUTO_CMD_STATUS, 2, SDHCI_AUTO_CMD_CRC);
    __Plan(0, 600, SDHCI_INT_AUTO_CMD);
    __Plan(1, 50, CC | TC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_STOP);
    assert(g_result.StopStatus == OS_EDEVFAULT);
    __Teardown();
    printf("SDHCI Auto CMD12 passed\n");
}

static void
__TestExplicitStop(void)
{
    SDRequest_t request;

    // CMD12 after the data phase: abort type, R1b, argument 0, no transfer
    // mode, and it does not wait for data inhibit.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    request.CardErrorMask = 0x00080000U;
    __Plan(0, 100, CC);
    __Plan(0, 700, TC);
    __AddPoke(g_nowUs + 700, SDHCI_PRESENT_STATE, 4, PRESENT_IDLE | SDHCI_PRESENT_DATA_INHIBIT);
    __PlanResponse(1, 0x00080900U, 0, 0, 0);
    __Plan(1, 50, CC);
    __Plan(1, 150, TC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(__ModeOf(0) == 0x0033U);
    assert(g_commandCount == 2 && __CommandOf(1) == 0x0CDBU && __ModeOf(1) == 0 && g_commandArguments[1] == 0);
    assert(g_commandTimes[1] == g_commandTimes[0] + 700);
    assert(g_result.StopResponse == 0x00080900U && g_result.CardErrors == 0x00080000U);
    assert(g_result.ConfirmedBytes == 4 * BLOCK_SIZE && g_result.HardwareStopped);
    __Teardown();

    // The CMD12 fails on its own: a read keeps its confirmed bytes, because
    // transfer complete put them in memory.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    __Plan(0, 100, CC | TC);
    __Plan(1, 50, SDHCI_INT_COMMAND_TIMEOUT);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_STOP);
    assert(g_result.StopStatus == OS_ETIMEOUT && g_result.HardwareStopped);
    assert(g_result.ConfirmedBytes == 4 * BLOCK_SIZE && g_commandCount == 2);
    __Teardown();

    // The same for a write confirms nothing: the card may not have stored it.
    __Setup();
    request = __Data(25, SDDataWrite, 4, SDStopCmd12);
    __Plan(0, 100, CC | TC);
    __Plan(1, 50, CC | SDHCI_INT_COMMAND_CRC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_STOP);
    assert(g_result.ConfirmedBytes == 0 && g_result.HardwareStopped);
    __Teardown();

    // A data error: the hardware sent no CMD12, so the engine does.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    __Plan(0, 100, CC);
    __Plan(0, 400, SDHCI_INT_DATA_CRC);
    __PlanResponse(1, 0x00000B00U, 0, 0, 0);
    __Plan(1, 50, CC | TC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_DATA_CRC);
    assert(g_commandCount == 2 && __CommandOf(1) == 0x0CDBU);
    assert(g_result.StopStatus == OS_EOK && g_result.StopResponse == 0x00000B00U);
    assert(g_result.ConfirmedBytes == 0 && g_result.HardwareStopped);
    __Teardown();

    // A single block ends by itself, no CMD12 after its error.
    __RunRead(CC, 100, SDHCI_INT_DATA_END_BIT, 300);
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_DATA_END_BIT);
    assert(g_commandCount == 1);
    __Teardown();
    printf("SDHCI explicit stop passed\n");
}

// ---------------------------------------------------------------------------
// Errors and recovery
// ---------------------------------------------------------------------------

// The system log keeps at most 128 characters of a line, the end of string
// included.
#define SYSTEM_LOG_LINE_LIMIT 127U

static void
__ExpectLinesFit(void)
{
    const char* line = g_log;
    const char* end;

    while (*line != '\0') {
        end = strchr(line, '\n');
        assert(end != NULL);
        if ((size_t)(end - line) > SYSTEM_LOG_LINE_LIMIT) {
            fprintf(stderr, "log line too long: %.*s\n", (int)(end - line), line);
        }
        assert((size_t)(end - line) <= SYSTEM_LOG_LINE_LIMIT);
        line = end + 1;
    }
}

static void
__TestErrorMapping(void)
{
    struct {
        uint32_t Bits;
        bool     Data;
        oserr_t  Status;
        uint32_t Transport;
    } cases[] = {
        { SDHCI_INT_COMMAND_TIMEOUT, false, OS_ETIMEOUT, SD_TRANSPORT_COMMAND_TIMEOUT },
        { SDHCI_INT_COMMAND_CRC, false, OS_EDEVFAULT, SD_TRANSPORT_COMMAND_CRC },
        { SDHCI_INT_COMMAND_END_BIT, false, OS_EDEVFAULT, SD_TRANSPORT_COMMAND_END_BIT },
        { SDHCI_INT_COMMAND_INDEX, false, OS_EDEVFAULT, SD_TRANSPORT_COMMAND_INDEX },
        { SDHCI_INT_COMMAND_TIMEOUT | SDHCI_INT_COMMAND_CRC, false, OS_ETIMEOUT,
          SD_TRANSPORT_COMMAND_TIMEOUT | SD_TRANSPORT_COMMAND_CRC },
        { SDHCI_INT_CURRENT_LIMIT, false, OS_EDEVFAULT, SD_TRANSPORT_CURRENT_LIMIT },
        { SDHCI_INT_DATA_TIMEOUT, true, OS_ETIMEOUT, SD_TRANSPORT_DATA_TIMEOUT },
        { SDHCI_INT_DATA_CRC, true, OS_EDEVFAULT, SD_TRANSPORT_DATA_CRC },
        { SDHCI_INT_DATA_END_BIT, true, OS_EDEVFAULT, SD_TRANSPORT_DATA_END_BIT },
        { SDHCI_INT_ADMA, true, OS_EDEVFAULT, SD_TRANSPORT_DMA }
    };
    SDRequest_t request;
    uint32_t    i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        __Setup();
        if (cases[i].Data) {
            request = __Data(17, SDDataRead, 1, SDStopNone);
            __Plan(0, 100, CC);
            __Plan(0, 300, cases[i].Bits);
        } else {
            request = __Command(13, 0, SDResponseR1);
            __Plan(0, 100, cases[i].Bits);
        }
        assert(__Submit(&request) == OS_EOK);
        __Run();
        __ExpectResult(cases[i].Status, cases[i].Transport);
        assert(g_result.HardwareStopped && g_result.ConfirmedBytes == 0);
        __Teardown();
    }

    // An ADMA error logs the state and the table entry at the ADMA address.
    __Setup();
    request = __Data(18, SDDataRead, 2, SDStopCmd12);
    g_segments[0] = (struct DMASegment) { BUFFER_ADDRESS, BLOCK_SIZE };
    g_segments[1] = (struct DMASegment) { BUFFER_ADDRESS + 0x10000, BLOCK_SIZE };
    request.Data.SegmentCount = 2;
    __Plan(0, 100, CC);
    __AddPoke(g_nowUs + 300, SDHCI_ADMA_ERROR_STATUS, 1, SDHCI_ADMA_ERROR_STATE_FETCH);
    __AddPoke(g_nowUs + 300, SDHCI_ADMA_ADDRESS, 4, (uint32_t)g_controller.Dma.Table.DeviceAddress + 8U);
    __Plan(0, 300, SDHCI_INT_ADMA);
    __Plan(1, 50, CC | TC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_DMA);
    assert(strstr(g_log, "CMD18 (argument 0x00001000, read, 2 blocks) failed: status ") != NULL);
    assert(strstr(g_log, ", stop status 0, repeated 0 times\n") != NULL);
    assert(strstr(g_log, "CMD18 interrupt 0x") != NULL);
    assert(strstr(g_log, "ADMA state 0x01") != NULL);
    assert(strstr(g_log, "(entry 1)\n") != NULL);
    __ExpectLinesFit();
    __Teardown();

    // A long record: a 2048 block write, as from a 1 MiB chunk, with a
    // 64-bit ADMA address outside the table. Each line must fit in the
    // system log.
    __SetupWith(__DefaultCapabilities() | SDHCI_CAPS_64BIT_V3);
    assert(g_controller.Dma.Format == SDHCIAdmaFormat64);
    request = __Data(25, SDDataWrite, 2048, SDStopCmd12);
    request.Argument = 0xFFFFFFFFU;
    __Plan(0, 100, CC);
    __AddPoke(g_nowUs + 300, SDHCI_ADMA_ERROR_STATUS, 1, SDHCI_ADMA_ERROR_STATE_FETCH);
    __AddPoke(g_nowUs + 300, SDHCI_ADMA_ADDRESS, 4, 0xFFFFFFF0U);
    __AddPoke(g_nowUs + 300, SDHCI_ADMA_ADDRESS_HIGH, 4, 0xFFFFFFFFU);
    __Plan(0, 300, SDHCI_INT_ADMA | SDHCI_INT_DATA_CRC | SDHCI_INT_DATA_TIMEOUT);
    __Plan(1, 50, CC | TC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    assert(strstr(g_log, "SDHCI 7: CMD25 (argument 0xffffffff, write, 2048 blocks) failed: ") != NULL);
    assert(strstr(g_log, "SDHCI 7: CMD25 interrupt 0x") != NULL);
    assert(strstr(g_log, " at 0xfffffffffffffff0 (entry -1)\n") != NULL);
    __ExpectLinesFit();
    __Teardown();
    printf("SDHCI error mapping passed\n");
}

static void
__TestRateLimit(void)
{
    SDRequest_t request;
    uint32_t    i;
    const char* first;

    // A card that fails the same command again and again, here with a CRC
    // error on the response. It is logged once, then once more with the
    // count after the repeat limit.
    __Setup();
    for (i = 0; i <= SDHCI_ERROR_LOG_REPEAT_LIMIT; i++) {
        request = __Command(8, 0x1AA, SDResponseR7);
        memset(g_plans, 0, sizeof(g_plans));
        g_commandCount = 0;
        __Plan(0, 100, SDHCI_INT_COMMAND_CRC);
        g_completions = 0;
        assert(__Submit(&request) == OS_EOK);
        __Run();
        __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_COMMAND_CRC);
    }
    first = strstr(g_log, "CMD8 (argument");
    assert(first != NULL);
    first = strstr(first + 1, "CMD8 (argument");
    assert(first != NULL && strstr(first, "repeated 100 times") != NULL);
    assert(strstr(first + 1, "CMD8 (argument") == NULL);

    // A different error ends the run and reports what was left out.
    request = __Command(55, 0, SDResponseR1);
    memset(g_plans, 0, sizeof(g_plans));
    g_commandCount = 0;
    g_completions = 0;
    __Plan(0, 100, SDHCI_INT_COMMAND_CRC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    assert(strstr(g_log, "CMD55 (argument") != NULL);
    __Teardown();
    printf("SDHCI error rate limit passed\n");
}

// Runs one command whose only status is planned, and returns the number of
// ERROR lines it logged. A failure record is two ERROR lines.
static uint32_t
__ErrorLinesOf(
    _In_ SDRequest_t* request,
    _In_ uint32_t     bits)
{
    uint32_t before = g_logLevelLines[OSSYSLOGLEVEL_ERROR];

    memset(g_plans, 0, sizeof(g_plans));
    g_commandCount = 0;
    g_completions = 0;
    if (request->Direction != SDDataNone) {
        __Plan(0, 100, CC);
        __Plan(0, 300, bits);
    } else {
        __Plan(0, 100, bits);
    }
    assert(__Submit(request) == OS_EOK);
    __Run();
    return g_logLevelLines[OSSYSLOGLEVEL_ERROR] - before;
}

static void
__TestNoAnswerTraced(void)
{
    SDRequest_t request;
    uint32_t    i;

    // An empty slot without a card detect line is probed with CMD8 and CMD55
    // in turn. Neither gets an answer, and neither is an error of the host:
    // each is one TRACE line and no ERROR line. They also stay out of the
    // repeat count, so the next real error is logged with its own record.
    __Setup();
    for (i = 0; i < 4; i++) {
        request = (i % 2) == 0 ? __Command(8, 0x1AA, SDResponseR7) : __Command(55, 0, SDResponseR1);
        assert(__ErrorLinesOf(&request, SDHCI_INT_COMMAND_TIMEOUT) == 0);
        __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_COMMAND_TIMEOUT);
        assert(g_result.HardwareStopped);
    }
    assert(strstr(g_log, "no answer to CMD8 (argument 0x000001aa)") != NULL);
    assert(strstr(g_log, "no answer to CMD55 (argument 0x00000000)") != NULL);
    assert(g_logLevelLines[OSSYSLOGLEVEL_TRACE] >= 4);
    assert(g_controller.Request.ErrorLog.Repeats == 0 && g_controller.Request.ErrorLog.Opcode == 0);

    // A read whose command got no answer moved no data, so it is the same
    // silence. sectors.c logs the failed read with its sectors.
    request = __Data(17, SDDataRead, 1, SDStopNone);
    memset(g_plans, 0, sizeof(g_plans));
    g_commandCount = 0;
    g_completions = 0;
    __Plan(0, 100, SDHCI_INT_COMMAND_TIMEOUT);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_COMMAND_TIMEOUT);
    assert(g_logLevelLines[OSSYSLOGLEVEL_ERROR] == 0);

    // A timeout together with a CRC error is a conflict on the CMD line.
    request = __Command(8, 0x1AA, SDResponseR7);
    assert(__ErrorLinesOf(&request, SDHCI_INT_COMMAND_TIMEOUT | SDHCI_INT_COMMAND_CRC) == 2);
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_COMMAND_TIMEOUT | SD_TRANSPORT_COMMAND_CRC);

    // A data timeout is the card failing during the transfer.
    request = __Data(17, SDDataRead, 1, SDStopNone);
    assert(__ErrorLinesOf(&request, SDHCI_INT_DATA_TIMEOUT) == 2);
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DATA_TIMEOUT);

    // A software deadline is a lost interrupt, not a silent card.
    request = __Command(13, 0, SDResponseR1);
    memset(g_plans, 0, sizeof(g_plans));
    g_completions = 0;
    i = g_logLevelLines[OSSYSLOGLEVEL_ERROR];
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_logLevelLines[OSSYSLOGLEVEL_ERROR] > i);
    __Teardown();

    // No stop proof: the silence is no longer harmless, because the host
    // may still run. The record is two ERROR lines, next to the reset's own
    // and the one line that says the controller has failed.
    __Setup();
    g_lineResetBusyReads = FOREVER;
    request = __Command(8, 0x1AA, SDResponseR7);
    assert(__ErrorLinesOf(&request, SDHCI_INT_COMMAND_TIMEOUT) == 4);
    assert(strstr(g_log, "SDHCI 7: controller failed: the line reset did not prove the DMA stop (") != NULL);
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_COMMAND_TIMEOUT);
    assert(!g_result.HardwareStopped && SDHCIEventHostFailed(&g_controller));
    assert(strstr(g_log, "CMD8 (argument 0x000001aa, no data, 0 blocks) failed") != NULL);
    g_lineResetBusyReads = 1;
    assert(SDHCIBusReset(&g_controller) == OS_EOK);
    __Teardown();
    printf("SDHCI no answer traced passed\n");
}

static void
__TestStopProof(void)
{
    SDRequest_t request;
    uint32_t    mark;
    int         diagnostics;
    int         reset;
    int         presentAfter;

    // The proof: diagnostics read before the reset, one write with both
    // reset bits, the bits clear, then the present state shows no transfer.
    __Setup();
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 100, CC);
    __Plan(0, 300, SDHCI_INT_DATA_TIMEOUT);
    assert(__Submit(&request) == OS_EOK);
    mark = g_eventCount;
    __Run();
    diagnostics = __Find(EventRead, SDHCI_ADMA_ERROR_STATUS, ANY_VALUE, mark);
    reset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_COMMAND | SDHCI_RESET_DATA, mark);
    presentAfter = __Find(EventRead, SDHCI_PRESENT_STATE, ANY_VALUE, (uint32_t)reset);
    assert(diagnostics > 0 && reset > diagnostics && presentAfter > reset);
    assert(g_events[reset].Width == 1);
    assert(__Find(EventRead, SDHCI_SOFTWARE_RESET, 0, (uint32_t)reset) > reset);
    assert(__Find(EventRead, SDHCI_SOFTWARE_RESET, 0, (uint32_t)reset) < presentAfter);
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DATA_TIMEOUT);
    assert(g_result.HardwareStopped && !SDHCIEventHostFailed(&g_controller));
    __Teardown();

    // A reset bit that stays set proves nothing: the buffer stays with the
    // hardware and the controller fails until a full reset.
    __Setup();
    g_lineResetBusyReads = FOREVER;
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 100, CC);
    __Plan(0, 300, SDHCI_INT_DATA_CRC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_DATA_CRC);
    assert(!g_result.HardwareStopped && SDHCIEventHostFailed(&g_controller));
    assert(g_liveBuffers == 2);
    request = __Command(13, 0, SDResponseR1);
    __ExpectRejected(&request, OS_EDEVFAULT);
    assert(SDHCIBusReset(&g_controller) == OS_EOK && !SDHCIEventHostFailed(&g_controller));
    g_lineResetBusyReads = 1;
    __Plan(1, 100, CC);
    g_completions = 0;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    __Teardown();

    // A transfer still active after the reset proves nothing either.
    __Setup();
    g_transferStuck = true;
    request = __Data(25, SDDataWrite, 4, SDStopCmd12);
    __Plan(0, 100, CC);
    __AddPoke(g_nowUs + 300, SDHCI_PRESENT_STATE, 4, PRESENT_IDLE | SDHCI_PRESENT_WRITE_ACTIVE);
    __Plan(0, 300, SDHCI_INT_DATA_CRC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_DATA_CRC);
    assert(!g_result.HardwareStopped && SDHCIEventHostFailed(&g_controller));
    // No CMD12 goes to a failed host.
    assert(g_commandCount == 1);
    g_transferStuck = false;
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __Teardown();
    printf("SDHCI stop proof passed\n");
}

// ---------------------------------------------------------------------------
// Deadlines
// ---------------------------------------------------------------------------

// Bits that a fast handler call on another CPU saves in Pending right before
// the worker's direct read at the deadline, and the earliest time to do so.
static uint32_t g_lateSaveBits;
static uint64_t g_lateSaveAtUs;

static void
__OnReadWithLateSave(
    _In_ uint32_t offset)
{
    __OnRead(offset);

    // The whole handler call runs between the worker's first take and its
    // read of the status register: it acknowledges, saves and returns.
    if (offset == SDHCI_INTERRUPT_STATUS && g_lateSaveBits != 0 && g_nowUs >= g_lateSaveAtUs) {
        atomic_fetch_or(&g_controller.Interrupt.Shared.Pending, g_lateSaveBits);
        g_lateSaveBits = 0;
    }
}

static void
__TestDeadlineHandlerRace(void)
{
    SDRequest_t request;
    uint64_t    deadline;

    // A handler call acknowledged CC before the deadline and saves it in
    // Pending only during the worker's wait. The line raises no other call,
    // so the real handler is not called. The request must finish, at the
    // time the handler saved its bits, with the late interrupt wording.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    deadline = g_commandTimes[0] + request.CommandTimeoutUs;
    __AddScript(deadline - 100, ScriptHandlerEnter, 0, 0, 0);
    __AddScript(deadline + 30, ScriptHandlerLeave, 0, 0, CC);
    g_onStall = __LatchDue;
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_completedAtUs == deadline + 30);
    assert(strstr(g_log, "late interrupt for status 0x00000001 of CMD13, "
                         "its handler saved it as the deadline passed") != NULL);
    assert(strstr(g_log, "found it by reading the register") == NULL);
    assert(atomic_load(&g_controller.Interrupt.Shared.Running) == 0);
    __Teardown();

    // A handler call that ran completely after the worker's first take and
    // before its direct read. Running is already zero, so the wait returns
    // at once, and only the take after the read finds the bits.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    deadline = g_commandTimes[0] + request.CommandTimeoutUs;
    g_lateSaveBits = CC;
    g_lateSaveAtUs = deadline;
    g_onRead = __OnReadWithLateSave;
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_lateSaveBits == 0);
    assert(g_completedAtUs == deadline);
    assert(strstr(g_log, "late interrupt for status 0x00000001 of CMD13") != NULL);
    __Teardown();

    // The worker's direct read and a handler call read CC in the same moment.
    // The register still shows the bit to the worker, and the handler saves
    // it during the wait. The bit had its interrupt, so only the late
    // interrupt line is logged, not the lost interrupt one.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    deadline = g_commandTimes[0] + request.CommandTimeoutUs;
    __AddScript(deadline - 100, ScriptHandlerEnter, 0, 0, 0);
    __AddScript(deadline + 30, ScriptHandlerLeave, 0, 0, CC);
    g_onStall = __LatchDue;
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_completedAtUs == deadline + 30);
    assert(strstr(g_log, "late interrupt for status 0x00000001 of CMD13") != NULL);
    assert(strstr(g_log, "found it by reading the register") == NULL);
    __Teardown();

    // A handler call that returns 20 ms after the deadline, as it does when
    // the host of a virtual machine stops the virtual CPU that runs it. The
    // wait covers it: the command passes with the bits the handler saved, and
    // the controller is not failed. The limit used to be 10 ms, and QEMU
    // crossed it with a second QEMU on the same host.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    deadline = g_commandTimes[0] + request.CommandTimeoutUs;
    __AddScript(deadline - 100, ScriptHandlerEnter, 0, 0, 0);
    __AddScript(deadline + 20000, ScriptHandlerLeave, 0, 0, CC);
    g_onStall = __LatchDue;
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_completedAtUs >= deadline + 20000);
    assert(g_completedAtUs < deadline + SDHCI_HANDLER_DRAIN_TIMEOUT_US);
    assert(strstr(g_log, "late interrupt for status 0x00000001 of CMD13") != NULL);
    assert(strstr(g_log, "did not return within") == NULL);
    assert(!SDHCIEventHostFailed(&g_controller));
    __Teardown();

    // A handler call that never returns. The wait ends after its limit, the
    // failure is logged, and the deadline counts. The fence at the end of
    // the request fails the controller, as in __TestStaleStatus.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    deadline = g_commandTimes[0] + request.CommandTimeoutUs;
    __AddScript(deadline - 100, ScriptHandlerEnter, 0, 0, 0);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_completedAtUs >= deadline + SDHCI_HANDLER_DRAIN_TIMEOUT_US);
    assert(strstr(g_log, "waiting for the fast interrupt handler at the deadline of CMD13 failed: ") != NULL);
    assert(strstr(g_log, "late interrupt") == NULL);
    assert(SDHCIEventHostFailed(&g_controller));
    atomic_store(&g_controller.Interrupt.Shared.Running, 0);
    __Teardown();

    // A handler call is still counted at the deadline, and the first busy
    // wait of the wait for it fails. The wait logs the busy wait error, the
    // deadline check logs the line that names the command, and the deadline
    // counts. The handler returns before the fence at the end of the
    // request, so that fence succeeds and the controller stays usable.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    deadline = g_commandTimes[0] + request.CommandTimeoutUs;
    __AddScript(deadline - 100, ScriptHandlerEnter, 0, 0, 0);
    __AddScript(deadline + SDHCI_REGISTER_POLL_US + 5, ScriptHandlerLeave, 0, 0, CC);
    g_onStall = __LatchDue;
    g_failNextStall = OS_EINTERRUPTED;
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_failNextStall == OS_EOK);
    assert(strstr(g_log, "SDHCI 7: the busy wait for a fast interrupt handler to return failed: 7\n") != NULL);
    assert(strstr(g_log, "SDHCI 7: waiting for the fast interrupt handler at the deadline of CMD13 failed: 7\n") != NULL);
    assert(strstr(g_log, "late interrupt") == NULL);
    assert(strstr(g_log, "did not return") == NULL);
    assert(!SDHCIEventHostFailed(&g_controller));
    assert(atomic_load(&g_controller.Interrupt.Shared.Running) == 0);
    __ExpectLinesFit();
    __Teardown();
    printf("SDHCI deadline handler race passed\n");
}

static void
__TestDeadlines(void)
{
    SDRequest_t request;
    uint64_t    start;
    uint32_t    mark;
    uint32_t    presentReads;
    int         diagnostics;
    int         i;

    // Command deadline, counted from the command write. The register is read
    // directly once more before the deadline counts. No handler runs and no
    // bits are saved, so the wait for handlers returns at once: the request
    // ends exactly at its deadline.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_completedAtUs == g_commandTimes[0] + request.CommandTimeoutUs);
    assert(g_statusReadCount >= 1 && g_statusReads[0] == g_completedAtUs);
    assert(g_result.HardwareStopped);
    assert(strstr(g_log, "late interrupt") == NULL && strstr(g_log, "waiting for the fast interrupt") == NULL);
    __Teardown();

    // Data deadline, counted from the response.
    __Setup();
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_completedAtUs == g_commandTimes[0] + 100 + request.DataTimeoutUs);
    __Teardown();

    // A lost interrupt: the bits are latched but the line never fires. The
    // direct read at the deadline finds them, and the request succeeds.
    __Setup();
    g_deliverInterrupts = false;
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 100, CC | TC);
    assert(__Submit(&request) == OS_EOK);
    start = g_nowUs;
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_completedAtUs == start + request.CommandTimeoutUs);
    assert(strstr(g_log, "found it by reading the register") != NULL);
    assert(strstr(g_log, "late interrupt") == NULL);
    __Teardown();

    // Lines that never become free: the wait to issue has the command
    // deadline too, and nothing is written.
    __Setup();
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE | SDHCI_PRESENT_COMMAND_INHIBIT);
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    start = g_nowUs;
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_commandCount == 0 && g_completedAtUs == start + request.CommandTimeoutUs);
    __Teardown();

    // The engine's CMD12 whose busy wait never ends. Its deadline records a
    // stop failure, which has no use for the busy line, so the present state
    // is read only by the diagnostics before the line reset.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    __Plan(0, 100, CC | TC);
    __Plan(1, 50, CC);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    g_nowUs += 100;
    (void)__Step();
    assert(g_commandCount == 2 && g_controller.Request.Command.IsStop);
    g_nowUs += 50;
    (void)__Step();
    assert(g_controller.Request.Phase == SDHCIPhaseTransfer);
    mark = g_eventCount;
    __Run();
    assert(g_completions == 1 && g_result.StopStatus == OS_ETIMEOUT);
    assert((g_result.TransportErrors & SD_TRANSPORT_STOP) != 0);
    diagnostics = __Find(EventRead, SDHCI_AUTO_CMD_STATUS, ANY_VALUE, mark);
    assert(diagnostics > 0);
    presentReads = 0;
    for (i = (int)mark; i < diagnostics; i++) {
        if (g_events[i].Kind == EventRead && g_events[i].Offset == SDHCI_PRESENT_STATE) {
            presentReads++;
        }
    }
    assert(presentReads == 1);
    __Teardown();
    printf("SDHCI deadlines passed\n");
}

// ---------------------------------------------------------------------------
// Stop requests
// ---------------------------------------------------------------------------

static void
__TestStopRequest(void)
{
    SDRequest_t request;
    SDRequest_t other;

    // While waiting for the response.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    assert(g_commandCount == 1 && g_completions == 0);
    other = __Command(13, 0, SDResponseR1);
    assert(__Stop(&other) == OS_ENOENT);
    assert(__Stop(&request) == OS_EOK);
    assert(__Stop(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ECANCELLED, 0);
    assert(g_result.HardwareStopped);
    assert(__Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_COMMAND | SDHCI_RESET_DATA, 0) > 0);
    assert(__Stop(&request) == OS_ENOENT);
    __Teardown();

    // Before the command was written: no CMD12, nothing sent at all.
    __Setup();
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE | SDHCI_PRESENT_DATA_INHIBIT);
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    assert(__Stop(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ECANCELLED, 0);
    assert(g_commandCount == 0 && g_result.HardwareStopped);
    __Teardown();

    // During the data phase: the engine sends CMD12 and completes once.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    __Plan(0, 100, CC);
    __Plan(1, 50, CC | TC);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    g_nowUs += 100;
    (void)__Step();
    assert(g_controller.Request.Phase == SDHCIPhaseTransfer);
    assert(__Stop(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ECANCELLED, 0);
    assert(g_commandCount == 2 && __CommandOf(1) == 0x0CDBU);
    assert(g_result.HardwareStopped && g_result.ConfirmedBytes == 0);
    __Teardown();

    // Once only the CMD12 is left, the request is already stopping and
    // keeps its result.
    __Setup();
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    __Plan(0, 100, CC | TC);
    __Plan(1, 100, CC | TC);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    g_nowUs += 100;
    (void)__Step();
    assert(g_controller.Request.Command.IsStop);
    assert(__Stop(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_result.ConfirmedBytes == 4 * BLOCK_SIZE);

    // After completion the request is no longer accepted.
    assert(__Stop(&request) == OS_ENOENT);
    __Teardown();
    printf("SDHCI stop requests passed\n");
}

// ---------------------------------------------------------------------------
// Stale status and the fast handler
// ---------------------------------------------------------------------------

static SDRequest_t g_next;

static void
__SubmitNext(
    _In_ SDRequest_t* request)
{
    (void)request;
    g_onComplete = NULL;
    g_next = __Command(13, 0, SDResponseR1);
    assert(g_controller.Host.Operations->Submit(&g_controller.Host, &g_next) == OS_EOK);
}

static void
__TestStaleStatus(void)
{
    SDRequest_t request;

    // A duplicate command complete latched after the first request ended,
    // while signals were off. The next command must not take it.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    __AddStatus(g_nowUs + 50, CC);
    g_nowUs += 100;
    __LatchDue();
    assert((__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) & CC) != 0);
    g_completions = 0;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    __Teardown();

    // A fast handler call that started for the first request on another CPU
    // and saves its bits only after that request has completed. The next
    // request, submitted from Complete, must not be credited with them.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    __AddScript(g_nowUs + 100, ScriptHandlerEnter, 0, 0, 0);
    __AddScript(g_nowUs + 130, ScriptHandlerLeave, 0, 0, CC);
    g_onStall = __LatchDue;
    g_onComplete = __SubmitNext;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    assert(g_completions == 2);
    assert(g_completed == &g_next);
    assert(g_result.Status == OS_ETIMEOUT && g_result.TransportErrors == SD_TRANSPORT_DEADLINE);
    assert(atomic_load(&g_controller.Interrupt.Shared.Running) == 0);
    __Teardown();

    // A handler call that never returns fails the controller.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    __AddScript(g_nowUs + 100, ScriptHandlerEnter, 0, 0, 0);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(SDHCIEventHostFailed(&g_controller));
    assert(strstr(g_log, "did not return") != NULL);
    atomic_store(&g_controller.Interrupt.Shared.Running, 0);
    __Teardown();

    // A handler call is still counted when the request ends, and the busy
    // wait in the fence at the end of the request fails. The result stays a
    // success, the fence logs the busy wait error, and the controller is
    // marked failed. No other busy wait runs in this request.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    __AddScript(g_nowUs + 100, ScriptHandlerEnter, 0, 0, 0);
    g_failNextStall = OS_EINTERRUPTED;
    g_stalls = 0;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_stalls == 1);
    assert(g_failNextStall == OS_EOK);
    assert(strstr(g_log, "SDHCI 7: the busy wait for a fast interrupt handler to return failed: 7\n") != NULL);
    assert(strstr(g_log, "did not return") == NULL);
    assert(SDHCIEventHostFailed(&g_controller));
    __ExpectLinesFit();
    atomic_store(&g_controller.Interrupt.Shared.Running, 0);
    __Teardown();

    // The same failure in the fence before the command write. The command
    // is never written, and the request fails as a register fault. The
    // handler returns during recovery, so the fence at the end succeeds.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    atomic_fetch_add(&g_controller.Interrupt.Shared.Running, 1);
    __AddScript(g_nowUs + SDHCI_REGISTER_POLL_US + 5, ScriptHandlerLeave, 0, 0, 0);
    g_onStall = __LatchDue;
    g_failNextStall = OS_EINTERRUPTED;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    assert(g_completions == 1);
    assert(g_result.Status == OS_EDEVFAULT);
    assert(g_commandCount == 0);
    assert(strstr(g_log, "SDHCI 7: the busy wait for a fast interrupt handler to return failed: 7\n") != NULL);
    assert(strstr(g_log, "did not return") == NULL);
    assert(atomic_load(&g_controller.Interrupt.Shared.Running) == 0);
    __ExpectLinesFit();
    __Teardown();
    printf("SDHCI stale status passed\n");
}

static void
__CheckSignalResult(
    _In_ oserr_t  signalResult,
    _In_ uint32_t expectedFailures)
{
    SDRequest_t request;

    // One handled interrupt while the fake EventSignal returns signalResult.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    g_signalResult = signalResult;
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CC);
    assert(__CallFastHandler() == IRQSTATUS_HANDLED);
    g_signalResult = OS_EOK;
    assert(atomic_load(&g_controller.Interrupt.Shared.Failures) == expectedFailures);
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == CC);

    // The deferred path takes and reports the count, and the request still
    // completes from the saved bits.
    SDHCIInterruptDeferred(&g_controller);
    assert(atomic_load(&g_controller.Interrupt.Shared.Failures) == 0);
    (void)__Step();
    __ExpectResult(OS_EOK, 0);
    __Teardown();
}

static void
__TestFastHandler(void)
{
    SDRequest_t request;
    uint32_t    mark;
    uint32_t    i;

    // Signals off: the bit is not enabled, so nothing is taken or written.
    __Setup();
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CC);
    mark = g_eventCount;
    assert(__CallFastHandler() == IRQSTATUS_NOT_HANDLED);
    assert(g_eventCount == mark + 2);
    assert(g_events[mark].Kind == EventFastRead && g_events[mark].Offset == SDHCI_INTERRUPT_SIGNAL);
    assert(g_events[mark + 1].Kind == EventFastRead && g_events[mark + 1].Offset == SDHCI_INTERRUPT_STATUS);
    assert(__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) == CC && g_signals == 0);
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == 0);
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, 0);

    // Signals on: one 32-bit write of exactly the enabled bits that were
    // seen, then the event. A bit outside the mask stays set.
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == (SDHCI_INT_HANDLED | CR));
    mark = g_eventCount;
    assert(__CallFastHandler() == IRQSTATUS_NOT_HANDLED);
    assert(__Find(EventFastWrite, SDHCI_INTERRUPT_STATUS, ANY_VALUE, mark) < 0);
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CC | SDHCI_INT_BUFFER_READ_READY);
    mark = g_eventCount;
    assert(__CallFastHandler() == IRQSTATUS_HANDLED);
    assert(g_eventCount == mark + 4);
    assert(g_events[mark + 2].Kind == EventFastWrite && g_events[mark + 2].Offset == SDHCI_INTERRUPT_STATUS);
    assert(g_events[mark + 2].Value == CC);
    assert(g_events[mark + 3].Kind == EventSignal);
    assert(__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) == SDHCI_INT_BUFFER_READ_READY);
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == CC);
    assert(atomic_load(&g_controller.Interrupt.Shared.Running) == 0);

    // The deferred path wakes the worker and leaves the bits in Pending,
    // where the worker takes them.
    g_controller.Worker.WakeRequested = false;
    SDHCIInterruptDeferred(&g_controller);
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == CC);
    assert(g_controller.Worker.WakeRequested);
    (void)__Step();
    __ExpectResult(OS_EOK, 0);

    // The handler only ever touched the interrupt status and signal enable.
    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventFastRead) {
            assert(g_events[i].Offset == SDHCI_INTERRUPT_STATUS || g_events[i].Offset == SDHCI_INTERRUPT_SIGNAL);
        }
        if (g_events[i].Kind == EventFastWrite) {
            assert(g_events[i].Offset == SDHCI_INTERRUPT_STATUS);
        }
    }
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, 0);
    __Teardown();

    // Both results of a working kernel signal count as success: OS_EINCOMPLETE
    // (the counter was raised, the usual case) and OS_EOK (already raised).
    // Any other result is a failure the deferred path reports. The first
    // QEMU boot counted every interrupt as failed because of OS_EINCOMPLETE.
    __CheckSignalResult(OS_EINCOMPLETE, 0);
    __CheckSignalResult(OS_EOK, 0);
    __CheckSignalResult(OS_EINVALPARAMS, 1);
    printf("SDHCI fast handler passed\n");
}

// ---------------------------------------------------------------------------
// Saved status bits and a request object used again
// ---------------------------------------------------------------------------

static void
__TestSavedBitsTakenOnce(void)
{
    SDRequest_t request;

    // The deferred call leaves the saved bits where the fast handler put
    // them. Each take empties them in one atomic step, so a bit is taken
    // exactly once. Card bits stay for their own take.
    __Setup();
    atomic_store(&g_controller.Interrupt.Shared.Pending, CC | CR);
    SDHCIInterruptDeferred(&g_controller);
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == (CC | CR));
    assert(SDHCIInterruptTake(&g_controller) == CC);
    assert(SDHCIInterruptTake(&g_controller) == 0);
    assert(SDHCIInterruptTakeCardBits(&g_controller) == CR);
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == 0);
    __Teardown();

    // The deferred call runs before the worker step: the request completes
    // once, and a second deferred call has nothing left to hand on.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CC);
    assert(__CallFastHandler() == IRQSTATUS_HANDLED);
    SDHCIInterruptDeferred(&g_controller);
    (void)__Step();
    __ExpectResult(OS_EOK, 0);
    SDHCIInterruptDeferred(&g_controller);
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == 0);
    __Teardown();

    // The deferred call runs only after the worker step has taken the bit,
    // as when the event job is slow. The next request does not get it.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CC);
    assert(__CallFastHandler() == IRQSTATUS_HANDLED);
    (void)__Step();
    __ExpectResult(OS_EOK, 0);
    SDHCIInterruptDeferred(&g_controller);
    g_completions = 0;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    __Teardown();
    printf("SDHCI saved bits taken once passed\n");
}

static void
__ResubmitSameObject(
    _In_ SDRequest_t* request)
{
    // Like the card layer's step runner: the next command of a sequence goes
    // into the same request object, from inside Complete.
    g_onComplete = NULL;
    request->Opcode = 55;
    assert(g_controller.Host.Operations->Submit(&g_controller.Host, request) == OS_EOK);
}

static void
__TestResubmitFromComplete(void)
{
    SDRequest_t request;
    SDHCIWake_t wake;

    // The step that completes the request ends with the same object accepted
    // again. Its command is written in a step of its own, which is due at
    // once.
    __Setup();
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    __Plan(1, 100, CC);
    g_onComplete = __ResubmitSameObject;
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    assert(g_commandCount == 1);
    g_nowUs += 100;
    wake = __Step();
    assert(g_completions == 1 && g_controller.Request.Active == &request);
    assert(g_commandCount == 1);
    assert(wake.AtUs <= g_nowUs);
    (void)__Step();
    assert(g_commandCount == 2 && (__CommandOf(1) >> SDHCI_COMMAND_INDEX_SHIFT) == 55);
    __Run();
    assert(g_completions == 2 && g_result.Status == OS_EOK);
    __Teardown();

    // Both commands lose their interrupt, and the direct read at each
    // deadline finds the status. The warning names each command, also the
    // first one, whose object holds the second command by then.
    __Setup();
    g_deliverInterrupts = false;
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    __Plan(1, 100, CC);
    g_onComplete = __ResubmitSameObject;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    assert(g_completions == 2 && g_result.Status == OS_EOK);
    assert(strstr(g_log, "no interrupt for status 0x00000001 of CMD13, found it by reading the register") != NULL);
    assert(strstr(g_log, "no interrupt for status 0x00000001 of CMD55, found it by reading the register") != NULL);
    __Teardown();
    printf("SDHCI request submitted again from Complete passed\n");
}

// ---------------------------------------------------------------------------
// Polling
// ---------------------------------------------------------------------------

static void
__SetClock(
    _In_ uint32_t clockHz)
{
    SDBusSettings_t settings = __Settings(clockHz, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    uint32_t        actual;

    assert(SDHCIBusSet(&g_controller, &settings, &actual) == OS_EOK);
    assert(actual == clockHz);
}

static void
__RunPolled(
    _In_  SDRequest_t* request,
    _Out_ bool*        stalls,
    _In_  uint32_t     maximum)
{
    SDHCIWake_t wake;
    uint32_t    count = 0;

    // Like __Run, but without interrupts and recording the wait kind.
    assert(__Submit(request) == OS_EOK);
    for (;;) {
        wake = __Step();
        if (g_controller.Request.Active == NULL) {
            return;
        }
        assert(count < maximum);
        stalls[count++] = wake.Stall;
        assert(wake.AtUs != SDHCI_WAKE_NEVER && wake.AtUs > g_nowUs);
        g_nowUs = wake.AtUs;
    }
}

static void
__TestPolling(void)
{
    SDRequest_t request;
    bool        stalls[64];
    uint64_t    start;
    uint32_t    mark;
    uint32_t    i;

    // A delay applies at 400 kHz: no signal is ever enabled, the handler on
    // the shared line takes nothing, and the worker reads every 50 us for
    // 2 ms, then every 1 ms. Polling only happens on hosts without card
    // detect, see event.h.
    __SetupWithoutCardDetect();
    g_delayLimitHz = 400000;
    __SetClock(400000);
    assert(SDHCIInterruptNeedsPolling(&g_controller));
    request = __Command(13, 0, SDResponseR1);
    request.CommandTimeoutUs = 10000;
    __Plan(0, 3500, CC);
    mark = g_eventCount;
    __RunPolled(&request, stalls, 64);
    __ExpectResult(OS_EOK, 0);
    start = g_commandTimes[0];
    assert(__CountWrites(SDHCI_INTERRUPT_SIGNAL, mark) == 0);
    assert(__Find(EventFastRead, 0, ANY_VALUE, mark) < 0);
    assert(g_statusReadCount == 42);
    for (i = 0; i < 40; i++) {
        assert(g_statusReads[i] == start + 50 * (i + 1));
    }
    assert(g_statusReads[40] == start + 3000 && g_statusReads[41] == start + 4000);
    assert(g_completedAtUs == start + 4000);
    assert(stalls[0] && stalls[39] && !stalls[40] && !stalls[41]);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_STATUS, CC, mark) > 0);
    assert(__CallFastHandler() == IRQSTATUS_NOT_HANDLED);

    // A deadline in the 50 us part ...
    g_completions = 0;
    g_statusReadCount = 0;
    request.CommandTimeoutUs = 1000;
    __RunPolled(&request, stalls, 64);
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_completedAtUs == g_commandTimes[1] + 1000 && g_statusReads[g_statusReadCount - 1] == g_completedAtUs);

    // ... and in the 1 ms part, where the last wait is cut at the deadline.
    g_completions = 0;
    g_statusReadCount = 0;
    request.CommandTimeoutUs = 4500;
    __RunPolled(&request, stalls, 64);
    __ExpectResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_completedAtUs == g_commandTimes[2] + 4500);
    assert(g_statusReads[g_statusReadCount - 2] == g_commandTimes[2] + 4000);

    // The clock rises above 400 kHz: signals go on before the command.
    __SetClock(25000000);
    assert(!SDHCIInterruptNeedsPolling(&g_controller));
    g_completions = 0;
    request.CommandTimeoutUs = 1000;
    __Plan(3, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    mark = g_eventCount;
    __Run();
    __ExpectResult(OS_EOK, 0);
    {
        const struct ExpectedWrite expected[] = {
            { SDHCI_INTERRUPT_STATUS, 4, SDHCI_INT_HANDLED },
            { SDHCI_INTERRUPT_SIGNAL, 4, SDHCI_INT_HANDLED },
            { SDHCI_ARGUMENT, 4, 0 },
            { SDHCI_TRANSFER_MODE_COMMAND, 4, 0x0D1AU << 16 },
            { SDHCI_INTERRUPT_SIGNAL, 4, 0 },
            { SDHCI_INTERRUPT_STATUS, 4, SDHCI_INT_HANDLED }
        };
        __ExpectWrites(mark, expected, 6);
    }

    // Before a clock change, SetBus switches signals off first.
    assert(SDHCIInterruptArm(&g_controller) == OS_EOK);
    mark = g_eventCount;
    __SetClock(400000);
    assert(g_events[__Find(EventWrite, SDHCI_INTERRUPT_SIGNAL, ANY_VALUE, mark)].Value == 0);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_SIGNAL, 0, mark) < __Find(EventWrite, SDHCI_CLOCK_CONTROL, ANY_VALUE, mark));

    // Back at 400 kHz the next request is polled again.
    g_completions = 0;
    __Plan(4, 100, CC);
    mark = g_eventCount;
    __RunPolled(&request, stalls, 64);
    __ExpectResult(OS_EOK, 0);
    assert(__CountWrites(SDHCI_INTERRUPT_SIGNAL, mark) == 0);
    __Teardown();
    printf("SDHCI polling passed\n");
}

// ---------------------------------------------------------------------------
// Scheduled work and the worker
// ---------------------------------------------------------------------------

static void
__WorkRecord(
    _In_ SDWork_t* work)
{
    struct TestWork* item = (struct TestWork*)work;

    // The lock is never held while a work function runs.
    assert(g_lockDepth == 0);
    assert(!work->HostScheduled);
    item->Runs++;
    __Note(item->Name);
}

static void
__WorkAgain(
    _In_ SDWork_t* work)
{
    struct TestWork* item = (struct TestWork*)work;

    __WorkRecord(work);
    assert(g_controller.Host.Operations->CancelWork(&g_controller.Host, work) == OS_ENOENT);
    if (item->Runs < item->RunsBeforeStop) {
        assert(g_controller.Host.Operations->Schedule(&g_controller.Host, work, 0) == OS_EOK);
    }
}

static SDRequest_t g_workRequest;
static uint32_t    g_markInWork;

static void
__WorkSubmit(
    _In_ SDWork_t* work)
{
    // The request of this step has already completed.
    __WorkRecord(work);
    assert(g_completions == 1);
    g_workRequest = __Command(13, 0, SDResponseR1);
    assert(g_controller.Host.Operations->Submit(&g_controller.Host, &g_workRequest) == OS_EOK);
    g_markInWork = g_eventCount;
}

static void
__CompleteRecord(
    _In_ SDRequest_t* request)
{
    (void)request;
    __Note('R');
}

static void
__InitWork(
    _Out_ struct TestWork* item,
    _In_  char             name,
    _In_  SDWorkFn         function)
{
    memset(item, 0, sizeof(*item));
    item->Work.Function = function;
    item->Name = name;
}

static oserr_t
__Schedule(
    _In_ struct TestWork* item,
    _In_ uint32_t         delayUs)
{
    return g_controller.Host.Operations->Schedule(&g_controller.Host, &item->Work, delayUs);
}

static void
__TestScheduledWork(void)
{
    struct TestWork a, b, c, d, s, t;
    SDWork_t        empty;
    SDRequest_t     request;
    uint64_t        start;
    SDHCIWake_t     wake;

    // Due order, and arrival order among equal due times.
    __Setup();
    __InitWork(&a, 'A', __WorkRecord);
    __InitWork(&b, 'B', __WorkRecord);
    __InitWork(&c, 'C', __WorkRecord);
    __InitWork(&d, 'D', __WorkRecord);
    start = g_nowUs;
    assert(__Schedule(&a, 100) == OS_EOK);
    assert(__Schedule(&b, 50) == OS_EOK);
    assert(__Schedule(&c, 100) == OS_EOK);
    assert(__Schedule(&d, 50) == OS_EOK);
    assert(a.Work.HostScheduled && a.Work.HostDueUs == start + 100);
    assert(__Schedule(&a, 0) == OS_EBUSY);
    assert(g_controller.Host.Operations->Schedule(&g_controller.Host, NULL, 0) == OS_EINVALPARAMS);
    memset(&empty, 0, sizeof(empty));
    assert(g_controller.Host.Operations->Schedule(&g_controller.Host, &empty, 0) == OS_EINVALPARAMS);
    wake = __Step();
    assert(g_orderLength == 0 && wake.AtUs == start + 50 && !wake.Stall);
    __Run();
    assert(strcmp(g_order, "BDAC") == 0);
    assert(g_nowUs == start + 100 && g_lockDepth == 0);

    // A function that schedules itself again cannot keep others out.
    g_orderLength = 0;
    memset(g_order, 0, sizeof(g_order));
    __InitWork(&s, 'S', __WorkAgain);
    s.RunsBeforeStop = 3;
    __InitWork(&t, 'T', __WorkRecord);
    assert(__Schedule(&s, 0) == OS_EOK);
    assert(__Schedule(&t, 0) == OS_EOK);
    __Run();
    assert(strcmp(g_order, "STSS") == 0);

    // CancelWork: scheduled, then again, never scheduled, finished.
    __InitWork(&a, 'A', __WorkRecord);
    assert(__Schedule(&a, 10) == OS_EOK);
    assert(g_controller.Host.Operations->CancelWork(&g_controller.Host, &a.Work) == OS_EOK);
    assert(!a.Work.HostScheduled);
    assert(g_controller.Host.Operations->CancelWork(&g_controller.Host, &a.Work) == OS_ENOENT);
    assert(g_controller.Host.Operations->CancelWork(&g_controller.Host, &b.Work) == OS_ENOENT);
    __Run();
    assert(a.Runs == 0);
    assert(__Schedule(&a, 0) == OS_EOK);
    __Run();
    assert(a.Runs == 1);
    assert(g_controller.Host.Operations->CancelWork(&g_controller.Host, &a.Work) == OS_ENOENT);

    // Request processing and a work function in the same step: the request
    // completes first, and the request the work function submits is not
    // touched again in that step.
    g_orderLength = 0;
    memset(g_order, 0, sizeof(g_order));
    request = __Command(13, 0, SDResponseR1);
    g_plans[g_commandCount].ReplyCount = 0;
    __Plan(g_commandCount, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    __InitWork(&d, 'W', __WorkSubmit);
    assert(__Schedule(&d, 100) == OS_EOK);
    g_onComplete = __CompleteRecord;
    g_completions = 0;
    g_nowUs += 100;
    wake = __Step();
    assert(strcmp(g_order, "RW") == 0);
    assert(g_controller.Request.Active == &g_workRequest);
    assert(__WritesSince(g_markInWork) == 0);
    assert(wake.AtUs <= g_nowUs);
    g_onComplete = NULL;
    assert(__Stop(&g_workRequest) == OS_EOK);
    __Run();
    __Teardown();
    printf("SDHCI scheduled work passed\n");
}

static void
__StopOnUntimedWait(
    _In_ bool timed)
{
    // Another job calls SDHCIWorkerStop while the loop waits without a time.
    if (!timed) {
        g_controller.Worker.State = SDHCIWorkerStopping;
    }
}

static void
__TestWorkerLoop(void)
{
    struct TestWork a, b, c;
    SDRequest_t     request;
    uint64_t        start;

    __Setup();
    assert(SDHCIWorkerStart(&g_controller) == OS_EOK);
    assert(g_jobEntry != NULL && g_jobArgument == &g_controller);
    assert(SDHCIWorkerStart(&g_controller) == OS_EBUSY);

    // The loop runs both items, sleeping until the second is due, then ends
    // once the stop request arrives.
    __InitWork(&a, 'A', __WorkRecord);
    __InitWork(&b, 'B', __WorkRecord);
    start = g_nowUs;
    assert(__Schedule(&a, 0) == OS_EOK);
    assert(__Schedule(&b, 500) == OS_EOK);
    g_onConditionWait = __StopOnUntimedWait;
    g_jobEntry(g_jobArgument, NULL);
    assert(strcmp(g_order, "AB") == 0 && g_nowUs == start + 500);
    assert(SDHCIWorkerStop(&g_controller) == OS_EOK);
    assert(g_joins == 1 && g_controller.Worker.Job == UUID_INVALID);
    assert(SDHCIWorkerStop(&g_controller) == OS_EOK && g_joins == 1);

    // When the UTC clock cannot be read, the worker skips that one wait and
    // logs it. The next pass waits as normal, so the item still runs on time.
    assert(SDHCIWorkerStart(&g_controller) == OS_EOK);
    g_orderLength = 0;
    memset(g_order, 0, sizeof(g_order));
    __InitWork(&b, 'B', __WorkRecord);
    start = g_nowUs;
    assert(__Schedule(&b, 500) == OS_EOK);
    g_timedWaits = 0;
    g_failNextDeadline = true;
    g_jobEntry(g_jobArgument, NULL);
    assert(strcmp(g_order, "B") == 0 && g_nowUs == start + 500);
    assert(g_timedWaits == 1 && !g_failNextDeadline);
    assert(strstr(g_log, "reading the UTC clock for the worker wait failed") != NULL);
    assert(SDHCIWorkerStop(&g_controller) == OS_EOK);

    // A stop with a request accepted waits for its completion, and a work
    // item left over is removed without running.
    assert(SDHCIWorkerStart(&g_controller) == OS_EOK);
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __InitWork(&c, 'C', __WorkRecord);
    assert(__Schedule(&c, 1000000) == OS_EOK);
    g_controller.Worker.State = SDHCIWorkerStopping;
    g_jobEntry(g_jobArgument, NULL);
    __ExpectResult(OS_EOK, 0);
    assert(c.Runs == 0 && !c.Work.HostScheduled && g_controller.Worker.Work == NULL);
    assert(strstr(g_log, "1 work items that did not run") != NULL);
    assert(SDHCIWorkerStop(&g_controller) == OS_EOK);
    __Teardown();
    printf("SDHCI worker loop passed\n");
}

// ---------------------------------------------------------------------------
// Controller rules while a request runs, and interrupt setup
// ---------------------------------------------------------------------------

static void
__TestBusyController(void)
{
    SDRequest_t     request;
    SDBusSettings_t settings;
    uint32_t        clockHz;
    uint32_t        mark;
    int             reset;

    __Setup();
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    mark = g_eventCount;
    settings = __Settings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    assert(g_controller.Host.Operations->Reset(&g_controller.Host) == OS_EBUSY);
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EBUSY);
    assert(__WritesSince(mark) == 0);
    assert(__Stop(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_ECANCELLED, 0);

    // A full reset restores the status enable mask with the watched card
    // detect bit, and keeps the request signals off.
    mark = g_eventCount;
    assert(g_controller.Host.Operations->Reset(&g_controller.Host) == OS_EOK);
    reset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, mark);
    assert(reset >= 0);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_ENABLE, SDHCI_INT_HANDLED | CR, (uint32_t)reset) > reset);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_SIGNAL, CR, (uint32_t)reset) > reset);
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == (SDHCI_INT_HANDLED | CR));
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == CR);
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EOK);
    __Teardown();
    printf("SDHCI busy controller passed\n");
}

static void
__TestInterruptSetup(void)
{
    enum InterruptCall call;
    SDRequest_t        request;
    int                memory;
    int                enable;
    int                enableWrite;
    int                start;
    int                quiesce;
    int                destroy;

    // Order: reserve, describe, then the status bits, then delivery, all of
    // it inside SDHCIControllerStart and before DeviceStart.
    __PrepareOnly(__DefaultCapabilities());
    assert(SDHCIControllerStart(&g_controller, EVENT_DESCRIPTOR) == OS_EOK);
    memory = -1;
    for (call = InterruptCallInitialize; call <= InterruptCallMemory; call++) {
        assert(__FindInterruptCall(call) > memory);
        memory = __FindInterruptCall(call);
    }
    enable = __FindInterruptCall(InterruptCallEnable);
    enableWrite = __Find(EventWrite, SDHCI_INTERRUPT_ENABLE, SDHCI_INT_HANDLED, 0);
    assert(enableWrite > memory && enable > enableWrite);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_STATUS, SDHCI_INT_HANDLED, (uint32_t)enableWrite) < enable);
    assert(g_handlerResources.Handler == SDHCIFastInterrupt);
    assert(g_handlerResources.HandleResource == EVENT_DESCRIPTOR);
    assert(g_handlerResources.IoResources[0] == &g_controller.Registers);
    assert(g_handlerResources.MemoryResources[0].Address == (uintptr_t)&g_controller.Interrupt.Shared);
    assert(g_handlerResources.MemoryResources[0].Length == sizeof(SDHCIInterruptShared_t));
    assert(g_controller.Interrupt.Masks.StatusEnable == (SDHCI_INT_HANDLED | CR));
    assert(g_controller.Interrupt.Masks.SignalEnable == CR);
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == (SDHCI_INT_HANDLED | CR));
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == CR);
    start = __Find(EventStart, 0, ANY_VALUE, 0);
    assert(start > enable);
    assert(SDHCIInterruptSetup(&g_controller, EVENT_DESCRIPTOR) == OS_EINVALPARAMS);

    // Teardown: the quiesce reset, then the interrupt, then the DMA memory.
    __Teardown();
    quiesce = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_ALL, (uint32_t)enable);
    destroy = __FindInterruptCall(InterruptCallDestroy);
    assert(quiesce > enable && destroy > quiesce);
    assert(__Find(EventDmaFree, 0, ANY_VALUE, 0) > destroy);

    // Not before prepare, and not a second time after the start, which has
    // registered it already.
    __Reset();
    memset(&g_controller, 0, sizeof(g_controller));
    assert(SDHCIInterruptSetup(&g_controller, EVENT_DESCRIPTOR) == OS_EINVALPARAMS);
    __PrepareOnly(__DefaultCapabilities());
    assert(SDHCIControllerStart(&g_controller, EVENT_DESCRIPTOR) == OS_EOK);
    assert(SDHCIInterruptSetup(&g_controller, EVENT_DESCRIPTOR) == OS_EINVALPARAMS);
    __Teardown();
    assert(g_interruptDestroys == 1);

    // Each failing step stops the setup before DeviceStart, leaves the
    // request engine closed, and teardown still releases the object.
    for (call = InterruptCallAllocate; call <= InterruptCallEnable; call++) {
        __PrepareOnly(__DefaultCapabilities());
        g_failInterruptCall = call;
        assert(SDHCIControllerStart(&g_controller, EVENT_DESCRIPTOR) == OS_EDEVFAULT);
        assert(__Find(EventStart, 0, ANY_VALUE, 0) < 0);
        assert(strstr(g_log, "setting up the interrupt failed") != NULL);
        assert(g_controller.Interrupt.State == SDHCIInterruptNotSetUp);
        request = __Command(13, 0, SDResponseR1);
        __ExpectRejected(&request, OS_EINVALPARAMS);
        assert(strstr(g_log, "SDHCI 7: CMD13 refused, the controller is not set up") != NULL);
        g_failInterruptCall = InterruptCallNone;
        __Teardown();
        assert(g_interruptDestroys == 1);
    }

    // A failed destroy keeps the DMA memory for a retry.
    __PrepareOnly(__DefaultCapabilities());
    assert(SDHCIInterruptSetup(&g_controller, EVENT_DESCRIPTOR) == OS_EOK);
    g_failInterruptCall = InterruptCallDestroy;
    assert(SDHCIControllerDestroy(&g_controller) == OS_EDEVFAULT);
    assert(g_liveBuffers == 2 && (g_controller.Stages & SDHCI_STAGE_INTERRUPT) != 0);
    g_failInterruptCall = InterruptCallNone;
    __Teardown();
    printf("SDHCI interrupt setup passed\n");
}

// ---------------------------------------------------------------------------
// Host events and card detect
// ---------------------------------------------------------------------------

#define MAX_HOST_EVENTS 16U
// Present state of an empty slot: the detect signal is stable and shows no
// card.
#define PRESENT_EMPTY (PRESENT_IDLE & ~SDHCI_PRESENT_CARD_INSERTED)

static enum SDHostEvent g_hostEvents[MAX_HOST_EVENTS];
static uint64_t         g_hostEventTimes[MAX_HOST_EVENTS];
static uint32_t         g_hostEventCount;
// Set while a host operation the test calls, or the engine's debounce work
// function, is on the stack.
static bool             g_inOperation;
static bool             g_inWork;
static SDWorkFn         g_debounceStep;
// Arms the one-time card removals of the fence and reset cases.
static bool             g_removalArmed;

static void
__OnHostEvent(
    _In_ struct SDHost*   host,
    _In_ enum SDHostEvent event,
    _In_ void*            context)
{
    // Each event is its own worker step: never inside Submit, another host
    // operation, a completion or a work function, and never under the lock.
    assert(host == &g_controller.Host);
    assert(context == &g_hostEventCount);
    assert(!g_inSubmit && !g_inOperation && !g_inComplete && !g_inWork);
    assert(g_lockDepth == 0);
    assert(g_hostEventCount < MAX_HOST_EVENTS);
    g_hostEvents[g_hostEventCount] = event;
    g_hostEventTimes[g_hostEventCount] = g_nowUs;
    g_hostEventCount++;
    switch (event) {
        case SDHostEventCardInserted: __Note('I'); break;
        case SDHostEventCardRemoved: __Note('X'); break;
        case SDHostEventFailed: __Note('F'); break;
        default: __Note('T'); break;
    }
}

static void
__WrappedDebounceStep(
    _In_ SDWork_t* work)
{
    g_inWork = true;
    g_debounceStep(work);
    g_inWork = false;
}

static oserr_t
__SetHandler(
    _In_ SDHostEventFn handler)
{
    oserr_t status;

    g_inOperation = true;
    status = g_controller.Host.Operations->SetEventHandler(&g_controller.Host, handler, &g_hostEventCount);
    g_inOperation = false;
    return status;
}

static oserr_t
__HostReset(void)
{
    oserr_t status;

    g_inOperation = true;
    status = g_controller.Host.Operations->Reset(&g_controller.Host);
    g_inOperation = false;
    return status;
}

static void
__SetupEventsWith(
    _In_ uint32_t boardFlags,
    _In_ uint32_t presentState)
{
    // The slot state is in place before the interrupt setup reads it.
    __PrepareWith(__DefaultCapabilities(), boardFlags);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, presentState);
    __StartPrepared();
    g_hostEventCount = 0;
    g_inOperation = false;
    g_inWork = false;
    g_removalArmed = false;
    g_debounceStep = g_controller.CardDetect.Work.Function;
    g_controller.CardDetect.Work.Function = __WrappedDebounceStep;
    assert(__SetHandler(__OnHostEvent) == OS_EOK);
}

static void
__SetupEvents(
    _In_ uint32_t presentState)
{
    __SetupEventsWith(BOARD_FLAGS_ALL, presentState);
}

static void
__CardAt(
    _In_ uint64_t atUs,
    _In_ bool     present)
{
    // The host shows the new state and latches the matching status bit, but
    // only when that bit is enabled.
    __AddPoke(atUs, SDHCI_PRESENT_STATE, 4, present ? PRESENT_IDLE : PRESENT_EMPTY);
    __AddStatus(atUs, present ? CI : CR);
}

static void
__RunUntil(
    _In_ uint64_t untilUs)
{
    SDHCIWake_t wake;
    uint64_t    next;
    uint32_t    steps = 0;

    // Like the worker loop until a given time: step, then wait for the wake,
    // the next scripted change or a wake request from the interrupt path.
    for (;;) {
        wake = __Step();
        assert(++steps < 100000);
        next = wake.AtUs;
        if (__NextScriptUs() < next) {
            next = __NextScriptUs();
        }
        if (g_controller.Worker.WakeRequested) {
            g_controller.Worker.WakeRequested = false;
            next = g_nowUs;
        }
        if (next > untilUs) {
            if (g_nowUs < untilUs) {
                g_nowUs = untilUs;
            }
            return;
        }
        if (next > g_nowUs) {
            g_nowUs = next;
        }
    }
}

static void
__ExpectEvent(
    _In_ uint32_t         index,
    _In_ enum SDHostEvent event,
    _In_ uint64_t         atUs)
{
    assert(g_hostEventCount > index);
    assert(g_hostEvents[index] == event);
    assert(g_hostEventTimes[index] == atUs);
}

static void
__ExpectWatch(
    _In_ uint32_t bits)
{
    // No bit means a debounce runs. A bit follows from WatchPresent.
    if (bits == 0) {
        assert(g_controller.CardDetect.State == SDHCICardDetectDebouncing);
    } else {
        assert(g_controller.CardDetect.State == SDHCICardDetectWatching);
        assert(g_controller.CardDetect.WatchPresent == (bits == CR));
    }
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == (SDHCI_INT_HANDLED | bits));
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == bits);
    assert(g_controller.Interrupt.Masks.StatusEnable == (SDHCI_INT_HANDLED | bits));
    assert(g_controller.Interrupt.Masks.SignalEnable == bits);
}

static void
__TestCardDetectIdle(void)
{
    SDRequest_t request;
    uint64_t    start;

    // A present card: only the removal is watched, in both enable registers.
    __SetupEvents(PRESENT_IDLE);
    assert(g_controller.CardDetect.State == SDHCICardDetectWatching && g_controller.CardDetect.Present);
    __ExpectWatch(CR);

    // Removal: card detect interrupts go off for the debounce, Submit refuses
    // at once, and the event comes exactly SDHCI_CARD_DEBOUNCE_US later.
    start = g_nowUs + 1000;
    __CardAt(start, false);
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_US - 1);
    assert(g_hostEventCount == 0);
    assert(g_controller.CardDetect.State == SDHCICardDetectDebouncing && g_controller.CardDetect.RemovalSeen);
    __ExpectWatch(0);
    request = __Command(13, 0, SDResponseR1);
    __ExpectRejected(&request, OS_ENOENT);
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 1);
    __ExpectEvent(0, SDHostEventCardRemoved, start + SDHCI_CARD_DEBOUNCE_US);
    assert(g_controller.CardDetect.State != SDHCICardDetectDebouncing);
    __ExpectWatch(CI);

    // Insertion: the card is in the slot, but requests wait until the card
    // layer has been told.
    start = g_nowUs + 5000;
    __CardAt(start, true);
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_US - 1);
    assert(g_hostEventCount == 1);
    __ExpectRejected(&request, OS_ENOENT);
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 2);
    __ExpectEvent(1, SDHostEventCardInserted, start + SDHCI_CARD_DEBOUNCE_US);
    __ExpectWatch(CR);

    // Requests run again, and nothing else is reported.
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    __RunUntil(g_nowUs + 2 * SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 2);
    assert(strcmp(g_order, "XI") == 0);
    __Teardown();
    printf("SDHCI card detect while idle passed\n");
}

static void
__TestCardDetectDebounce(void)
{
    uint64_t start;
    uint32_t i;

    // A bounce restarts the stable time. Out at T, back at T+50 ms, out
    // again at T+120 ms: one removal, 200 ms after the last change.
    __SetupEvents(PRESENT_IDLE);
    start = g_nowUs + 1000;
    __CardAt(start, false);
    __AddPoke(start + 50000, SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __AddPoke(start + 120000, SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
    __RunUntil(start + 120000 + SDHCI_CARD_DEBOUNCE_US - 1);
    assert(g_hostEventCount == 0);
    __RunUntil(start + 120000 + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 1);
    __ExpectEvent(0, SDHostEventCardRemoved, start + 120000 + SDHCI_CARD_DEBOUNCE_US);
    __RunUntil(g_nowUs + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 1);
    __Teardown();

    // A signal that never settles is taken as it is at the limit. It ends
    // with a card, so the removal and the insertion are both reported.
    __SetupEvents(PRESENT_IDLE);
    start = g_nowUs + 1000;
    __CardAt(start, false);
    for (i = 1; i < 10; i++) {
        __AddPoke(start + i * 100000ULL, SDHCI_PRESENT_STATE, 4, (i & 1U) != 0 ? PRESENT_IDLE : PRESENT_EMPTY);
    }
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_LIMIT_US - 1);
    assert(g_hostEventCount == 0);
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 2);
    __ExpectEvent(0, SDHostEventCardRemoved, start + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    __ExpectEvent(1, SDHostEventCardInserted, start + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(strstr(g_log, "not stable after") != NULL);
    __ExpectWatch(CR);
    __Teardown();
    printf("SDHCI card detect debounce passed\n");
}

static void
__TestCardDetectPairs(void)
{
    SDRequest_t request;
    uint64_t    start;
    uint32_t    state;

    // Removal and insertion inside the debounce time: both are reported, in
    // order, and no request runs on the card in between.
    __SetupEvents(PRESENT_IDLE);
    start = g_nowUs + 1000;
    __CardAt(start, false);
    __AddPoke(start + 50000, SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __RunUntil(start + 60000);
    request = __Command(13, 0, SDResponseR1);
    __ExpectRejected(&request, OS_ENOENT);
    __RunUntil(start + 50000 + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 2);
    __ExpectEvent(0, SDHostEventCardRemoved, start + 50000 + SDHCI_CARD_DEBOUNCE_US);
    __ExpectEvent(1, SDHostEventCardInserted, start + 50000 + SDHCI_CARD_DEBOUNCE_US);
    __Teardown();

    // The same pair while the worker is busy: the handler saves the removal,
    // the card is back before the worker looks.
    __SetupEvents(PRESENT_IDLE);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CR);
    assert(__CallFastHandler() == IRQSTATUS_HANDLED);
    SDHCIInterruptDeferred(&g_controller);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    g_nowUs += 5000;
    start = g_nowUs;
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 2);
    __ExpectEvent(0, SDHostEventCardRemoved, start + SDHCI_CARD_DEBOUNCE_US);
    __ExpectEvent(1, SDHostEventCardInserted, start + SDHCI_CARD_DEBOUNCE_US);
    __Teardown();

    // Far apart: two separate debounces.
    __SetupEvents(PRESENT_IDLE);
    start = g_nowUs + 1000;
    __CardAt(start, false);
    __CardAt(start + 1000000, true);
    __RunUntil(start + 1000000 + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 2);
    __ExpectEvent(0, SDHostEventCardRemoved, start + SDHCI_CARD_DEBOUNCE_US);
    __ExpectEvent(1, SDHostEventCardInserted, start + 1000000 + SDHCI_CARD_DEBOUNCE_US);
    __Teardown();

    // No event when the settled state equals the known one. An empty slot
    // watches the insertion. A card pushed in and pulled out again inside
    // the debounce time is never reported.
    __SetupEvents(PRESENT_EMPTY);
    assert(!g_controller.CardDetect.Present);
    __ExpectWatch(CI);
    start = g_nowUs + 1000;
    __CardAt(start, true);
    __AddPoke(start + 50000, SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
    __RunUntil(start + 2 * SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 0);
    __ExpectWatch(CI);

    // The handler is set while an insertion is on its way. The card layer
    // reads the card as present, so the settled state is no news.
    start = g_nowUs + 1000;
    __CardAt(start, true);
    __RunUntil(start + 10000);
    assert(g_controller.CardDetect.State == SDHCICardDetectDebouncing);
    assert(__SetHandler(__OnHostEvent) == OS_EOK);
    assert(g_controller.Host.Operations->GetCardState(&g_controller.Host, &state) == OS_EOK);
    assert(state == SD_SLOT_SWITCH_CARD_PRESENT);
    __RunUntil(start + 2 * SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 0);
    __ExpectWatch(CR);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    __Teardown();
    printf("SDHCI card detect pairs passed\n");
}

static void
__ExpectRemovedOnce(
    _In_ uint64_t removedAtUs)
{
    // The request has completed once as removed, after its stop proof, and
    // the event follows the completion.
    assert(g_completions == 1);
    assert(g_result.Status == OS_ENOENT);
    assert((g_result.TransportErrors & SD_TRANSPORT_CARD_REMOVED) != 0);
    assert(g_result.HardwareStopped);
    assert(g_completedAtUs == removedAtUs);
    assert(g_hostEventCount == 0);
    __RunUntil(removedAtUs + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 1);
    __ExpectEvent(0, SDHostEventCardRemoved, removedAtUs + SDHCI_CARD_DEBOUNCE_US);
    assert(strcmp(g_order, "RX") == 0);
    __RunUntil(g_nowUs + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 1 && g_completions == 1);
}

static void
__TestCardRemovedDuringRequest(void)
{
    SDRequest_t request;
    uint64_t    removedAt;
    uint32_t    mark;

    // During a command: the response never comes.
    __SetupEvents(PRESENT_IDLE);
    g_onComplete = __CompleteRecord;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    assert(g_commandCount == 1);
    removedAt = g_commandTimes[0] + 100;
    __CardAt(removedAt, false);
    mark = g_eventCount;
    __RunUntil(removedAt);
    assert(__Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_COMMAND | SDHCI_RESET_DATA, mark) >= 0);
    assert(g_result.TransportErrors == SD_TRANSPORT_CARD_REMOVED);
    assert(g_commandCount == 1);
    assert(strstr(g_log, "card removed while CMD13 ran") != NULL);
    __ExpectRemovedOnce(removedAt);
    __Teardown();

    // During data: no CMD12 is started for the removed card, so the lines
    // are reset once.
    __SetupEvents(PRESENT_IDLE);
    g_onComplete = __CompleteRecord;
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    removedAt = g_commandTimes[0] + 300;
    __CardAt(removedAt, false);
    mark = g_eventCount;
    __RunUntil(removedAt);
    assert(g_commandCount == 1);
    assert(__CountWrites(SDHCI_SOFTWARE_RESET, mark) == 1);
    assert(g_result.ConfirmedBytes == 0);
    __ExpectRemovedOnce(removedAt);
    __Teardown();

    // During the engine's CMD12: the data has arrived, the stop fails.
    __SetupEvents(PRESENT_IDLE);
    g_onComplete = __CompleteRecord;
    request = __Data(18, SDDataRead, 4, SDStopCmd12);
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    __RunUntil(g_commandTimes[0] + 300);
    assert(g_commandCount == 2 && __CommandOf(1) >> SDHCI_COMMAND_INDEX_SHIFT == SDHCI_STOP_OPCODE);
    removedAt = g_commandTimes[1] + 50;
    __CardAt(removedAt, false);
    __RunUntil(removedAt);
    assert(g_commandCount == 2);
    assert(g_result.StopStatus == OS_ENOENT);
    assert(g_result.ConfirmedBytes == 4 * BLOCK_SIZE);
    __ExpectRemovedOnce(removedAt);
    __Teardown();
    printf("SDHCI card removal during a request passed\n");
}

static void
__OnWriteRemoveInFence(
    _In_ uint32_t offset,
    _In_ uint32_t width,
    _In_ uint32_t value)
{
    __OnWrite(offset, width, value);

    // The fence at the end of the request turns the request signals off. The
    // card leaves right then, and a fast handler call takes the removal.
    if (g_removalArmed && offset == SDHCI_INTERRUPT_SIGNAL && value == CR) {
        g_removalArmed = false;
        __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
        __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, __LoadRegister(SDHCI_INTERRUPT_STATUS, 4) | CR);
        assert(__CallFastHandler() == IRQSTATUS_HANDLED);
        SDHCIInterruptDeferred(&g_controller);
    }
}

static void
__OnReadRemoveInReset(
    _In_ uint32_t offset)
{
    uint32_t enabled;

    __OnRead(offset);

    // The card leaves while the full reset runs. The reset has cleared the
    // status enable register, so the host latches nothing.
    if (g_removalArmed && offset == SDHCI_SOFTWARE_RESET && (g_registers[SDHCI_SOFTWARE_RESET] & SDHCI_RESET_ALL) != 0) {
        g_removalArmed = false;
        __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
        enabled = __LoadRegister(SDHCI_INTERRUPT_ENABLE, 4);
        __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, __LoadRegister(SDHCI_INTERRUPT_STATUS, 4) | (CR & enabled));
    }
}

static void
__TestCardChangeInFenceAndReset(void)
{
    SDRequest_t request;
    uint64_t    start;

    // During the fence that ends a request: the request completes as it
    // was, the card bit survives the fence, and the removal is reported once.
    __SetupEvents(PRESENT_IDLE);
    g_onComplete = __CompleteRecord;
    g_onWrite = __OnWriteRemoveInFence;
    g_removalArmed = true;
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __RunUntil(g_nowUs + 1000);
    assert(!g_removalArmed);
    __ExpectResult(OS_EOK, 0);
    start = g_completedAtUs;
    assert(g_controller.CardDetect.State == SDHCICardDetectDebouncing && g_controller.CardDetect.StartUs == start);
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 1);
    __ExpectEvent(0, SDHostEventCardRemoved, start + SDHCI_CARD_DEBOUNCE_US);
    __RunUntil(g_nowUs + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 1 && strcmp(g_order, "RX") == 0);
    __Teardown();

    // During a full reset: nothing is latched, the read after the restore
    // sees the change.
    __SetupEvents(PRESENT_IDLE);
    g_onRead = __OnReadRemoveInReset;
    g_removalArmed = true;
    assert(__HostReset() == OS_EOK);
    assert(!g_removalArmed);
    assert(g_controller.CardDetect.State == SDHCICardDetectDebouncing);
    __ExpectWatch(0);
    start = g_controller.CardDetect.StartUs;
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_US);
    assert(g_hostEventCount == 1);
    __ExpectEvent(0, SDHostEventCardRemoved, start + SDHCI_CARD_DEBOUNCE_US);
    __RunUntil(g_nowUs + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 1);
    __ExpectWatch(CI);
    __Teardown();
    printf("SDHCI card change in a fence and a reset passed\n");
}

static void
__ResetInComplete(
    _In_ SDRequest_t* request)
{
    (void)request;
    __Note('R');
    g_resetBusyReads = FOREVER;
    assert(SDHCIBusReset(&g_controller) == OS_ETIMEOUT);
    assert(g_hostEventCount == 0);
}

static void
__TestFailedEvent(void)
{
    SDBusSettings_t settings;
    SDRequest_t     request;
    uint32_t        clockHz;

    // A reset that does not finish: one event, delivered after the call.
    __SetupEvents(PRESENT_IDLE);
    g_resetBusyReads = FOREVER;
    assert(__HostReset() == OS_ETIMEOUT);
    assert(SDHCIEventHostFailed(&g_controller) && g_hostEventCount == 0);
    __RunUntil(g_nowUs);
    assert(g_hostEventCount == 1 && g_hostEvents[0] == SDHostEventFailed);
    request = __Command(13, 0, SDResponseR1);
    __ExpectRejected(&request, OS_EDEVFAULT);
    settings = __Settings(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EDEVFAULT);

    // The same failure again sends nothing new.
    assert(__HostReset() == OS_ETIMEOUT);
    __RunUntil(g_nowUs + 1000);
    assert(g_hostEventCount == 1);

    // A successful reset makes the host usable, and a new failure is
    // reported again.
    g_resetBusyReads = 3;
    assert(__HostReset() == OS_EOK && !SDHCIEventHostFailed(&g_controller));
    g_resetBusyReads = FOREVER;
    assert(__HostReset() == OS_ETIMEOUT);
    __RunUntil(g_nowUs);
    assert(g_hostEventCount == 2 && g_hostEvents[1] == SDHostEventFailed);
    g_resetBusyReads = 3;
    assert(__HostReset() == OS_EOK);
    __Teardown();

    // A request whose stop cannot be proven: Complete first, then the event.
    __SetupEvents(PRESENT_IDLE);
    g_onComplete = __CompleteRecord;
    g_lineResetBusyReads = FOREVER;
    request = __Command(13, 0, SDResponseR1);
    assert(__Submit(&request) == OS_EOK);
    __RunUntil(g_nowUs + 2000);
    assert(g_completions == 1 && !g_result.HardwareStopped);
    assert(g_hostEventCount == 1 && g_hostEvents[0] == SDHostEventFailed);
    assert(strcmp(g_order, "RF") == 0);
    g_lineResetBusyReads = 0;
    assert(__HostReset() == OS_EOK && !SDHCIEventHostFailed(&g_controller));
    __Teardown();

    // A reset that fails inside Complete: the event waits until Complete
    // has returned.
    __SetupEvents(PRESENT_IDLE);
    g_onComplete = __ResetInComplete;
    request = __Command(13, 0, SDResponseR1);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __RunUntil(g_nowUs + 1000);
    assert(g_hostEventCount == 1 && strcmp(g_order, "RF") == 0);
    g_resetBusyReads = 3;
    assert(__HostReset() == OS_EOK);
    __Teardown();

    // A host without card detect still reports failures, and never a card
    // change.
    __SetupEventsWith(BOARD_FLAGS_ALL & ~SDHCI_BOARD_CARD_DETECT, PRESENT_IDLE);
    assert(g_controller.CardDetect.State == SDHCICardDetectOff);
    assert(g_controller.Interrupt.Masks.StatusEnable == SDHCI_INT_HANDLED);
    assert(g_controller.Interrupt.Masks.SignalEnable == 0);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == 0);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
    __RunUntil(g_nowUs + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 0);
    g_resetBusyReads = FOREVER;
    assert(__HostReset() == OS_ETIMEOUT);
    __RunUntil(g_nowUs);
    assert(g_hostEventCount == 1 && g_hostEvents[0] == SDHostEventFailed);
    g_resetBusyReads = 3;
    assert(__HostReset() == OS_EOK);
    __Teardown();
    printf("SDHCI failed event passed\n");
}

static void
__TestCardDetectHandlerAndTeardown(void)
{
    uint64_t start;
    uint32_t mark;

    // The fast handler takes a card removal like any other status bit: it
    // reads 0x38 and 0x30, acknowledges exactly the enabled bit it saw in one
    // 32-bit write, and signals. Bits that are not enabled stay latched.
    __SetupEvents(PRESENT_IDLE);
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CR | CI | SDHCI_INT_BUFFER_READ_READY);
    mark = g_eventCount;
    assert(__CallFastHandler() == IRQSTATUS_HANDLED);
    assert(g_eventCount == mark + 4);
    assert(g_events[mark].Kind == EventFastRead && g_events[mark].Offset == SDHCI_INTERRUPT_SIGNAL);
    assert(g_events[mark + 1].Kind == EventFastRead && g_events[mark + 1].Offset == SDHCI_INTERRUPT_STATUS);
    assert(g_events[mark + 2].Kind == EventFastWrite && g_events[mark + 2].Offset == SDHCI_INTERRUPT_STATUS);
    assert(g_events[mark + 2].Width == 4 && g_events[mark + 2].Value == CR);
    assert(g_events[mark + 3].Kind == EventSignal);
    assert(__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) == (CI | SDHCI_INT_BUFFER_READ_READY));
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == CR);

    // A request does not take the card bit, the fence does not drop it.
    assert(SDHCIInterruptTake(&g_controller) == 0);
    assert(SDHCIInterruptFence(&g_controller) == OS_EOK);
    assert(atomic_load(&g_controller.Interrupt.Shared.Pending) == CR);
    assert(SDHCIInterruptTakeCardBits(&g_controller) == CR);

    // A foreign interrupt on the shared line: nothing enabled is set, so the
    // handler reads twice and writes nothing.
    mark = g_eventCount;
    assert(__CallFastHandler() == IRQSTATUS_NOT_HANDLED);
    assert(g_eventCount == mark + 2);
    assert(__Find(EventFastWrite, SDHCI_INTERRUPT_STATUS, ANY_VALUE, mark) < 0);
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, 0);
    __Teardown();

    // Teardown during a debounce: the handler is cleared, the debounce work
    // is removed and the card bits are off. A card bit that arrives later
    // reaches nobody.
    __SetupEvents(PRESENT_IDLE);
    start = g_nowUs + 1000;
    __CardAt(start, false);
    __RunUntil(start + 50000);
    assert(g_controller.CardDetect.State == SDHCICardDetectDebouncing && g_controller.CardDetect.Work.HostScheduled);
    assert(SDHCIWorkerStart(&g_controller) == OS_EOK);
    g_controller.Worker.State = SDHCIWorkerStopping;
    g_jobEntry(g_jobArgument, NULL);
    assert(SDHCIWorkerStop(&g_controller) == OS_EOK);
    assert(g_controller.Events.Handler == NULL && g_controller.Events.Count == 0);
    assert(g_controller.CardDetect.State == SDHCICardDetectOff && !g_controller.CardDetect.Work.HostScheduled);
    assert(g_controller.Worker.Work == NULL);
    assert(strstr(g_log, "work items that did not run") == NULL);
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == SDHCI_INT_HANDLED);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == 0);
    atomic_fetch_or(&g_controller.Interrupt.Shared.Pending, CI);
    __RunUntil(g_nowUs + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 0);
    __Teardown();

    // Card detect and a write delay are refused together.
    __PrepareOnly(__DefaultCapabilities());
    g_delayLimitHz = 400000;
    assert(SDHCIInterruptSetup(&g_controller, EVENT_DESCRIPTOR) == OS_ENOTSUPPORTED);
    assert(strstr(g_log, "write delay") != NULL);
    g_delayLimitHz = 0;
    __Teardown();
    printf("SDHCI card detect handler and teardown passed\n");
}

static void
__TestRemovalAtDebounceLimit(void)
{
    SDRequest_t request;
    uint64_t    start;
    uint32_t    i;

    // An insertion whose signal keeps the debounce alive. The card layer
    // sets its handler while the card reads present, so requests are allowed
    // and one is accepted.
    __SetupEvents(PRESENT_EMPTY);
    g_onComplete = __CompleteRecord;
    start = g_nowUs + 1000;
    __CardAt(start, true);
    for (i = 1; i <= 8; i++) {
        __AddPoke(start + i * 100000ULL, SDHCI_PRESENT_STATE, 4, (i & 1U) != 0 ? PRESENT_EMPTY : PRESENT_IDLE);
    }
    __RunUntil(start + 900000);
    assert(g_controller.CardDetect.State == SDHCICardDetectDebouncing);
    assert(__SetHandler(__OnHostEvent) == OS_EOK);
    assert(g_controller.CardDetect.Present);
    request = __Command(13, 0, SDResponseR1);
    request.CommandTimeoutUs = 500000;
    assert(__Submit(&request) == OS_EOK);

    // The card is pulled, and the first absent read is the one at the
    // limit. The settle waits one step, so the request completes as removed
    // first, and the event follows in the next step at the same time.
    __AddPoke(start + SDHCI_CARD_DEBOUNCE_LIMIT_US, SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_completions == 1);
    assert(g_result.Status == OS_ENOENT && g_result.TransportErrors == SD_TRANSPORT_CARD_REMOVED);
    assert(g_result.HardwareStopped);
    assert(g_completedAtUs == start + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 1);
    __ExpectEvent(0, SDHostEventCardRemoved, start + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(strcmp(g_order, "RX") == 0);
    __ExpectWatch(CI);
    __RunUntil(g_nowUs + 2 * SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 1 && g_completions == 1);
    __Teardown();
    printf("SDHCI removal at the debounce limit passed\n");
}

static bool g_failCardWatch;

static oserr_t
__Write32FailingCardWatch(
    _In_ SDHCIController_t* controller,
    _In_ uint32_t           offset,
    _In_ uint32_t           value)
{
    // The signal enable write that starts watching for an insertion fails
    // once.
    if (g_failCardWatch && offset == SDHCI_INTERRUPT_SIGNAL && value == CI) {
        g_failCardWatch = false;
        return OS_EDEVFAULT;
    }
    return SDHCIStandardWrite32(controller, offset, value);
}

static void
__TestCardDetectFailure(void)
{
    SDRequest_t request;
    uint64_t    start;

    // The debounce cannot be scheduled after a removal. Card detect fails,
    // the removal it has seen is reported at once, and requests stay
    // refused because the card layer now knows no card.
    __SetupEvents(PRESENT_IDLE);
    g_controller.CardDetect.Work.Function = NULL;
    start = g_nowUs + 1000;
    __CardAt(start, false);
    __RunUntil(start);
    assert(g_controller.CardDetect.State == SDHCICardDetectFailed);
    assert(strstr(g_log, "scheduling the card detect debounce failed, card changes are no longer followed") != NULL);
    assert(g_hostEventCount == 1);
    __ExpectEvent(0, SDHostEventCardRemoved, start);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == 0);
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == SDHCI_INT_HANDLED);
    request = __Command(13, 0, SDResponseR1);
    __ExpectRejected(&request, OS_ENOENT);

    // A card that comes back is not seen. The card layer can read the state
    // itself by setting its handler again, and then requests run.
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __RunUntil(g_nowUs + SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 1);
    __ExpectRejected(&request, OS_ENOENT);
    assert(__SetHandler(__OnHostEvent) == OS_EOK);
    __Plan(0, 100, CC);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);

    // A removal bit that still arrives is reported at once as well.
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
    atomic_fetch_or(&g_controller.Interrupt.Shared.Pending, CR);
    start = g_nowUs;
    __RunUntil(start);
    assert(g_hostEventCount == 2);
    __ExpectEvent(1, SDHostEventCardRemoved, start);
    __Teardown();

    // The watch for the next insertion cannot be enabled after a removal.
    // The removal is reported, the state says that card detect has failed,
    // and an inserted card is not seen.
    __SetupEvents(PRESENT_IDLE);
    g_variant.Write32 = __Write32FailingCardWatch;
    g_failCardWatch = true;
    start = g_nowUs + 1000;
    __CardAt(start, false);
    __RunUntil(start + SDHCI_CARD_DEBOUNCE_US);
    assert(!g_failCardWatch);
    assert(g_hostEventCount == 1);
    __ExpectEvent(0, SDHostEventCardRemoved, start + SDHCI_CARD_DEBOUNCE_US);
    assert(g_controller.CardDetect.State == SDHCICardDetectFailed);
    assert(strstr(g_log, "enabling the card detect interrupt failed, card changes are no longer followed") != NULL);
    assert(strstr(g_log, "card detect stopped") == NULL);
    __CardAt(g_nowUs + 1000, true);
    __RunUntil(g_nowUs + 2 * SDHCI_CARD_DEBOUNCE_LIMIT_US);
    assert(g_hostEventCount == 1);
    __ExpectRejected(&request, OS_ENOENT);
    __Teardown();
    printf("SDHCI card detect failure passed\n");
}

static void
__LatchInsertionOnEnable(
    _In_ uint32_t offset,
    _In_ uint32_t width,
    _In_ uint32_t value)
{
    // A card goes in right after the insertion bit is enabled.
    (void)width;
    if (offset == SDHCI_INTERRUPT_ENABLE && (value & CI) != 0) {
        __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, __LoadRegister(SDHCI_INTERRUPT_STATUS, 4) | CI);
    }
}

static void
__ExpectCardBitAccesses(
    _In_ uint32_t mark,
    _In_ uint32_t bits,
    _In_ uint32_t acknowledged)
{
    const struct Event* access;
    uint32_t            found = 0;
    uint32_t            i;
    // Signal, status read, status enable, status read, acknowledge.
    const struct Event  expected[] = {
        { EventWrite, SDHCI_INTERRUPT_SIGNAL, 4, bits },
        { EventRead, SDHCI_INTERRUPT_STATUS, 4, ANY_VALUE },
        { EventWrite, SDHCI_INTERRUPT_ENABLE, 4, SDHCI_INT_HANDLED | bits },
        { EventRead, SDHCI_INTERRUPT_STATUS, 4, ANY_VALUE },
        { EventWrite, SDHCI_INTERRUPT_STATUS, 4, acknowledged }
    };

    for (i = mark; i < g_eventCount; i++) {
        access = &g_events[i];
        if (access->Kind != EventRead && access->Kind != EventWrite) {
            continue;
        }
        assert(found < 5);
        assert(access->Kind == expected[found].Kind && access->Offset == expected[found].Offset);
        assert(access->Width == 4);
        assert(expected[found].Value == ANY_VALUE || access->Value == expected[found].Value);
        found++;
    }
    assert(found == 5);
}

static void
__TestCardBitChange(void)
{
    uint32_t latched;
    uint32_t mark;

    // A removal latched just before the removal bit is turned off. The host
    // drops the status bit when its enable bit clears, so it must be read
    // before the status enable write.
    __SetupEvents(PRESENT_IDLE);
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CR);
    mark = g_eventCount;
    assert(SDHCIInterruptSetCardBits(&g_controller, 0, &latched) == OS_EOK);
    assert(latched == CR);
    assert(__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) == 0);
    __ExpectCardBitAccesses(mark, 0, CR);

    // An insertion latched right after its bit is enabled is seen by the
    // second read.
    g_onWrite = __LatchInsertionOnEnable;
    mark = g_eventCount;
    assert(SDHCIInterruptSetCardBits(&g_controller, CI, &latched) == OS_EOK);
    assert(latched == CI);
    assert(__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) == 0);
    __ExpectCardBitAccesses(mark, CI, CI);
    g_onWrite = __OnWrite;
    __Teardown();
    printf("SDHCI card bit change passed\n");
}

// ---------------------------------------------------------------------------
// Tuning
// ---------------------------------------------------------------------------

// Host control 2 at HS200 on a slot at 1.8 V, before tuning.
#define HS200_CONTROL2 (SDHCI_HOST_CONTROL2_1V8_ENABLE | SDHCI_HOST_CONTROL2_UHS_SDR104)
#define TUNING_BITS    (SDHCI_HOST_CONTROL2_EXEC_TUNING | SDHCI_HOST_CONTROL2_TUNED_CLOCK)
// CMD21 with an R1 response and data present, and the transfer mode of one
// read without DMA, as the engine writes them in one 32-bit word.
#define TUNING_COMMAND ((21U << SDHCI_COMMAND_INDEX_SHIFT) | SDHCI_COMMAND_RESPONSE_48 | \
                        SDHCI_COMMAND_CRC_CHECK | SDHCI_COMMAND_INDEX_CHECK | SDHCI_COMMAND_DATA_PRESENT)
#define TUNING_WORD    ((TUNING_COMMAND << SDHCI_COMMAND_WORD_SHIFT) | SDHCI_TRANSFER_READ)
// The time the card layer gives the whole tuning: 40 blocks of 50 ms.
#define TUNING_TIME_US 2000000U

static oserr_t
__SignalAt180(
    _In_  SDHCIController_t* controller,
    _Out_ enum SDBusSignal*  signalOut)
{
    (void)controller;
    *signalOut = SDBusSignal180;
    return OS_EOK;
}

// A host that tunes: version 3.00 with the high capabilities word
// capabilities1, which lists SDR104, a board that allows HS200 and a slot at
// 1.8 V. The bus runs at HS200 and 200 MHz on four lines. boardFlags says
// which PCI slot flags the test slot keeps.
static void
__SetupTuningHost(
    _In_ uint32_t boardFlags,
    _In_ uint32_t capabilities1)
{
    SDBusSettings_t settings = {
        .ClockHz = 200000000U,
        .Width = SDBusWidth4,
        .Timing = SDBusTimingMmcHs200,
        .Power = SDBusPowerOn,
        .Device = SDBusDeviceMmc,
        .Signal = SDBusSignal180
    };
    uint32_t        clockHz;

    __DefaultHost();
    __StoreRegister(SDHCI_CAPABILITIES1, 4, capabilities1);
    __ResetTest();
    g_variant.WriteDelayUs = __TestWriteDelayUs;
    g_boardFlags = boardFlags | SDHCI_BOARD_MMC_HS200;
    g_board.DescribeBoard = __DescribeTestBoard;
    g_board.SelectSignalVoltage = __SignalAt180;
    __Prepare(&g_controller);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __StartPrepared();
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) != 0);
    // The engine tunes at HS200 only, so that is its one tuning timing.
    assert(g_controller.Host.Limits.TuningTimings == SD_HOST_TIMING_MMC_HS200);
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EOK);
    assert(clockHz == 200000000U);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
}

// The tuning host of a re-tuning mode 1 host (the mode field is zero), as
// in most cases below.
static void
__SetupTuningWith(
    _In_ uint32_t boardFlags)
{
    __SetupTuningHost(boardFlags, SDHCI_CAPS1_SDR104);
}

static void
__SetupTuning(void)
{
    __SetupTuningWith(BOARD_FLAGS_ALL);
}

// The tuning request of host.h: CMD21, R1, one block, no buffer, no stop.
static SDRequest_t
__Tuning(
    _In_ uint32_t blockSize)
{
    SDRequest_t request = __Command(21, 0, SDResponseR1);

    request.Direction = SDDataTuning;
    request.BlockSize = blockSize;
    request.BlockCount = 1;
    request.DataTimeoutUs = TUNING_TIME_US;
    return request;
}

// Exactly the writes from event start up to event end, in this order.
static void
__ExpectWritesBetween(
    _In_ uint32_t                    start,
    _In_ uint32_t                    end,
    _In_ const struct ExpectedWrite* expected,
    _In_ uint32_t                    count)
{
    uint32_t found = 0;
    uint32_t i;

    for (i = start; i < end; i++) {
        if (g_events[i].Kind != EventWrite) {
            continue;
        }
        assert(found < count);
        assert(g_events[i].Offset == expected[found].Offset);
        assert(g_events[i].Width == expected[found].Width);
        assert(g_events[i].Value == expected[found].Value);
        found++;
    }
    assert(found == count);
}

// Event index of the nth write of the tuning command word from start on.
static uint32_t
__TuningWriteEvent(
    _In_ uint32_t start,
    _In_ uint32_t number)
{
    int index = (int)start - 1;
    uint32_t i;

    for (i = 0; i <= number; i++) {
        index = __Find(EventWrite, SDHCI_TRANSFER_MODE_COMMAND, TUNING_WORD, (uint32_t)index + 1);
        assert(index >= 0);
    }
    return (uint32_t)index;
}

// A successful tuning with interrupts: the register writes of every round,
// then the end of tuning. start is the event count before Submit.
static void
__ExpectTuningWrites(
    _In_ uint32_t start,
    _In_ uint32_t rounds,
    _In_ uint32_t blockSize)
{
    const SDHCIInterruptMasks_t* masks = &g_controller.Interrupt.Masks;
    uint32_t                     blockWord = blockSize | (1U << SDHCI_BLOCK_COUNT_WORD_SHIFT);
    uint32_t                     previous;
    uint32_t                     current;
    uint32_t                     round;

    // Begin: Execute Tuning, both enables limited to Buffer Read Ready.
    // Then the first command: the fence clears the tuning bit, the arm sets
    // its signal, then block size, argument, and the command with data
    // present and a read without DMA. No ADMA address, no timeout control.
    {
        const struct ExpectedWrite expected[] = {
            { SDHCI_HOST_CONTROL2, 2, HS200_CONTROL2 | SDHCI_HOST_CONTROL2_EXEC_TUNING },
            { SDHCI_INTERRUPT_SIGNAL, 4, 0 },
            { SDHCI_INTERRUPT_ENABLE, 4, BRR },
            { SDHCI_INTERRUPT_STATUS, 4, BRR },
            { SDHCI_INTERRUPT_SIGNAL, 4, BRR },
            { SDHCI_BLOCK_SIZE_COUNT, 4, blockWord },
            { SDHCI_ARGUMENT, 4, 0 },
            { SDHCI_TRANSFER_MODE_COMMAND, 4, TUNING_WORD }
        };
        current = __TuningWriteEvent(start, 0);
        __ExpectWritesBetween(start, current + 1, expected, 8);
    }

    // Every further round: the fence switches the armed bit off and clears
    // it, then the same writes as the first command.
    for (round = 1; round < rounds; round++) {
        const struct ExpectedWrite expected[] = {
            { SDHCI_INTERRUPT_SIGNAL, 4, 0 },
            { SDHCI_INTERRUPT_STATUS, 4, BRR },
            { SDHCI_INTERRUPT_SIGNAL, 4, BRR },
            { SDHCI_BLOCK_SIZE_COUNT, 4, blockWord },
            { SDHCI_ARGUMENT, 4, 0 },
            { SDHCI_TRANSFER_MODE_COMMAND, 4, TUNING_WORD }
        };
        previous = current;
        current = __TuningWriteEvent(start, round);
        __ExpectWritesBetween(previous + 1, current + 1, expected, 6);
    }

    // The end: the normal enables come back, then the fence of Finish. Host
    // control 2 is not written, Sampling Clock Select stays.
    {
        const struct ExpectedWrite expected[] = {
            { SDHCI_INTERRUPT_SIGNAL, 4, masks->SignalEnable },
            { SDHCI_INTERRUPT_ENABLE, 4, masks->StatusEnable },
            { SDHCI_INTERRUPT_STATUS, 4, SDHCI_INT_HANDLED }
        };
        __ExpectWritesBetween(current + 1, g_completedEvent, expected, 3);
    }
}

// The host after a tuning: the normal enables, and the request bits off.
static void
__ExpectTuningEnded(void)
{
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == g_controller.Interrupt.Masks.StatusEnable);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == g_controller.Interrupt.Masks.SignalEnable);
    assert(g_controller.Interrupt.Mode == SDHCIInterruptModeRequests);
    assert(g_controller.Interrupt.State == SDHCIInterruptDisarmed);
    assert(g_controller.Request.Tuning.State == SDHCITuningIdle);
}

// The fields every tuning result has: no response, no card errors, no bytes.
static void
__ExpectTuningResult(
    _In_ oserr_t  status,
    _In_ uint32_t transportErrors)
{
    __ExpectResult(status, transportErrors);
    assert(g_result.Response[0] == 0 && g_result.Response[1] == 0);
    assert(g_result.Response[2] == 0 && g_result.Response[3] == 0);
    assert(g_result.CardErrors == 0 && g_result.ConfirmedBytes == 0);
    assert(g_result.HardwareStopped);
}

static void
__RunTuningOnce(
    _In_ uint32_t rounds,
    _In_ uint32_t blockSize)
{
    SDRequest_t request;
    uint32_t    start;

    __SetupTuning();
    g_tuningCommandsToEnd = rounds;
    request = __Tuning(blockSize);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_EOK, 0);
    assert(g_tuningCount == rounds && g_commandCount == 0);
    __ExpectTuningWrites(start, rounds, blockSize);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == (HS200_CONTROL2 | SDHCI_HOST_CONTROL2_TUNED_CLOCK));
    assert(__Find(EventWrite, SDHCI_ADMA_ADDRESS, ANY_VALUE, start) < 0);
    assert(__Find(EventWrite, SDHCI_TIMEOUT_CONTROL, ANY_VALUE, start) < 0);
    assert(__Find(EventWrite, SDHCI_SOFTWARE_RESET, ANY_VALUE, start) < 0);
    __ExpectTuningEnded();
    __Teardown();
}

static void
__TestTuningSuccess(void)
{
    SDRequest_t request;

    // One block, five blocks, and the most the procedure sends. The block
    // size is what the card layer asks for: 128 bytes on eight lines and 64
    // on four.
    __RunTuningOnce(1, 128);
    __RunTuningOnce(5, 64);
    __RunTuningOnce(SDHCI_TUNING_COMMAND_LIMIT, 128);
    assert(strstr(g_log, "SDHCI 7: tuned after 40 tuning blocks") != NULL);

    // A tuning command waits for the CMD line only, as in Linux. A host that
    // shows the DAT lines busy between tuning blocks still tunes.
    __SetupTuning();
    g_tuningCommandsToEnd = 2;
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE | SDHCI_PRESENT_DATA_INHIBIT);
    request = __Tuning(128);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_EOK, 0);
    assert(g_tuningCount == 2);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __Teardown();
    printf("SDHCI tuning success passed\n");
}

static void
__TestTuningNoSamplingPoint(void)
{
    SDRequest_t request;
    uint32_t    start;

    // The host ends tuning without Sampling Clock Select. The last block has
    // arrived, so there is no line reset and no CMD12.
    __SetupTuning();
    g_tuningCommandsToEnd = 3;
    g_tuningFindsPoint = false;
    request = __Tuning(128);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_EDEVFAULT, 0);
    assert(g_tuningCount == 3 && g_commandCount == 0);
    assert(__Find(EventWrite, SDHCI_SOFTWARE_RESET, ANY_VALUE, start) < 0);
    assert((__LoadRegister(SDHCI_HOST_CONTROL2, 2) & TUNING_BITS) == 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
    assert(strstr(g_log, "tuning found no sampling point after 3 tuning blocks (host control 2 0x000b)") != NULL);
    __ExpectTuningEnded();
    __Teardown();

    // Execute Tuning never clears: the engine stops after 40 commands and
    // clears both bits itself.
    __SetupTuning();
    g_tuningCommandsToEnd = FOREVER;
    request = __Tuning(128);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_EDEVFAULT, 0);
    assert(g_tuningCount == SDHCI_TUNING_COMMAND_LIMIT && g_commandCount == 0);
    assert(__Find(EventWrite, SDHCI_SOFTWARE_RESET, ANY_VALUE, start) < 0);
    assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, HS200_CONTROL2, __TuningWriteEvent(start, 39)) >= 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
    assert(strstr(g_log, "tuning did not end within 40 tuning blocks (host control 2 0x004b)") != NULL);
    __ExpectTuningEnded();
    __Teardown();
    printf("SDHCI tuning without a sampling point passed\n");
}

static void
__TestTuningTimeout(void)
{
    SDRequest_t request;
    uint32_t    start;
    int         clear;
    int         lineReset;
    int         enables;
    int         stop;

    // The third block never arrives. After 50 ms: the tuning bits are
    // cleared and the enables restored, then the line reset, then CMD12
    // because the card may still be sending.
    __SetupTuning();
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockMissingAt = 3;
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    request = __Tuning(128);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ETIMEOUT, SD_TRANSPORT_DATA_TIMEOUT);
    assert(g_result.StopStatus == OS_EOK);
    assert(g_tuningCount == 3 && g_commandCount == 1);
    assert(((__CommandOf(0) & SDHCI_COMMAND_INDEX_MASK) >> SDHCI_COMMAND_INDEX_SHIFT) == SDHCI_STOP_OPCODE);
    assert(g_commandTimes[0] >= g_tuningTimes[2] + SDHCI_TUNING_BLOCK_TIMEOUT_US);
    clear = __Find(EventWrite, SDHCI_HOST_CONTROL2, HS200_CONTROL2, start);
    enables = __Find(EventWrite, SDHCI_INTERRUPT_ENABLE, g_controller.Interrupt.Masks.StatusEnable, start);
    lineReset = __Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_COMMAND | SDHCI_RESET_DATA, start);
    stop = __Find(EventWrite, SDHCI_TRANSFER_MODE_COMMAND, g_commandWords[0], start);
    assert(clear >= 0 && enables > clear && lineReset > enables && stop > lineReset);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
    assert(strstr(g_log, "CMD21 (argument 0x00000000, tuning, 1 blocks) failed") != NULL);
    assert(strstr(g_log, "host control 2 0x004b, 2 tuning blocks") != NULL);
    __ExpectTuningEnded();
    __Teardown();

    // DataTimeoutUs runs out before the block wait: a software deadline,
    // at the time the card layer gave.
    __SetupTuning();
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockMissingAt = 1;
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    request = __Tuning(64);
    request.DataTimeoutUs = 30000;
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_tuningCount == 1 && g_commandCount == 1);
    assert(g_commandTimes[0] >= g_tuningTimes[0] + 30000 && g_commandTimes[0] < g_tuningTimes[0] + 31000);
    __ExpectTuningEnded();
    __Teardown();

    // Blocks that come slowly use up DataTimeoutUs during the rounds.
    __SetupTuning();
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockDelayUs = 10000;
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    request = __Tuning(64);
    request.DataTimeoutUs = 35000;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_tuningCount == 4 && g_commandCount == 1);
    __ExpectTuningEnded();
    __Teardown();
    printf("SDHCI tuning timeouts passed\n");
}

static void
__ExpectTuningRefused(
    _In_ SDRequest_t* request,
    _In_ const char*  reason)
{
    char line[160];

    __ExpectRejected(request, OS_EINVALPARAMS);
    snprintf(line, sizeof(line), "CMD21 refused: %s", reason);
    assert(strstr(g_log, line) != NULL);
}

static void
__TestTuningRefused(void)
{
    SDRequest_t     request;
    SDBusSettings_t settings;
    uint32_t        clockHz;

    __SetupTuning();
    request = __Tuning(128); request.ResponseType = SDResponseR1b;
    __ExpectTuningRefused(&request, "tuning request without an R1 response");
    request = __Tuning(128); request.BlockCount = 2;
    __ExpectTuningRefused(&request, "tuning request with a block count other than 1");
    request = __Tuning(0);
    __ExpectTuningRefused(&request, "tuning block size outside the host limits");
    request = __Tuning(1024);
    __ExpectTuningRefused(&request, "tuning block size outside the host limits");
    request = __Tuning(128); request.Data.Segments = g_segments; request.Data.SegmentCount = 1;
    __ExpectTuningRefused(&request, "tuning request with a data buffer");
    request = __Tuning(128); request.Data.Length = 128;
    __ExpectTuningRefused(&request, "tuning request with a data buffer");
    request = __Tuning(128); request.StopPolicy = SDStopAutoCmd12;
    __ExpectTuningRefused(&request, "tuning request with a stop policy");
    request = __Tuning(128); request.DataTimeoutUs = 0;
    __ExpectTuningRefused(&request, "zero data timeout for a tuning request");

    // The bus back at high speed: the host lists HS200, but does not run it.
    settings = g_controller.Bus.Settings;
    settings.Timing = SDBusTimingHighSpeed;
    settings.ClockHz = 52000000U;
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EOK);
    request = __Tuning(128);
    __ExpectTuningRefused(&request, "tuning request, and the bus runs at a timing without tuning");
    __Teardown();
    printf("SDHCI tuning refusals passed\n");
}

// A host that lists both HS200 and HS400 with enhanced strobe: version 3.00
// with SDR104 and eight lines in an embedded slot at 1.8 V, a variant with
// the strobe switch and a board that allows both timings. While the bus runs
// at HS400 with enhanced strobe, a tuning request is refused at Submit. The
// host samples with the device's strobe there and has nothing to tune.
static void
__TestTuningRefusedAtHs400Es(void)
{
    SDBusSettings_t settings = {
        .ClockHz = 200000000U,
        .Width = SDBusWidth8,
        .Timing = SDBusTimingMmcHs400Es,
        .Power = SDBusPowerOn,
        .Device = SDBusDeviceMmc,
        .Signal = SDBusSignal180
    };
    SDRequest_t     request;
    uint32_t        clockHz;

    __DefaultHost();
    __SetHost(SDHCI_SPEC_300, __DefaultCapabilities() | SDHCI_CAPS_8BIT |
        (SDHCI_CAPS_SLOT_EMBEDDED << SDHCI_CAPS_SLOT_TYPE_SHIFT));
    __StoreRegister(SDHCI_CAPABILITIES1, 4, SDHCI_CAPS1_SDR104);
    __ResetTest();
    g_variant.WriteDelayUs = __TestWriteDelayUs;
    g_variant.Flags |= SDHCI_VARIANT_ENHANCED_STROBE;
    g_boardFlags = BOARD_FLAGS_ALL | SDHCI_BOARD_MMC_HS200 | SDHCI_BOARD_MMC_HS400_ES;
    g_board.DescribeBoard = __DescribeTestBoard;
    g_board.SelectSignalVoltage = __SignalAt180;
    __Prepare(&g_controller);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __StartPrepared();
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS200) != 0);
    assert((g_controller.Host.Limits.Timings & SD_HOST_TIMING_MMC_HS400_ES) != 0);
    // HS400 with enhanced strobe samples with the strobe and never tunes.
    assert(g_controller.Host.Limits.TuningTimings == SD_HOST_TIMING_MMC_HS200);
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EOK);
    request = __Tuning(128);
    __ExpectTuningRefused(&request, "tuning request, and the bus runs at a timing without tuning");
    assert(g_commandCount == 0);
    __Teardown();
    printf("SDHCI tuning refused at HS400 with enhanced strobe passed\n");
}

static void
__TestTuningPolled(void)
{
    SDRequest_t request;
    uint32_t    start;

    // A write delay at 200 MHz makes the request polled. No signal enable
    // write carries the tuning bit, and the status register is read.
    __SetupTuningWith(BOARD_FLAGS_ALL & ~SDHCI_BOARD_CARD_DETECT);
    g_delayLimitHz = 200000000U;
    g_tuningCommandsToEnd = 5;
    request = __Tuning(128);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    assert(g_controller.Request.Polled);
    __Run();
    __ExpectTuningResult(OS_EOK, 0);
    assert(g_tuningCount == 5);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_SIGNAL, BRR, start) < 0);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_ENABLE, BRR, start) >= 0);
    assert(g_signals == 0 && g_statusReadCount > 5);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == (HS200_CONTROL2 | SDHCI_HOST_CONTROL2_TUNED_CLOCK));
    __ExpectTuningEnded();
    __Teardown();

    // A polled block that never arrives times out the same way.
    __SetupTuningWith(BOARD_FLAGS_ALL & ~SDHCI_BOARD_CARD_DETECT);
    g_delayLimitHz = 200000000U;
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockMissingAt = 2;
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    request = __Tuning(128);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ETIMEOUT, SD_TRANSPORT_DATA_TIMEOUT);
    assert(g_tuningCount == 2 && g_commandCount == 1);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
    __ExpectTuningEnded();
    __Teardown();
    printf("SDHCI polled tuning passed\n");
}

static void
__TestTuningStop(void)
{
    SDRequest_t request;
    uint32_t    start;

    // A stop while the first block is on its way: the tuning bits are
    // cleared, the lines reset, and CMD12 ends the block the card may still
    // send.
    __SetupTuning();
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockDelayUs = 1000;
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    request = __Tuning(128);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    assert(g_tuningCount == 1 && g_controller.Request.Phase == SDHCIPhaseTuningBlock);
    assert(__Stop(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ECANCELLED, 0);
    assert(g_commandCount == 1);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
    __ExpectTuningEnded();
    __Teardown();

    // A stop before the first command: the tuning never began, so host
    // control 2 and the enables were never touched, and nothing is written
    // to the card.
    __SetupTuning();
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE | SDHCI_PRESENT_COMMAND_INHIBIT);
    request = __Tuning(128);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    assert(__Stop(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ECANCELLED, 0);
    assert(g_tuningCount == 0 && g_commandCount == 0);
    assert(__CountWrites(SDHCI_HOST_CONTROL2, start) == 0 && __CountWrites(SDHCI_INTERRUPT_ENABLE, start) == 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __ExpectTuningEnded();
    __Teardown();
    printf("SDHCI tuning stop passed\n");
}

static void
__SetupTuningEvents(void)
{
    __SetupTuning();
    g_hostEventCount = 0;
    g_inOperation = false;
    g_inWork = false;
    g_removalArmed = false;
    g_debounceStep = g_controller.CardDetect.Work.Function;
    g_controller.CardDetect.Work.Function = __WrappedDebounceStep;
    assert(__SetHandler(__OnHostEvent) == OS_EOK);
}

static void
__TestTuningCardRemoved(void)
{
    SDRequest_t request;
    uint32_t    start;

    // The card leaves during tuning. The host latches no removal, as only
    // the tuning bit is enabled, and the block never comes. The end of
    // tuning reads the present state and finds the slot empty: the request
    // ends as removed, without CMD12, and the event follows it.
    __SetupTuningEvents();
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockMissingAt = 2;
    request = __Tuning(128);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __CardAt(g_nowUs + 500, false);
    __Run();
    __ExpectTuningResult(OS_ENOENT, SD_TRANSPORT_CARD_REMOVED | SD_TRANSPORT_DATA_TIMEOUT);
    assert(g_tuningCount == 2 && g_commandCount == 0 && g_result.StopStatus == OS_EOK);
    assert(g_completedAtUs >= g_tuningTimes[1] + SDHCI_TUNING_BLOCK_TIMEOUT_US);
    assert(__CountWrites(SDHCI_INTERRUPT_ENABLE, start) >= 2);
    assert(g_hostEventCount == 1 && g_hostEvents[0] == SDHostEventCardRemoved);
    assert(g_hostEventTimes[0] > g_completedAtUs);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == HS200_CONTROL2);
    assert(g_controller.Interrupt.Mode == SDHCIInterruptModeRequests);
    assert(g_controller.Request.Tuning.State == SDHCITuningIdle);
    __Teardown();

    // The card leaves after the last block, and the tuning succeeds. The
    // end finds the slot empty all the same: removed, not tuned.
    __SetupTuningEvents();
    g_tuningCommandsToEnd = 3;
    g_tuningBlockDelayUs = 1000;
    request = __Tuning(128);
    assert(__Submit(&request) == OS_EOK);
    __CardAt(g_nowUs + 2500, false);
    __Run();
    __ExpectTuningResult(OS_ENOENT, SD_TRANSPORT_CARD_REMOVED);
    assert(g_tuningCount == 3 && g_commandCount == 0);
    assert(g_hostEventCount == 1 && g_hostEvents[0] == SDHostEventCardRemoved);
    assert(g_hostEventTimes[0] > g_completedAtUs);
    __Teardown();

    // A removal latched just before tuning began is kept. The limit of the
    // enables would make the host drop it, so it is saved for card detect,
    // and the enables keep only the tuning bit until the end.
    __SetupTuningEvents();
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockDelayUs = 1000;
    g_deliverInterrupts = false;
    request = __Tuning(128);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_EMPTY);
    __StoreRegister(SDHCI_INTERRUPT_STATUS, 4, CR);
    __Run();
    __ExpectTuningResult(OS_ENOENT, SD_TRANSPORT_CARD_REMOVED);
    assert(g_tuningCount == 1 && g_commandCount == 0);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_STATUS, CR, start) >= 0);
    // The limit and the restore, nothing in between: card detect changed
    // its masks while tuning ran, without writing the enables.
    assert(__CountWrites(SDHCI_INTERRUPT_ENABLE, start) - __CountWrites(SDHCI_INTERRUPT_ENABLE, g_completedEvent)
        == 2);
    assert(g_hostEventCount == 1 && g_hostEvents[0] == SDHostEventCardRemoved);
    __Teardown();
    printf("SDHCI card removed during tuning passed\n");
}

static void
__TestRequestsAfterTuning(void)
{
    SDRequest_t request;
    uint32_t    start;

    // A data read after a tuning runs as always, with the normal enables and
    // Sampling Clock Select still set.
    __SetupTuning();
    request = __Tuning(128);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_EOK, 0);
    g_completions = 0;
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_result.ConfirmedBytes == BLOCK_SIZE);
    assert(__ModeOf(0) == (SDHCI_TRANSFER_DMA | SDHCI_TRANSFER_READ));
    assert(__Find(EventWrite, SDHCI_ADMA_ADDRESS, ANY_VALUE, start) >= 0);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_SIGNAL, SDHCI_INT_HANDLED | CR, start) >= 0);
    assert(__CountWrites(SDHCI_HOST_CONTROL2, start) == 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == (HS200_CONTROL2 | SDHCI_HOST_CONTROL2_TUNED_CLOCK));

    // A failed data read resets the CMD and DAT lines only. The sampling
    // point stays tuned, so the card layer may try again at HS200.
    g_completions = 0;
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(1, 100, CC);
    __Plan(1, 300, SDHCI_INT_DATA_CRC);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EDEVFAULT, SD_TRANSPORT_DATA_CRC);
    assert(__Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_COMMAND | SDHCI_RESET_DATA, start) >= 0);
    assert(__CountWrites(SDHCI_HOST_CONTROL2, start) == 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == (HS200_CONTROL2 | SDHCI_HOST_CONTROL2_TUNED_CLOCK));
    __Teardown();
    printf("SDHCI requests after tuning passed\n");
}

// ---------------------------------------------------------------------------
// Tuning of an SD card
// ---------------------------------------------------------------------------

// CMD19 with an R1 response and data present, and the transfer mode of one
// read without DMA, as the engine writes them in one 32-bit word.
#define SD_TUNING_COMMAND ((19U << SDHCI_COMMAND_INDEX_SHIFT) | SDHCI_COMMAND_RESPONSE_48 | \
                           SDHCI_COMMAND_CRC_CHECK | SDHCI_COMMAND_INDEX_CHECK | SDHCI_COMMAND_DATA_PRESENT)
#define SD_TUNING_WORD    ((SD_TUNING_COMMAND << SDHCI_COMMAND_WORD_SHIFT) | SDHCI_TRANSFER_READ)
// The block size word of one 64-byte tuning block.
#define SD_TUNING_BLOCK_WORD (64U | (1U << SDHCI_BLOCK_COUNT_WORD_SHIFT))
// The SD UHS-I modes of the test host. With Use Tuning for SDR50 set, it
// tunes at SDR50, DDR50 and SDR104.
#define SD_UHS_CAPS1 (SDHCI_CAPS1_SDR50 | SDHCI_CAPS1_SDR104 | SDHCI_CAPS1_DDR50)

// The bus speed mode of host control 2 at an SD UHS timing.
static uint16_t
__SdUhsMode(
    _In_ enum SDBusTiming timing)
{
    switch (timing) {
        case SDBusTimingSdSdr25:  return SDHCI_HOST_CONTROL2_UHS_SDR25;
        case SDBusTimingSdSdr50:  return SDHCI_HOST_CONTROL2_UHS_SDR50;
        case SDBusTimingSdSdr104: return SDHCI_HOST_CONTROL2_UHS_SDR104;
        case SDBusTimingSdDdr50:  return SDHCI_HOST_CONTROL2_UHS_DDR50;
        default:                  return SDHCI_HOST_CONTROL2_UHS_SDR12;
    }
}

// A host that tunes an SD card: version 3.00 with SDR50, SDR104 and DDR50,
// on a board that can switch the lines, and Use Tuning for SDR50 when
// sdr50Tunes is set. The card is powered at 3.3 V and switched to 1.8 V the
// way the card layer does it. Then the bus runs on four lines at the given
// timing and clock.
static void
__SetupSdTuning(
    _In_ enum SDBusTiming timing,
    _In_ uint32_t         clockHz,
    _In_ bool             sdr50Tunes)
{
    SDBusSettings_t settings = {
        .ClockHz = 400000U,
        .Width = SDBusWidth1,
        .Timing = SDBusTimingDefault,
        .Power = SDBusPowerOn,
        .Device = SDBusDeviceSd,
        .Signal = SDBusSignal330
    };
    uint32_t        tuningTimings = SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_DDR50;
    uint32_t        actualHz;

    __DefaultHost();
    __StoreRegister(SDHCI_CAPABILITIES1, 4, SD_UHS_CAPS1 | (sdr50Tunes ? SDHCI_CAPS1_SDR50_TUNING : 0));
    __ResetTest();
    g_variant.WriteDelayUs = __TestWriteDelayUs;
    g_boardFlags = BOARD_FLAGS_ALL | SDHCI_BOARD_SIGNAL_SWITCH;
    g_board.DescribeBoard = __DescribeTestBoard;
    __Prepare(&g_controller);
    __StoreRegister(SDHCI_PRESENT_STATE, 4, PRESENT_IDLE);
    __StartPrepared();
    if (sdr50Tunes) {
        tuningTimings |= SD_HOST_TIMING_SD_SDR50;
    }
    assert(g_controller.Host.Limits.TuningTimings == tuningTimings);

    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &actualHz) == OS_EOK);
    settings.ClockHz = 0;
    settings.Signal = SDBusSignal180;
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &actualHz) == OS_EOK);
    settings.ClockHz = clockHz;
    settings.Width = SDBusWidth4;
    settings.Timing = timing;
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &actualHz) == OS_EOK);
    assert(actualHz == clockHz);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == (SDHCI_HOST_CONTROL2_1V8_ENABLE | __SdUhsMode(timing)));
}

// The tuning request of an SD card in host.h: CMD19, R1, one 64-byte block.
static SDRequest_t
__SdTuning(void)
{
    SDRequest_t request = __Tuning(64);

    request.Opcode = 19;
    return request;
}

// CMD19 at SDR104, SDR50 and DDR50 runs the same procedure as CMD21: every
// command is CMD19 with a 64-byte block, and the host samples at its tuned
// point afterwards. The procedure itself is checked write by write for
// CMD21 above.
static void
__TestSdTuning(void)
{
    static const struct {
        enum SDBusTiming Timing;
        uint32_t         ClockHz;
    } timings[] = {
        { SDBusTimingSdSdr104, 200000000U },
        { SDBusTimingSdSdr50,  100000000U },
        { SDBusTimingSdDdr50,  50000000U }
    };
    SDRequest_t request;
    uint16_t    control2;
    uint32_t    start;
    uint32_t    i;
    uint32_t    round;

    for (i = 0; i < sizeof(timings) / sizeof(timings[0]); i++) {
        __SetupSdTuning(timings[i].Timing, timings[i].ClockHz, true);
        control2 = SDHCI_HOST_CONTROL2_1V8_ENABLE | __SdUhsMode(timings[i].Timing);
        g_tuningCommandsToEnd = 3;
        request = __SdTuning();
        start = g_eventCount;
        assert(__Submit(&request) == OS_EOK);
        __Run();
        __ExpectTuningResult(OS_EOK, 0);
        assert(g_tuningCount == 3 && g_commandCount == 0);
        for (round = 0; round < g_tuningCount; round++) {
            assert(g_tuningWords[round] == SD_TUNING_WORD);
            assert(g_tuningBlockWords[round] == SD_TUNING_BLOCK_WORD);
        }
        assert(__Find(EventWrite, SDHCI_HOST_CONTROL2, control2 | SDHCI_HOST_CONTROL2_EXEC_TUNING, start) >= 0);
        assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == (control2 | SDHCI_HOST_CONTROL2_TUNED_CLOCK));
        assert(__Find(EventWrite, SDHCI_ADMA_ADDRESS, ANY_VALUE, start) < 0);
        assert(strstr(g_log, "SDHCI 7: tuned after 3 tuning blocks") != NULL);
        __ExpectTuningEnded();
        __Teardown();
    }

    // A block that never arrives: the tuning bits are cleared and the lines
    // reset, and no CMD12 follows. The SD specification does not allow
    // CMD12 to stop a tuning command (host.h).
    __SetupSdTuning(SDBusTimingSdSdr104, 200000000U, true);
    control2 = SDHCI_HOST_CONTROL2_1V8_ENABLE | SDHCI_HOST_CONTROL2_UHS_SDR104;
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockMissingAt = 2;
    request = __SdTuning();
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ETIMEOUT, SD_TRANSPORT_DATA_TIMEOUT);
    assert(g_tuningCount == 2 && g_commandCount == 0);
    assert(g_result.StopStatus == OS_EOK && g_result.StopResponse == 0);
    assert(__Find(EventWrite, SDHCI_SOFTWARE_RESET, SDHCI_RESET_COMMAND | SDHCI_RESET_DATA, start) >= 0);
    assert(__LoadRegister(SDHCI_HOST_CONTROL2, 2) == control2);
    assert(strstr(g_log, "CMD19 (argument 0x00000000, tuning, 1 blocks) failed") != NULL);
    __ExpectTuningEnded();
    __Teardown();
    printf("SDHCI SD tuning passed\n");
}

// The time from a tuning block's arrival to the next tuning command, for
// the pair of commands index and index + 1.
static uint64_t
__TuningGapUs(
    _In_ uint32_t index)
{
    return g_tuningTimes[index + 1] - (g_tuningTimes[index] + g_tuningBlockDelayUs);
}

// Between two CMD19 commands the engine waits SDHCI_TUNING_PAUSE_US after
// the block arrived, as Linux waits host->tuning_delay. It does not wait
// after the last block, and CMD21 runs back to back.
static void
__TestTuningPause(void)
{
    SDRequest_t request;
    uint32_t    round;

    __SetupSdTuning(SDBusTimingSdSdr104, 200000000U, true);
    g_tuningCommandsToEnd = 4;
    request = __SdTuning();
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_EOK, 0);
    assert(g_tuningCount == 4);
    for (round = 0; round + 1 < g_tuningCount; round++) {
        assert(__TuningGapUs(round) >= SDHCI_TUNING_PAUSE_US);
        assert(__TuningGapUs(round) < SDHCI_TUNING_PAUSE_US + 200U);
    }
    // The last block ends the tuning without a pause.
    assert(g_completedAtUs < g_tuningTimes[3] + g_tuningBlockDelayUs + SDHCI_TUNING_PAUSE_US);
    __ExpectTuningEnded();
    __Teardown();

    // The whole tuning runs out during a pause: a software deadline, no
    // further CMD19 and no CMD12, since the last block has arrived.
    __SetupSdTuning(SDBusTimingSdSdr104, 200000000U, true);
    g_tuningCommandsToEnd = FOREVER;
    request = __SdTuning();
    request.DataTimeoutUs = 500;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ETIMEOUT, SD_TRANSPORT_DEADLINE);
    assert(g_tuningCount == 1 && g_commandCount == 0);
    assert(g_completedAtUs < g_tuningTimes[0] + SDHCI_TUNING_PAUSE_US);
    __ExpectTuningEnded();
    __Teardown();

    // CMD21 at HS200: the next command follows the block at once.
    __SetupTuning();
    g_tuningCommandsToEnd = 4;
    request = __Tuning(128);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_EOK, 0);
    assert(g_tuningCount == 4);
    for (round = 0; round + 1 < g_tuningCount; round++) {
        assert(__TuningGapUs(round) < SDHCI_TUNING_PAUSE_US / 2U);
    }
    __Teardown();
    printf("SDHCI tuning pause passed\n");
}

static void
__ExpectTuningRefusedFor(
    _In_ SDRequest_t* request,
    _In_ const char*  reason)
{
    char line[160];

    __ExpectRejected(request, OS_EINVALPARAMS);
    snprintf(line, sizeof(line), "CMD%u refused: %s", request->Opcode, reason);
    assert(strstr(g_log, line) != NULL);
}

// The tuning command and block must fit the device on the bus, and the bus
// must run at a timing the host tunes at.
static void
__TestSdTuningRefused(void)
{
    SDRequest_t     request;
    SDBusSettings_t settings;
    uint32_t        clockHz;

    __SetupSdTuning(SDBusTimingSdSdr104, 200000000U, true);
    request = __Tuning(64);
    __ExpectTuningRefusedFor(&request, "tuning request for an SD card without CMD19");
    request = __SdTuning(); request.BlockSize = 128;
    __ExpectTuningRefusedFor(&request, "tuning block size of an SD card other than 64 bytes");
    request = __SdTuning(); request.BlockSize = 32;
    __ExpectTuningRefusedFor(&request, "tuning block size of an SD card other than 64 bytes");

    // SDR25 does not tune.
    settings = g_controller.Bus.Settings;
    settings.Timing = SDBusTimingSdSdr25;
    settings.ClockHz = 50000000U;
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EOK);
    request = __SdTuning();
    __ExpectTuningRefusedFor(&request, "tuning request, and the bus runs at a timing without tuning");
    assert(g_commandCount == 0 && g_tuningCount == 0);
    __Teardown();

    // SDR50 tunes only on a host that says so.
    __SetupSdTuning(SDBusTimingSdSdr50, 100000000U, false);
    request = __SdTuning();
    __ExpectTuningRefusedFor(&request, "tuning request, and the bus runs at a timing without tuning");
    __Teardown();

    // At HS200 an MMC device tunes with CMD21, with 64 or 128 bytes.
    __SetupTuning();
    request = __SdTuning();
    __ExpectTuningRefusedFor(&request, "tuning request for an MMC device without CMD21");
    request = __Tuning(32);
    __ExpectTuningRefusedFor(&request, "tuning block size of an MMC device other than 64 or 128 bytes");
    request = __Tuning(256);
    __ExpectTuningRefusedFor(&request, "tuning block size of an MMC device other than 64 or 128 bytes");
    __Teardown();
    printf("SDHCI SD tuning refusals passed\n");
}

// ---------------------------------------------------------------------------
// Re-tuning event
// ---------------------------------------------------------------------------

#define RETUNE SDHCI_INT_RETUNING
// The high capabilities word of a host with SDR104 in re-tuning mode 3, as
// the Compute Module 5 and Raspberry Pi 4 hosts report.
#define RETUNE_MODE3_CAPS1 (SDHCI_CAPS1_SDR104 | (SDHCI_CAPS1_RETUNING_MODE_3 << SDHCI_CAPS1_RETUNING_MODE_SHIFT))

// A tuning host with the given high capabilities word, with the test's
// event handler set.
static void
__SetupRetune(
    _In_ uint32_t boardFlags,
    _In_ uint32_t capabilities1)
{
    __SetupTuningHost(boardFlags, capabilities1);
    g_hostEventCount = 0;
    g_inOperation = false;
    g_inWork = false;
    g_removalArmed = false;
    g_debounceStep = g_controller.CardDetect.Work.Function;
    g_controller.CardDetect.Work.Function = __WrappedDebounceStep;
    assert(__SetHandler(__OnHostEvent) == OS_EOK);
}

// One tuning request that finds its point with the first block.
static void
__TuneOnce(void)
{
    SDRequest_t request = __Tuning(128);

    g_tuningCommandsToEnd = 1;
    g_tuningFindsPoint = true;
    g_completions = 0;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_EOK, 0);
    g_completions = 0;
}

// Whether the re-tuning event is in both masks and both enable registers.
static void
__ExpectRetuneWatch(
    _In_ bool watched)
{
    uint32_t bit = watched ? RETUNE : 0;

    assert((g_controller.Interrupt.Masks.StatusEnable & RETUNE) == bit);
    assert((g_controller.Interrupt.Masks.SignalEnable & RETUNE) == bit);
    assert((__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) & RETUNE) == bit);
    assert((__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) & RETUNE) == bit);
}

static void
__NoteCompletion(
    _In_ SDRequest_t* request)
{
    (void)request;
    __Note('C');
}

// The event is watched only on a host in mode 2 or 3, only after a tuning
// that succeeded, and never in polling mode. While watched, every mask write
// carries it.
static void
__TestRetuneWatch(void)
{
    SDRequest_t request;
    uint32_t    start;

    __SetupRetune(BOARD_FLAGS_ALL, RETUNE_MODE3_CAPS1);
    __ExpectRetuneWatch(false);
    __TuneOnce();
    __ExpectRetuneWatch(true);
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == (SDHCI_INT_HANDLED | CR | RETUNE));
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == (CR | RETUNE));

    // A read arms and disarms with the bit in place.
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    start = g_eventCount;
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(__Find(EventWrite, SDHCI_INTERRUPT_SIGNAL, SDHCI_INT_HANDLED | CR | RETUNE, start) >= 0);
    __ExpectRetuneWatch(true);

    // A card change rebuilds the card detect masks and keeps the watch.
    __CardAt(g_nowUs + 100, false);
    __RunUntil(g_nowUs + 500000);
    assert(g_hostEventCount == 1 && g_hostEvents[0] == SDHostEventCardRemoved);
    __ExpectRetuneWatch(true);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == (CI | RETUNE));
    __Teardown();

    // Mode 1 asks with its timer, so the event is never watched.
    __SetupRetune(BOARD_FLAGS_ALL, SDHCI_CAPS1_SDR104);
    __TuneOnce();
    __ExpectRetuneWatch(false);
    __AddStatus(g_nowUs + 100, RETUNE);
    __RunUntil(g_nowUs + 1000);
    assert(g_hostEventCount == 0);
    __Teardown();

    // Polling keeps the signal enable register at zero, so nothing is
    // watched there.
    __SetupRetune(BOARD_FLAGS_ALL & ~SDHCI_BOARD_CARD_DETECT, RETUNE_MODE3_CAPS1);
    g_delayLimitHz = 200000000U;
    __TuneOnce();
    __ExpectRetuneWatch(false);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == 0);
    __Teardown();
    printf("SDHCI re-tuning watch passed\n");
}

// A latched event gives one host event and ends the watch. A second one
// gives nothing until the next tuning has succeeded.
static void
__TestRetuneEvent(void)
{
    uint64_t latchUs;

    __SetupRetune(BOARD_FLAGS_ALL, RETUNE_MODE3_CAPS1);
    __TuneOnce();
    latchUs = g_nowUs + 100;
    __AddStatus(latchUs, RETUNE);
    __RunUntil(g_nowUs + 1000);
    __ExpectEvent(0, SDHostEventRetuneWanted, latchUs);
    assert(g_hostEventCount == 1);
    assert(strstr(g_log, "SDHCI 7: the host asks to be tuned again") != NULL);
    __ExpectRetuneWatch(false);
    assert((__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) & RETUNE) == 0);

    __AddStatus(g_nowUs + 100, RETUNE);
    __RunUntil(g_nowUs + 1000);
    assert(g_hostEventCount == 1);

    __TuneOnce();
    __ExpectRetuneWatch(true);
    latchUs = g_nowUs + 100;
    __AddStatus(latchUs, RETUNE);
    __RunUntil(g_nowUs + 1000);
    __ExpectEvent(1, SDHostEventRetuneWanted, latchUs);
    assert(g_hostEventCount == 2);
    __Teardown();
    printf("SDHCI re-tuning event passed\n");
}

// The watch ends with every call that drops the tuning result: SetBus, a
// full reset, the start of a new tuning and a tuning that fails. The end of
// the worker loop ends it too.
static void
__TestRetuneWatchEnds(void)
{
    SDBusSettings_t settings;
    SDRequest_t     request;
    uint32_t        clockHz;

    __SetupRetune(BOARD_FLAGS_ALL, RETUNE_MODE3_CAPS1);
    __TuneOnce();
    settings = g_controller.Bus.Settings;
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EOK);
    __ExpectRetuneWatch(false);

    __TuneOnce();
    __ExpectRetuneWatch(true);
    assert(__HostReset() == OS_EOK);
    __ExpectRetuneWatch(false);

    // The new tuning ends the watch before it limits the enables, and the
    // limit holds the tuning bit alone.
    __TuneOnce();
    __ExpectRetuneWatch(true);
    g_tuningBlockDelayUs = 1000;
    request = __Tuning(128);
    assert(__Submit(&request) == OS_EOK);
    (void)__Step();
    assert(g_controller.Request.Phase == SDHCIPhaseTuningBlock);
    assert((g_controller.Interrupt.Masks.StatusEnable & RETUNE) == 0);
    assert((g_controller.Interrupt.Masks.SignalEnable & RETUNE) == 0);
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == BRR);
    __Run();
    __ExpectTuningResult(OS_EOK, 0);
    g_completions = 0;
    __ExpectRetuneWatch(true);

    // A tuning whose first block never arrives fails, and the host samples
    // at its untuned point.
    g_tuningCommandsToEnd = FOREVER;
    g_tuningBlockMissingAt = 1;
    __Plan(0, 100, CC);
    __Plan(0, 300, TC);
    request = __Tuning(128);
    assert(__Submit(&request) == OS_EOK);
    __Run();
    __ExpectTuningResult(OS_ETIMEOUT, SD_TRANSPORT_DATA_TIMEOUT);
    __ExpectRetuneWatch(false);
    g_tuningBlockMissingAt = 0;

    __TuneOnce();
    __ExpectRetuneWatch(true);
    assert(SDHCIWorkerStop(&g_controller) == OS_EOK);
    __ExpectRetuneWatch(false);
    __DestroyAll(&g_controller);
    printf("SDHCI re-tuning watch ends passed\n");
}

// An event that arrives while a read runs: the fast handler takes the bit
// out of the signal enable register, and the next worker step ends the watch
// and delivers the event while the read still runs. The read is not touched
// and completes normally. Run with a bit that a write clears and with one
// that stays set, which must not fire the handler again.
static void
__RunRetuneDuringRequest(
    _In_ bool staysSet)
{
    SDRequest_t request;
    uint64_t    startUs;
    uint32_t    signals;

    __SetupRetune(BOARD_FLAGS_ALL, RETUNE_MODE3_CAPS1);
    __TuneOnce();
    g_retuneStaysSet = staysSet;
    g_onComplete = __NoteCompletion;
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 1000, CC);
    __Plan(0, 1100, TC);
    startUs = g_nowUs;
    assert(__Submit(&request) == OS_EOK);
    __AddStatus(startUs + 100, RETUNE);
    __RunUntil(startUs + 99);
    signals = g_signals;
    __RunUntil(startUs + 900);
    assert(g_signals == signals + 1);
    __ExpectEvent(0, SDHostEventRetuneWanted, startUs + 100);
    assert(g_hostEventCount == 1 && g_completions == 0);
    assert(g_controller.Request.Active == &request);
    assert(g_controller.Interrupt.State == SDHCIInterruptArmed);
    // The watch is off in both enables, and the armed request bits stay.
    __ExpectRetuneWatch(false);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == (SDHCI_INT_HANDLED | CR));
    assert(__LoadRegister(SDHCI_INTERRUPT_ENABLE, 4) == (SDHCI_INT_HANDLED | CR));
    assert((atomic_load(&g_controller.Interrupt.Shared.Pending) & RETUNE) == 0);

    __Run();
    __ExpectResult(OS_EOK, 0);
    assert(g_result.ConfirmedBytes == BLOCK_SIZE);
    assert(g_hostEventCount == 1);
    assert(strcmp(g_order, "TC") == 0);
    __ExpectRetuneWatch(false);
    __Teardown();
}

static void
__TestRetuneDuringRequest(void)
{
    __RunRetuneDuringRequest(false);
    __RunRetuneDuringRequest(true);
    printf("SDHCI re-tuning event during a request passed\n");
}

// The second read of a pair, submitted from the first one's completion.
static SDRequest_t g_secondRead;

static void
__SubmitSecondRead(
    _In_ SDRequest_t* request)
{
    (void)request;
    __Note('C');
    if (g_completions == 1) {
        g_secondRead = __Data(17, SDDataRead, 1, SDStopNone);
        assert(g_controller.Host.Operations->Submit(&g_controller.Host, &g_secondRead) == OS_EOK);
    }
}

// Back-to-back requests: the next read is submitted from the completion, so
// the worker never has a step without a request. The event still arrives
// while the second read runs, before it completes.
static void
__TestRetuneBackToBack(void)
{
    SDRequest_t request;
    uint64_t    latchUs;

    __SetupRetune(BOARD_FLAGS_ALL, RETUNE_MODE3_CAPS1);
    __TuneOnce();
    g_onComplete = __SubmitSecondRead;
    request = __Data(17, SDDataRead, 1, SDStopNone);
    __Plan(0, 1000, CC);
    __Plan(0, 1100, TC);
    __Plan(1, 1000, CC);
    __Plan(1, 1100, TC);
    assert(__Submit(&request) == OS_EOK);
    latchUs = g_nowUs + 1500;
    __AddStatus(latchUs, RETUNE);
    __Run();
    assert(g_completions == 2 && g_result.Status == OS_EOK);
    __ExpectEvent(0, SDHostEventRetuneWanted, latchUs);
    assert(g_hostEventCount == 1 && g_hostEventTimes[0] < g_completedAtUs);
    assert(strcmp(g_order, "CTC") == 0);
    __ExpectRetuneWatch(false);
    __Teardown();
    printf("SDHCI re-tuning event between back-to-back requests passed\n");
}

// A bit that the fast handler saved, followed by SetBus before the worker
// takes it: the tuning result it was about is gone, so it is dropped.
static void
__TestRetuneAfterSetBus(void)
{
    SDBusSettings_t settings;
    uint32_t        clockHz;

    __SetupRetune(BOARD_FLAGS_ALL, RETUNE_MODE3_CAPS1);
    __TuneOnce();
    __AddStatus(g_nowUs, RETUNE);
    __LatchDue();
    assert(__CallFastHandler() == IRQSTATUS_HANDLED);
    assert(__LoadRegister(SDHCI_INTERRUPT_SIGNAL, 4) == CR);
    assert((__LoadRegister(SDHCI_INTERRUPT_STATUS, 4) & RETUNE) == 0);
    settings = g_controller.Bus.Settings;
    assert(g_controller.Host.Operations->SetBus(&g_controller.Host, &settings, &clockHz) == OS_EOK);
    __Run();
    assert(g_hostEventCount == 0);
    assert((atomic_load(&g_controller.Interrupt.Shared.Pending) & RETUNE) == 0);
    assert(strstr(g_log, "SDHCI 7: re-tuning event after the watch ended, dropped") != NULL);
    __Teardown();
    printf("SDHCI re-tuning event after SetBus passed\n");
}

int
main(void)
{
    __TestSubmitChecks();
    __TestProgrammingOrder();
    __TestCommandEncoding();
    __TestCompletion();
    __TestResponses();
    __TestAutoCmd12();
    __TestExplicitStop();
    __TestErrorMapping();
    __TestRateLimit();
    __TestNoAnswerTraced();
    __TestStopProof();
    __TestDeadlines();
    __TestDeadlineHandlerRace();
    __TestSavedBitsTakenOnce();
    __TestResubmitFromComplete();
    __TestStopRequest();
    __TestStaleStatus();
    __TestFastHandler();
    __TestPolling();
    __TestScheduledWork();
    __TestWorkerLoop();
    __TestBusyController();
    __TestInterruptSetup();
    __TestCardDetectIdle();
    __TestCardDetectDebounce();
    __TestCardDetectPairs();
    __TestCardRemovedDuringRequest();
    __TestCardChangeInFenceAndReset();
    __TestFailedEvent();
    __TestCardDetectHandlerAndTeardown();
    __TestRemovalAtDebounceLimit();
    __TestCardBitChange();
    __TestCardDetectFailure();
    __TestTuningSuccess();
    __TestTuningNoSamplingPoint();
    __TestTuningTimeout();
    __TestTuningRefused();
    __TestTuningRefusedAtHs400Es();
    __TestSdTuning();
    __TestTuningPause();
    __TestSdTuningRefused();
    __TestTuningPolled();
    __TestTuningStop();
    __TestTuningCardRemoved();
    __TestRequestsAfterTuning();
    __TestRetuneWatch();
    __TestRetuneEvent();
    __TestRetuneWatchEnds();
    __TestRetuneDuringRequest();
    __TestRetuneBackToBack();
    __TestRetuneAfterSetBus();
    printf("SDHCI request tests passed\n");
    return 0;
}
