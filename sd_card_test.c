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
 * Host test for the SD card layer. The real librt/libddk/sd/sequence.c,
 * sd_registers.c and sd_setup.c run against a scripted fake host:
 *
 * - Submit records the request and returns. The test answers it later and
 *   calls Complete from outside Submit, as the host contract requires.
 * - Schedule and CancelWork use a fake clock that moves only when the test
 *   runs the scheduled work item.
 * - SetBus and GetCardState record their arguments.
 * - DMABufferData and DMABufferSegments work on plain memory.
 *
 * Card setup tests answer requests with a small model of an SD card. Every
 * test checks the exact list of bus settings, delays and commands (with
 * their arguments, response formats, error masks, timeouts and data
 * descriptions), not only the final outcome.
 *
 * Expected values are written out as numbers here instead of being taken
 * from the production headers, so a changed constant fails a test.
 */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ddk/dma/dma.h>
#include <os/syslog.h>
#include <ddk/sd/card.h>
#include <ddk/sd/sd_commands.h>
#include <ddk/sd/sd_registers.h>
#include "sd_setup.h"
#include <ddk/sd/sequence.h>
#include "setup.h"

#define MAX_EVENTS 1024

// The values the card layer must use, written out independently.
#define R1_MASK            0xFD390008U
#define COMMAND_TIMEOUT_US 20000U
#define BUSY_TIMEOUT_US    500000U
#define READ_TIMEOUT_US    150000U
#define POWER_OFF_US       10000U
// 8 clock cycles at 400 kHz after CMD6 switches the timing.
#define SWITCH_WAIT_US     20U
// CMD6 arguments: function 1 (high speed) of group 1, every other group kept.
#define SWITCH_CHECK_ARG   0x00FFFFF1U
#define SWITCH_SET_ARG     0x80FFFFF1U
// Supply ramp-up (35 ms) plus the 1 ms wait after it.
#define POWER_ON_BASE_US   36000U
#define OCR_RETRY_US       10000U
#define CONTROL_ADDRESS    0x2000ULL
#define CARD_ADDRESS       0xB368U
#define HOST_VOLTAGES      0x00300000U
// 40 tuning commands of up to 50 ms each.
#define TUNING_TIMEOUT_US  2000000U

/////////////////////////////////////////////////////////////////////////////
// Logging.

static int  g_errorLogs;
static int  g_warningLogs;
static int  g_traceLogs;
static char g_lastError[256];
// The first ERROR line since the counters were cleared.
static char g_firstError[256];

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    char    text[256];
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (level == OSSYSLOGLEVEL_ERROR) {
        g_errorLogs++;
        memcpy(g_lastError, text, sizeof(text));
        if (g_errorLogs == 1) {
            memcpy(g_firstError, text, sizeof(text));
        }
    } else if (level == OSSYSLOGLEVEL_WARNING) {
        g_warningLogs++;
    } else if (level == OSSYSLOGLEVEL_TRACE) {
        g_traceLogs++;
    }
    if (getenv("SD_TEST_VERBOSE") != NULL) {
        fprintf(stderr, "log: %s\n", text);
    }
}

/////////////////////////////////////////////////////////////////////////////
// Fake DMA buffer.

struct DMABuffer {
    uint8_t           Memory[4096];
    struct DMASegment Segments[2];
    uint32_t          SegmentCount;
};

static struct DMABuffer g_controlBuffer;

void*
DMABufferData(
    _In_ const struct DMABuffer* buffer)
{
    return (void*)buffer->Memory;
}

const struct DMASegment*
DMABufferSegments(
    _In_  const struct DMABuffer* buffer,
    _Out_ uint32_t*               countOut)
{
    *countOut = buffer->SegmentCount;
    return buffer->Segments;
}

/////////////////////////////////////////////////////////////////////////////
// Fake host.

enum EventKind {
    EventBus,
    EventDelay,
    EventCommand,
    EventStop,
    EventCancelWork,
    EventCardState,
    EventDataLines
};

struct Event {
    enum EventKind  Kind;
    SDBusSettings_t Bus;
    uint32_t        DelayUs;
    SDRequest_t     Request;
    // Copy of the first data segment, which may not outlive the request.
    uint64_t        SegmentAddress;
    uint64_t        SegmentLength;
};

static SDHost_t     g_host;
static struct Event g_events[MAX_EVENTS];
static int          g_eventCount;
static SDRequest_t* g_pending;
static SDWork_t*    g_scheduled;
static uint64_t     g_dueUs;
static uint64_t     g_nowUs;
static uint32_t     g_baseClockHz;
static int          g_submitCount;
static int          g_submitFailAt;
static oserr_t      g_submitFailStatus;
static int          g_setBusCount;
static int          g_setBusFailAt;
static oserr_t      g_setBusFailStatus;
// SetBus call that succeeds but reports a stopped clock, against the host
// contract. Zero for none.
static int          g_setBusZeroClockAt;
static oserr_t      g_scheduleStatus;
// Answers of Stop and CancelWork other than OS_EOK. OS_ENOENT: the host does
// not hold the request or the item, which it then drops. Any other error: the
// host keeps them, and the completion or the work function still follows.
static oserr_t      g_stopStatus;
static oserr_t      g_cancelWorkStatus;
static oserr_t      g_cardStateStatus;
static uint32_t     g_cardState;
// Signaling voltage every SetBus call must name on a host that lists one
// voltage. __ResetHost sets 3.3 V. A host that lists both checks the rules
// of the voltage switch instead (__CheckSignal).
static enum SDBusSignal g_expectedSignal;
// Signaling voltage that the next expected bus settings name. 3.3 V after
// __ResetHost. The expectations of the switch to 1.8 V change it.
static enum SDBusSignal g_expectBusSignal;
// Timing __ExpectSetupResult expects after SDCardSetupTimingFailed. High
// speed after __ResetHost.
static enum SDBusTiming g_expectedFailedTiming = SDBusTimingHighSpeed;
// The bus as the last SetBus call that succeeded left it.
static enum SDBusPower  g_busPower;
static enum SDBusSignal g_busSignal;
static enum SDBusTiming g_busTiming;
// Answer of GetDataLines other than OS_EOK. The levels themselves come from
// the card model (__ModelDataLines).
static oserr_t          g_dataLinesStatus;

static struct Event*
__Record(
    _In_ enum EventKind kind)
{
    struct Event* event;

    assert(g_eventCount < MAX_EVENTS);
    event = &g_events[g_eventCount++];
    memset(event, 0, sizeof(*event));
    event->Kind = kind;
    return event;
}

static oserr_t
__FakeSubmit(
    _In_ struct SDHost*    host,
    _In_ struct SDRequest* request)
{
    struct Event* event;

    // The contract: one request at a time, every request with a completion
    // and a command timeout, and a data timeout where data or busy follows.
    assert(host == &g_host);
    assert(g_pending == NULL);
    assert(request->Complete != NULL);
    assert(request->CommandTimeoutUs != 0);
    if (request->Direction != SDDataNone || request->ResponseType == SDResponseR1b) {
        assert(request->DataTimeoutUs != 0);
    }
    if (request->Direction == SDDataTuning) {
        // A tuning request has no buffer, and the host takes one only while
        // the bus runs at a timing in its TuningTimings (host.h).
        assert(request->Data.Segments == NULL && request->Data.SegmentCount == 0 && request->Data.Length == 0);
        assert((host->Limits.TuningTimings & SDBusTimingBit(g_busTiming)) != 0);
    } else if (request->Direction != SDDataNone) {
        assert(request->Data.SegmentCount == 1);
        assert(request->Data.Length == (uint64_t)request->BlockSize * request->BlockCount);
        assert(request->Data.Segments[0].Length == request->Data.Length);
        assert(request->Data.Segments[0].Address % 4U == 0);
    }

    event = __Record(EventCommand);
    event->Request = *request;
    if (request->Data.Segments != NULL) {
        event->SegmentAddress = request->Data.Segments[0].Address;
        event->SegmentLength = request->Data.Segments[0].Length;
    }
    g_submitCount++;
    if (g_submitCount == g_submitFailAt) {
        return g_submitFailStatus;
    }
    g_pending = request;
    return OS_EOK;
}

static void
__ModelBusChanged(
    _In_ const SDBusSettings_t* settings);

// The signaling voltage of a SetBus call. A host that lists one voltage gets
// that voltage every time. A host that lists both powers up at 3.3 V, goes
// back to 3.3 V only with power off, and accepts one switch from 3.3 V to
// 1.8 V while the card has power, with the clock stopped (SetBus in host.h).
static void
__CheckSignal(
    _In_ const struct SDHost*   host,
    _In_ const SDBusSettings_t* settings)
{
    uint32_t bothVoltages = SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180;

    if ((host->Limits.SignalVoltages & bothVoltages) != bothVoltages) {
        if (settings->Signal != g_expectedSignal) {
            fprintf(stderr, "SetBus with signaling voltage %u, expected %u\n", settings->Signal, g_expectedSignal);
        }
        assert(settings->Signal == g_expectedSignal);
        return;
    }
    if (settings->Power == SDBusPowerOff || g_busPower == SDBusPowerOff) {
        assert(settings->Signal == SDBusSignal330);
        return;
    }
    if (settings->Signal != g_busSignal) {
        assert(g_busSignal == SDBusSignal330 && settings->Signal == SDBusSignal180);
        assert(settings->ClockHz == 0);
    }
}

static oserr_t
__FakeSetBus(
    _In_  struct SDHost*         host,
    _In_  const SDBusSettings_t* settings,
    _Out_ uint32_t*              clockHzOut)
{
    struct Event* event;
    uint32_t      divider;

    assert(host == &g_host);
    assert(g_pending == NULL);
    // Every bus change names the device kind, so a host can pick its pins
    // for an SD card, and the signaling voltage, also at power off.
    assert(settings->Device == SDBusDeviceSd);
    __CheckSignal(host, settings);
    // A timing the host does not list never reaches it, and every SD UHS
    // timing comes with four lines at 1.8 V (host.h).
    assert((SDBusTimingBit(settings->Timing) & host->Limits.Timings) != 0);
    if ((SDBusTimingBit(settings->Timing) & SD_HOST_TIMINGS_SD_UHS) != 0) {
        assert(settings->Width == SDBusWidth4 && settings->Signal == SDBusSignal180);
    }
    event = __Record(EventBus);
    event->Bus = *settings;
    g_setBusCount++;
    if (g_setBusCount == g_setBusFailAt) {
        return g_setBusFailStatus;
    }
    g_busPower = settings->Power;
    g_busSignal = settings->Signal;
    g_busTiming = settings->Timing;
    __ModelBusChanged(settings);
    if (settings->ClockHz == 0 || g_setBusCount == g_setBusZeroClockAt) {
        *clockHzOut = 0;
        return OS_EOK;
    }
    if (settings->ClockHz < host->Limits.MinimumClockHz || settings->ClockHz > host->Limits.MaximumClockHz) {
        return OS_ENOTSUPPORTED;
    }
    // The fastest rate from an integer divider of the base clock that does
    // not exceed the request.
    divider = (g_baseClockHz + settings->ClockHz - 1U) / settings->ClockHz;
    *clockHzOut = g_baseClockHz / divider;
    return OS_EOK;
}

static oserr_t
__FakeStop(
    _In_ struct SDHost*    host,
    _In_ struct SDRequest* request)
{
    assert(host == &g_host);
    assert(request == g_pending);
    __Record(EventStop);
    if (g_stopStatus == OS_ENOENT) {
        g_pending = NULL;
    }
    return g_stopStatus;
}

static oserr_t
__FakeReset(
    _In_ struct SDHost* host)
{
    (void)host;
    assert(!"the card layer must not reset the host");
    return OS_EOK;
}

static oserr_t
__FakeGetCardState(
    _In_  struct SDHost* host,
    _Out_ uint32_t*      stateOut)
{
    assert(host == &g_host);
    __Record(EventCardState);
    if (g_cardStateStatus == OS_EOK) {
        *stateOut = g_cardState;
    }
    return g_cardStateStatus;
}

static oserr_t
__FakeSchedule(
    _In_ struct SDHost* host,
    _In_ struct SDWork* work,
    _In_ uint32_t       delayUs)
{
    struct Event* event;

    assert(host == &g_host);
    assert(work != NULL && work->Function != NULL);
    assert(g_scheduled == NULL);
    event = __Record(EventDelay);
    event->DelayUs = delayUs;
    if (g_scheduleStatus != OS_EOK) {
        return g_scheduleStatus;
    }
    g_scheduled = work;
    g_dueUs = g_nowUs + delayUs;
    return OS_EOK;
}

static oserr_t
__FakeCancelWork(
    _In_ struct SDHost* host,
    _In_ struct SDWork* work)
{
    assert(host == &g_host);
    __Record(EventCancelWork);
    if (work != g_scheduled) {
        return OS_ENOENT;
    }
    if (g_cancelWorkStatus == OS_ENOENT) {
        g_scheduled = NULL;
    }
    if (g_cancelWorkStatus != OS_EOK) {
        return g_cancelWorkStatus;
    }
    g_scheduled = NULL;
    return OS_EOK;
}

static uint32_t
__ModelDataLines(void);

static oserr_t
__FakeGetDataLines(
    _In_  struct SDHost* host,
    _Out_ uint32_t*      linesOut)
{
    assert(host == &g_host);
    assert(g_pending == NULL);
    __Record(EventDataLines);
    if (g_dataLinesStatus != OS_EOK) {
        return g_dataLinesStatus;
    }
    *linesOut = __ModelDataLines();
    return OS_EOK;
}

static const SDHostOperations_t g_operations = {
    .Submit = __FakeSubmit,
    .SetBus = __FakeSetBus,
    .Stop = __FakeStop,
    .Reset = __FakeReset,
    .GetCardState = __FakeGetCardState,
    .GetDataLines = __FakeGetDataLines,
    .Schedule = __FakeSchedule,
    .CancelWork = __FakeCancelWork
};

// The same operations without GetDataLines.
static const SDHostOperations_t g_operationsWithoutLines = {
    .Submit = __FakeSubmit,
    .SetBus = __FakeSetBus,
    .Stop = __FakeStop,
    .Reset = __FakeReset,
    .GetCardState = __FakeGetCardState,
    .Schedule = __FakeSchedule,
    .CancelWork = __FakeCancelWork
};

// A PCI host with a 100 MHz base clock, a write protect switch and 3.2 to
// 3.4 V supply. It is wired for one data line and has no high speed, so the
// basic setup tests see the setup without the four-line and high speed
// steps. Those tests turn the features on (__EnableFeatures).
static void
__ResetHost(void)
{
    memset(&g_host, 0, sizeof(g_host));
    memset(&g_controlBuffer, 0, sizeof(g_controlBuffer));
    g_host.Operations = &g_operations;
    g_host.Limits.MaximumClockHz = 50000000U;
    g_host.Limits.MinimumClockHz = 50000U;
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1;
    g_host.Limits.Timings = SD_HOST_TIMING_DEFAULT;
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_330;
    g_host.Limits.SupplyVoltages = HOST_VOLTAGES;
    g_host.Limits.MaximumBlockSize = 512;
    g_host.Limits.MaximumBlockCount = 65535;
    g_host.Limits.Flags = SD_HOST_FLAG_REMOVABLE | SD_HOST_FLAG_WRITE_PROTECT;
    g_host.ControlBuffer = &g_controlBuffer;
    g_expectedSignal = SDBusSignal330;
    g_expectBusSignal = SDBusSignal330;
    g_expectedFailedTiming = SDBusTimingHighSpeed;
    g_controlBuffer.Segments[0].Address = CONTROL_ADDRESS;
    g_controlBuffer.Segments[0].Length = sizeof(g_controlBuffer.Memory);
    g_controlBuffer.SegmentCount = 1;

    g_eventCount = 0;
    g_pending = NULL;
    g_scheduled = NULL;
    g_nowUs = 0;
    g_baseClockHz = 100000000U;
    g_submitCount = 0;
    g_submitFailAt = 0;
    g_setBusCount = 0;
    g_setBusFailAt = 0;
    g_setBusZeroClockAt = 0;
    g_scheduleStatus = OS_EOK;
    g_stopStatus = OS_EOK;
    g_cancelWorkStatus = OS_EOK;
    g_cardStateStatus = OS_EOK;
    g_cardState = SD_SLOT_SWITCH_CARD_PRESENT;
    g_busPower = SDBusPowerOff;
    g_busSignal = SDBusSignal330;
    g_busTiming = SDBusTimingDefault;
    g_dataLinesStatus = OS_EOK;
    g_errorLogs = 0;
    g_warningLogs = 0;
    g_traceLogs = 0;
    g_lastError[0] = '\0';
}

// Delivers the result of the pending request from outside Submit.
static void
__Complete(
    _In_ const SDResult_t* result)
{
    SDRequest_t* request = g_pending;

    assert(request != NULL);
    g_pending = NULL;
    request->Result = *result;
    request->Complete(request);
}

static void
__RunScheduled(void)
{
    SDWork_t* work = g_scheduled;

    assert(work != NULL);
    g_scheduled = NULL;
    g_nowUs = g_dueUs;
    work->Function(work);
}

static SDResult_t
__Success(
    _In_ uint32_t response)
{
    SDResult_t result = { 0 };

    result.Status = OS_EOK;
    result.Response[0] = response;
    result.HardwareStopped = true;
    return result;
}

/////////////////////////////////////////////////////////////////////////////
// Expected events.

struct Expect {
    enum EventKind      Kind;
    uint8_t             Opcode;
    uint32_t            Argument;
    enum SDResponseType Type;
    uint32_t            DelayUs;
    uint32_t            ClockHz;
    enum SDBusPower     Power;
    enum SDBusWidth     Width;
    enum SDBusTiming    Timing;
    enum SDBusSignal    Signal;
};

static struct Expect g_expected[MAX_EVENTS];
static int           g_expectedCount;

static struct Expect*
__Expect(
    _In_ enum EventKind kind)
{
    struct Expect* expect;

    assert(g_expectedCount < MAX_EVENTS);
    expect = &g_expected[g_expectedCount++];
    memset(expect, 0, sizeof(*expect));
    expect->Kind = kind;
    return expect;
}

static void
__ExpectBusWith(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing,
    _In_ enum SDBusPower  power)
{
    struct Expect* expect = __Expect(EventBus);

    expect->ClockHz = clockHz;
    expect->Width = width;
    expect->Timing = timing;
    expect->Power = power;
    expect->Signal = g_expectBusSignal;
}

// Bus settings with one data line and default timing.
static void
__ExpectBus(
    _In_ uint32_t        clockHz,
    _In_ enum SDBusPower power)
{
    __ExpectBusWith(clockHz, SDBusWidth1, SDBusTimingDefault, power);
}

static void
__ExpectDelay(
    _In_ uint32_t delayUs)
{
    __Expect(EventDelay)->DelayUs = delayUs;
}

static void
__ExpectCommand(
    _In_ uint8_t             opcode,
    _In_ uint32_t            argument,
    _In_ enum SDResponseType type)
{
    struct Expect* expect = __Expect(EventCommand);

    expect->Opcode = opcode;
    expect->Argument = argument;
    expect->Type = type;
}

// Power off, discharge, power on at the setup clock, power-up wait.
static void
__ExpectPowerCycle(
    _In_ uint32_t setupClockHz,
    _In_ uint32_t powerUpDelayUs)
{
    g_expectedCount = 0;
    __ExpectBus(0, SDBusPowerOff);
    __ExpectDelay(POWER_OFF_US);
    __ExpectBus(setupClockHz, SDBusPowerOn);
    __ExpectDelay(powerUpDelayUs);
}

// Every detail of a recorded command that follows from its opcode and
// response format.
static void
__CheckCommandDetails(
    _In_ const struct Event* event)
{
    const SDRequest_t* request = &event->Request;
    bool               r1 = request->ResponseType == SDResponseR1 || request->ResponseType == SDResponseR1b;

    assert(request->CardErrorMask == (r1 ? R1_MASK : 0U));
    assert((request->CardErrorMask & (SD_R1_ILLEGAL_COMMAND | SD_R1_COM_CRC_ERROR)) == 0);
    assert(request->CommandTimeoutUs == COMMAND_TIMEOUT_US);
    assert(request->StopPolicy == SDStopNone);
    // CMD19 is a tuning request: one 64-byte block on four lines, no buffer,
    // and 2 s for the whole tuning.
    if (request->Opcode == 19) {
        assert(request->ResponseType == SDResponseR1);
        assert(request->Direction == SDDataTuning);
        assert(request->BlockSize == 64 && request->BlockCount == 1);
        assert(request->DataTimeoutUs == TUNING_TIMEOUT_US);
        assert(request->Data.Segments == NULL && request->Data.SegmentCount == 0 && request->Data.Length == 0);
        return;
    }
    // ACMD51 reads the 8-byte SCR. CMD6 and ACMD13 read 64 bytes of status
    // (ACMD6 and CMD13 share their opcodes but move no data).
    if (request->Opcode == 51 || request->Direction != SDDataNone) {
        uint32_t size = request->Opcode == 51 ? 8U : 64U;

        assert(request->Opcode == 51 || request->Opcode == 6 || request->Opcode == 13);
        assert(request->ResponseType == SDResponseR1);
        assert(request->DataTimeoutUs == READ_TIMEOUT_US);
        assert(request->Direction == SDDataRead);
        assert(request->BlockSize == size && request->BlockCount == 1);
        assert(request->Data.SegmentCount == 1 && request->Data.Length == size);
        assert(event->SegmentAddress == CONTROL_ADDRESS && event->SegmentLength == size);
        return;
    }
    assert(request->DataTimeoutUs == (request->ResponseType == SDResponseR1b ? BUSY_TIMEOUT_US : 0U));
    assert(request->Direction == SDDataNone);
    assert(request->BlockSize == 0 && request->BlockCount == 0);
    assert(request->Data.Segments == NULL && request->Data.SegmentCount == 0 && request->Data.Length == 0);
}

static void
__CheckEvents(void)
{
    int i;

    for (i = 0; i < g_expectedCount && i < g_eventCount; i++) {
        const struct Expect* expect = &g_expected[i];
        const struct Event*  event = &g_events[i];

        if (event->Kind != expect->Kind) {
            fprintf(stderr, "event %d: kind %d, expected %d\n", i, event->Kind, expect->Kind);
        }
        assert(event->Kind == expect->Kind);
        switch (expect->Kind) {
            case EventBus:
                if (event->Bus.ClockHz != expect->ClockHz || event->Bus.Width != expect->Width ||
                    event->Bus.Timing != expect->Timing) {
                    fprintf(stderr, "event %d: bus %u Hz, width %u, timing %u, expected %u Hz, width %u, timing %u\n",
                            i, event->Bus.ClockHz, event->Bus.Width, event->Bus.Timing,
                            expect->ClockHz, expect->Width, expect->Timing);
                }
                assert(event->Bus.ClockHz == expect->ClockHz);
                assert(event->Bus.Power == expect->Power);
                assert(event->Bus.Width == expect->Width);
                assert(event->Bus.Timing == expect->Timing);
                if (event->Bus.Signal != expect->Signal) {
                    fprintf(stderr, "event %d: bus signal %u, expected %u\n", i, event->Bus.Signal, expect->Signal);
                }
                assert(event->Bus.Signal == expect->Signal);
                break;
            case EventDelay:
                assert(event->DelayUs == expect->DelayUs);
                break;
            case EventCommand:
                if (event->Request.Opcode != expect->Opcode || event->Request.Argument != expect->Argument) {
                    fprintf(stderr, "event %d: CMD%u 0x%08x, expected CMD%u 0x%08x\n", i,
                            event->Request.Opcode, event->Request.Argument, expect->Opcode, expect->Argument);
                }
                assert(event->Request.Opcode == expect->Opcode);
                assert(event->Request.Argument == expect->Argument);
                assert(event->Request.ResponseType == expect->Type);
                __CheckCommandDetails(event);
                break;
            default:
                break;
        }
    }
    if (g_eventCount != g_expectedCount) {
        fprintf(stderr, "%d events, expected %d\n", g_eventCount, g_expectedCount);
    }
    assert(g_eventCount == g_expectedCount);
}

static int
__CountCommands(
    _In_ uint8_t opcode)
{
    int count = 0;
    int i;

    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventCommand && g_events[i].Request.Opcode == opcode) {
            count++;
        }
    }
    return count;
}

/////////////////////////////////////////////////////////////////////////////
// Register vectors.

// Sets a field in a normalized R2 response, independently of SDResponseBits.
static void
__PutBits(
    _InOut_ uint32_t     words[4],
    _In_    unsigned int start,
    _In_    unsigned int width,
    _In_    uint32_t     value)
{
    unsigned int i;

    for (i = 0; i < width; i++) {
        unsigned int bit = start + i;
        uint32_t     mask = 1U << (bit % 32U);

        if ((value >> i) & 1U) {
            words[3 - bit / 32U] |= mask;
        } else {
            words[3 - bit / 32U] &= ~mask;
        }
    }
}

// CID: MID 0x03, OID "SD", PNM "SU04G", PRV 8.0, PSN 0x12345678, made in
// April 2013.
static const uint32_t g_cid[4] = { 0x03534453U, 0x55303447U, 0x80123456U, 0x7800D400U };

// CSD version 1, 2 GiB: C_SIZE 4095, C_SIZE_MULT 7, READ_BL_LEN 10 (1024-byte
// blocks). 4096 * 512 * 1024 bytes = 4,194,304 sectors.
static const uint32_t g_csd2GiB[4] = { 0x00260032U, 0x5F5A83FFU, 0xC003FF80U, 0x12800000U };

// CSD version 2, 32 GiB: C_SIZE 0xFFFF. 65536 * 1024 = 67,108,864 sectors.
static const uint32_t g_csd32GiB[4] = { 0x400E0032U, 0x5B590000U, 0xFFFF7F80U, 0x0A400000U };

// SCR: structure 0, SD_SPEC 2, security 3, one and four data lines, SD_SPEC3
// and SD_SPEC4 set, CMD20 and CMD23 supported.
static const uint8_t g_scr[8] = { 0x02, 0x35, 0x84, 0x03, 0x00, 0x00, 0x00, 0x00 };

static void
__CsdVersion2(
    _Out_ uint32_t words[4],
    _In_  uint32_t deviceSize)
{
    memcpy(words, g_csd32GiB, sizeof(g_csd32GiB));
    __PutBits(words, 48, 22, deviceSize);
}

/////////////////////////////////////////////////////////////////////////////
// Card model.

enum CardKind {
    CardEmpty,
    CardLegacy,
    CardVersion2
};

// Signaling state of the model card.
enum CardSignalState {
    CardSignal330,
    // CMD11 answered, the card holds its lines low.
    CardSignalSwitching,
    CardSignal180
};

struct CardModel {
    enum CardKind Kind;
    // Answers CCS once HCS was sent. Without HCS it never becomes ready.
    bool          HighCapacity;
    // ACMD41 answers with READY clear before the card is ready. -1 is forever.
    int           BusyAnswers;
    bool          WrongEcho;
    // CMD55 answers without APP_CMD, like a device that is no SD card.
    bool          NoAppCommand;
    // ACMD41 gets no answer.
    bool          SilentOpCond;
    // Reports CCS even without HCS in the argument, which no real card does.
    bool          CcsWithoutHcs;
    int           ZeroAddressAnswers;
    uint32_t      Cid[4];
    uint32_t      Csd[4];
    uint8_t       Scr[8];
    uint32_t      FinalState;

    // Fault injection by 1-based command number.
    int           FaultAt;
    oserr_t       FaultStatus;
    uint32_t      FaultTransport;
    bool          FaultHardwareRunning;
    int           CardErrorAt;
    uint32_t      CardErrorBits;

    // Four data lines and high speed.
    // ACMD6 gets no answer, like a card that does not know it.
    bool          SilentBusWidth;
    // DAT_BUS_WIDTH the SD status reports. -1 reports what ACMD6 set.
    int           SsrWidth;
    // Group 1 support bits in the switch status. Bit 1 is high speed.
    uint16_t      Group1Support;
    // The switch status names the asked function even when it is not
    // supported, instead of the error value.
    bool          EchoSelection;
    // Switch mode reports this function instead of the one that was asked.
    // -1 reports the normal answer.
    int           SwitchSelection;
    // Check mode reports this function instead of the one that was asked.
    // -1 reports the normal answer.
    int           CheckSelection;
    // Data structure version of the switch status.
    uint8_t       SwitchVersion;
    // Switch mode answers with an unknown data structure version.
    bool          CorruptSwitchMode;

    // Switch to 1.8 V.
    // Answers S18A when ACMD41 asks for 1.8 V.
    bool          Uhs;
    // DAT0 stays high after CMD11, as if the card did not start the switch.
    bool          LinesHighAfterSwitch;
    // DAT0 stays low once the clock runs at 1.8 V, as if the switch failed.
    bool          LinesLowAt180;
    // Status the host reports for a tuning request (CMD19).
    oserr_t       TuningStatus;

    // Card state while running.
    int           CommandNumber;
    uint32_t      State;
    bool          AppCommand;
    bool          IllegalPending;
    // Bus width field of the last ACMD6, as in its argument.
    uint32_t      BusWidthArgument;
    // Function of group 1 (access mode) the card uses.
    uint32_t      AccessMode;
    // Where the card is in the switch to 1.8 V.
    enum CardSignalState SignalState;
    int           TuningRequests;
};

// The card model the fake host reads the data lines from, set while a card
// runs (__RunCard).
static struct CardModel* g_runningModel;

// Data line levels the host reads. High while idle at 3.3 V and at 1.8 V,
// low while the card switches after CMD11.
static uint32_t
__ModelDataLines(void)
{
    struct CardModel* model = g_runningModel;

    assert(model != NULL);
    switch (model->SignalState) {
        case CardSignalSwitching:
            return model->LinesHighAfterSwitch ? 0xFU : 0x0U;
        case CardSignal180:
            return model->LinesLowAt180 ? 0x0U : 0xFU;
        default:
            return 0xFU;
    }
}

// A card that is switching after CMD11 finishes the switch once the clock
// runs again at 1.8 V. Power off brings it back to 3.3 V.
static void
__ModelBusChanged(
    _In_ const SDBusSettings_t* settings)
{
    struct CardModel* model = g_runningModel;

    if (model == NULL) {
        return;
    }
    if (settings->Power == SDBusPowerOff) {
        model->SignalState = CardSignal330;
        return;
    }
    if (model->SignalState == CardSignalSwitching && settings->Signal == SDBusSignal180 &&
        settings->ClockHz != 0) {
        model->SignalState = CardSignal180;
    }
}

static void
__ModelVersion2(
    _Out_ struct CardModel* model)
{
    memset(model, 0, sizeof(*model));
    model->Kind = CardVersion2;
    model->HighCapacity = true;
    memcpy(model->Cid, g_cid, sizeof(g_cid));
    memcpy(model->Csd, g_csd32GiB, sizeof(g_csd32GiB));
    memcpy(model->Scr, g_scr, sizeof(g_scr));
    model->FinalState = SD_STATE_TRANSFER;
    model->SsrWidth = -1;
    model->Group1Support = 0x8003U;
    model->SwitchSelection = -1;
    model->CheckSelection = -1;
}

static void
__ModelLegacy(
    _Out_ struct CardModel* model)
{
    __ModelVersion2(model);
    model->Kind = CardLegacy;
    model->HighCapacity = false;
    memcpy(model->Csd, g_csd2GiB, sizeof(g_csd2GiB));
}

static void
__Silent(
    _InOut_ struct CardModel* model,
    _Out_   SDResult_t*       result)
{
    result->Status = OS_ETIMEOUT;
    result->TransportErrors = SD_TRANSPORT_COMMAND_TIMEOUT;
    model->IllegalPending = true;
}

// Card status for an R1 answer: the current state, and ILLEGAL_COMMAND when
// the previous command got no answer.
static uint32_t
__CardStatus(
    _InOut_ struct CardModel* model)
{
    uint32_t status = model->State << 9;

    if (model->IllegalPending) {
        status |= SD_R1_ILLEGAL_COMMAND;
        model->IllegalPending = false;
    }
    return status;
}

static void
__AnswerOpCond(
    _InOut_ struct CardModel*  model,
    _In_    const SDRequest_t* request,
    _Out_   SDResult_t*        result)
{
    bool hcs = (request->Argument & SD_OCR_HCS) != 0;
    bool busy = model->BusyAnswers != 0 || (model->HighCapacity && !hcs && !model->CcsWithoutHcs);

    *result = __Success(0x00FF8000U);
    if (busy) {
        if (model->BusyAnswers > 0) {
            model->BusyAnswers--;
        }
        return;
    }
    result->Response[0] |= SD_OCR_READY;
    if (model->HighCapacity) {
        result->Response[0] |= SD_OCR_CCS;
    }
    if (model->Uhs && (request->Argument & 0x01000000U) != 0) {
        result->Response[0] |= 0x01000000U;
    }
    model->State = SD_STATE_READY;
}

static void
__AnswerAddress(
    _InOut_ struct CardModel* model,
    _Out_   SDResult_t*       result)
{
    uint32_t address = CARD_ADDRESS;

    if (model->ZeroAddressAnswers > 0) {
        model->ZeroAddressAnswers--;
        address = 0;
    }
    *result = __Success((address << 16) | (model->State << 9));
    model->State = SD_STATE_STANDBY;
}

static void
__AnswerScr(
    _InOut_ struct CardModel*  model,
    _In_    const SDRequest_t* request,
    _Out_   SDResult_t*        result)
{
    uint64_t offset = request->Data.Segments[0].Address - CONTROL_ADDRESS;

    assert(offset + 8 <= sizeof(g_controlBuffer.Memory));
    memcpy(&g_controlBuffer.Memory[offset], model->Scr, sizeof(model->Scr));
    *result = __Success(__CardStatus(model) | SD_R1_READY_FOR_DATA | SD_R1_APP_CMD);
    result->ConfirmedBytes = 8;
}

// Copies a 64-byte status block to the request's place in the control buffer.
static void
__PutStatusBlock(
    _In_ const SDRequest_t* request,
    _In_ const uint8_t      block[64])
{
    uint64_t offset = request->Data.Segments[0].Address - CONTROL_ADDRESS;

    assert(offset + 64 <= sizeof(g_controlBuffer.Memory));
    memcpy(&g_controlBuffer.Memory[offset], block, 64);
}

// ACMD13: the SD status. DAT_BUS_WIDTH sits in bits 511:510.
static void
__AnswerSsr(
    _InOut_ struct CardModel*  model,
    _In_    const SDRequest_t* request,
    _Out_   SDResult_t*        result)
{
    uint8_t  block[64] = { 0 };
    uint32_t width = model->SsrWidth >= 0 ? (uint32_t)model->SsrWidth : model->BusWidthArgument;

    block[0] = (uint8_t)(width << 6);
    __PutStatusBlock(request, block);
    *result = __Success(__CardStatus(model) | SD_R1_READY_FOR_DATA | SD_R1_APP_CMD);
    result->ConfirmedBytes = 64;
}

// CMD6: the switch status. The maximum current is in bytes 0 and 1, the
// group 1 support bits in bytes 12 and 13, the selected function of group 1
// in the low half of byte 16 and the data structure version in byte 17.
static void
__AnswerSwitch(
    _InOut_ struct CardModel*  model,
    _In_    const SDRequest_t* request,
    _Out_   SDResult_t*        result)
{
    uint8_t  block[64] = { 0 };
    uint32_t function = request->Argument & 0xFU;
    bool     switchMode = (request->Argument & 0x80000000U) != 0;

    assert((request->Argument & 0x7FFFFFF0U) == 0x00FFFFF0U);
    if (!model->EchoSelection && (model->Group1Support & (1U << function)) == 0) {
        function = 0xFU;
    }
    if (switchMode && model->SwitchSelection >= 0) {
        function = (uint32_t)model->SwitchSelection;
    }
    if (!switchMode && model->CheckSelection >= 0) {
        function = (uint32_t)model->CheckSelection;
    }
    if (switchMode && function != 0xFU) {
        model->AccessMode = function;
    }
    block[1] = 100;
    block[12] = (uint8_t)(model->Group1Support >> 8);
    block[13] = (uint8_t)model->Group1Support;
    block[16] = (uint8_t)(0xF0U | function);
    block[17] = switchMode && model->CorruptSwitchMode ? 7U : model->SwitchVersion;
    __PutStatusBlock(request, block);
    *result = __Success(__CardStatus(model) | SD_R1_READY_FOR_DATA);
    result->ConfirmedBytes = 64;
}

static void
__AnswerByOpcode(
    _InOut_ struct CardModel*  model,
    _In_    const SDRequest_t* request,
    _In_    bool               appCommand,
    _Out_   SDResult_t*        result)
{
    switch (request->Opcode) {
        case 0:
            model->State = SD_STATE_IDLE;
            model->IllegalPending = false;
            *result = __Success(0);
            return;
        case 8:
            if (model->Kind != CardVersion2) {
                __Silent(model, result);
                return;
            }
            *result = __Success((request->Argument ^ (model->WrongEcho ? 0x55U : 0U)) & 0xFFFU);
            return;
        case 55:
            if (model->Kind == CardEmpty) {
                __Silent(model, result);
                return;
            }
            *result = __Success(__CardStatus(model) | (model->NoAppCommand ? 0U : SD_R1_APP_CMD));
            model->AppCommand = !model->NoAppCommand;
            return;
        case 41:
            if (!appCommand || model->SilentOpCond) {
                __Silent(model, result);
                return;
            }
            __AnswerOpCond(model, request, result);
            return;
        case 11:
            // Only a card that accepted 1.8 V gets CMD11, right after ACMD41.
            assert(model->Uhs && model->State == SD_STATE_READY && request->Argument == 0);
            *result = __Success(__CardStatus(model));
            model->SignalState = CardSignalSwitching;
            return;
        case 19:
            assert(model->State == SD_STATE_TRANSFER && model->SignalState == CardSignal180);
            model->TuningRequests++;
            memset(result, 0, sizeof(*result));
            result->Status = model->TuningStatus;
            if (model->TuningStatus != OS_EOK) {
                result->TransportErrors = SD_TRANSPORT_DATA_TIMEOUT;
            }
            return;
        case 2:
            // At 1.8 V the card answers only once the switch is complete.
            assert(model->SignalState != CardSignalSwitching);
            *result = __Success(0);
            memcpy(result->Response, model->Cid, sizeof(model->Cid));
            model->State = SD_STATE_IDENT;
            return;
        case 3:
            __AnswerAddress(model, result);
            return;
        case 9:
            assert(request->Argument == (uint32_t)CARD_ADDRESS << 16);
            *result = __Success(0);
            memcpy(result->Response, model->Csd, sizeof(model->Csd));
            return;
        case 7:
            *result = __Success(__CardStatus(model));
            model->State = SD_STATE_TRANSFER;
            return;
        case 16:
            *result = __Success(__CardStatus(model) | SD_R1_READY_FOR_DATA);
            return;
        case 51:
            if (!appCommand) {
                __Silent(model, result);
                return;
            }
            __AnswerScr(model, request, result);
            return;
        case 13:
            if (appCommand) {
                __AnswerSsr(model, request, result);
                return;
            }
            *result = __Success((model->FinalState << 9) | SD_R1_READY_FOR_DATA);
            return;
        case 6:
            if (!appCommand) {
                __AnswerSwitch(model, request, result);
                return;
            }
            if (model->SilentBusWidth) {
                __Silent(model, result);
                return;
            }
            assert(request->Argument == 0 || request->Argument == 2);
            model->BusWidthArgument = request->Argument;
            *result = __Success(__CardStatus(model) | SD_R1_APP_CMD);
            return;
        default:
            assert(!"unexpected command");
    }
}

// Answers the pending request the way the model card would, including the
// host's own card error check for R1 and R1b.
static SDResult_t
__Answer(
    _InOut_ struct CardModel*  model,
    _In_    const SDRequest_t* request)
{
    SDResult_t result = { 0 };
    bool       appCommand = model->AppCommand;

    model->AppCommand = false;
    model->CommandNumber++;
    if (model->CommandNumber == model->FaultAt) {
        result.Status = model->FaultStatus;
        result.TransportErrors = model->FaultTransport;
        result.HardwareStopped = !model->FaultHardwareRunning;
        return result;
    }

    __AnswerByOpcode(model, request, appCommand, &result);
    if (model->CommandNumber == model->CardErrorAt) {
        result.Response[0] |= model->CardErrorBits;
        // A card that reports an error for CMD55 does not take the next
        // command as an application command.
        if (request->Opcode == 55) {
            model->AppCommand = false;
        }
    }
    if (request->ResponseType == SDResponseR1 || request->ResponseType == SDResponseR1b) {
        result.CardErrors = result.Response[0] & request->CardErrorMask;
    }
    result.HardwareStopped = true;
    return result;
}

static void
__RunCard(
    _InOut_ struct CardModel* model)
{
    int guard;

    g_runningModel = model;
    for (guard = 0; guard < 10000; guard++) {
        if (g_pending != NULL) {
            SDResult_t result = __Answer(model, g_pending);
            __Complete(&result);
            continue;
        }
        if (g_scheduled != NULL) {
            __RunScheduled();
            continue;
        }
        g_runningModel = NULL;
        return;
    }
    assert(!"the sequence did not end");
}

/////////////////////////////////////////////////////////////////////////////
// Card setup helpers.

static SDCard_t               g_card;
static int                    g_setupDoneCount;
static enum SDCardSetupResult g_setupResult;
static oserr_t                g_setupStatus;
static int                    g_setupContext;

static void
__SetupDone(
    _In_ SDCard_t*              card,
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status,
    _In_ void*                  context)
{
    assert(card == &g_card);
    assert(context == &g_setupContext);
    assert(g_setupDoneCount == 0);
    g_setupDoneCount++;
    g_setupResult = result;
    g_setupStatus = status;
}

static void
__StartSetup(void)
{
    g_setupDoneCount = 0;
    g_setupResult = (enum SDCardSetupResult)-1;
    g_setupStatus = OS_EUNKNOWN;
    assert(SDCardSetup(&g_card, &g_host, __SetupDone, &g_setupContext) == OS_EOK);
}

static void
__Setup(
    _InOut_ struct CardModel* model)
{
    memset(&g_card, 0, sizeof(g_card));
    __StartSetup();
    __RunCard(model);
    assert(g_setupDoneCount == 1);
    assert(g_pending == NULL && g_scheduled == NULL);
}

static void
__SetupWithOptions(
    _InOut_ struct CardModel*           model,
    _In_    const SDCardSetupOptions_t* options)
{
    memset(&g_card, 0, sizeof(g_card));
    g_setupDoneCount = 0;
    g_setupResult = (enum SDCardSetupResult)-1;
    g_setupStatus = OS_EUNKNOWN;
    assert(SDCardSetupWithOptions(&g_card, &g_host, options, __SetupDone, &g_setupContext) == OS_EOK);
    __RunCard(model);
    assert(g_setupDoneCount == 1);
    assert(g_pending == NULL && g_scheduled == NULL);
}

static void
__ExpectSetupResult(
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status,
    _In_ const char*            stepName)
{
    if (g_setupResult != result) {
        fprintf(stderr, "setup result %d, expected %d, after \"%s\"\n", (int)g_setupResult, (int)result, g_lastError);
    }
    assert(g_setupResult == result);
    assert(g_setupStatus == status);
    assert(g_card.State == SDCardStateFailed);
    // The timing the failed part switched to: high speed unless a test of
    // the SD UHS timings says otherwise.
    if (result == SDCardSetupTimingFailed) {
        assert(SDCardSetupFailedTiming(&g_card) == g_expectedFailedTiming);
    }
    assert(g_errorLogs == 1);
    if (strstr(g_lastError, stepName) == NULL) {
        fprintf(stderr, "error log \"%s\" does not name \"%s\"\n", g_lastError, stepName);
    }
    assert(strstr(g_lastError, stepName) != NULL);
}

// A command reached the card and failed.
static void
__ExpectSetupFailed(
    _In_ oserr_t     status,
    _In_ const char* stepName)
{
    __ExpectSetupResult(SDCardSetupFailed, status, stepName);
}

// The step failed in the host before its command reached the card.
static void
__ExpectSetupHostFailed(
    _In_ oserr_t     status,
    _In_ const char* stepName)
{
    __ExpectSetupResult(SDCardSetupHostFailed, status, stepName);
}

// A register read that the host's control buffer cannot take: one ERROR line
// names the cause, and the runner's line names the step.
static void
__ExpectControlBufferRefused(
    _In_ oserr_t     status,
    _In_ const char* stepName,
    _In_ const char* cause)
{
    assert(g_errorLogs == 2 && strstr(g_firstError, cause) != NULL);
    g_errorLogs = 1;
    __ExpectSetupHostFailed(status, stepName);
}

// The commands of a version 2 setup from CMD0 to ACMD41 when the card is
// ready at once, with the given ACMD41 argument.
static void
__ExpectVersion2Start(
    _In_ uint32_t opCondArgument)
{
    __ExpectPowerCycle(400000, POWER_ON_BASE_US + 185);
    __ExpectCommand(0, 0, SDResponseNone);
    __ExpectCommand(8, 0x1AA, SDResponseR7);
    __ExpectCommand(55, 0, SDResponseR1);
    __ExpectCommand(41, opCondArgument, SDResponseR3);
}

// Everything after ACMD41 for a card at CARD_ADDRESS.
static void
__ExpectIdentification(
    _In_ bool     blockLength,
    _In_ uint32_t finalClockHz)
{
    uint32_t address = (uint32_t)CARD_ADDRESS << 16;

    __ExpectCommand(2, 0, SDResponseR2);
    __ExpectCommand(3, 0, SDResponseR6);
    __ExpectCommand(9, address, SDResponseR2);
    __ExpectCommand(7, address, SDResponseR1b);
    if (blockLength) {
        __ExpectCommand(16, 512, SDResponseR1);
    }
    __ExpectCommand(55, address, SDResponseR1);
    __ExpectCommand(51, 0, SDResponseR1);
    __ExpectCommand(13, address, SDResponseR1);
    __Expect(EventCardState);
    __ExpectBus(finalClockHz, SDBusPowerOn);
}

/////////////////////////////////////////////////////////////////////////////
// Register tests.

static void
TestCid(void)
{
    SDCid_t cid;

    assert(SDCidDecode(g_cid, &cid) == OS_EOK);
    assert(cid.ManufacturerId == 0x03);
    assert(strcmp(cid.OemId, "SD") == 0);
    assert(strcmp(cid.ProductName, "SU04G") == 0);
    assert(cid.ProductRevision == 0x80);
    assert(cid.SerialNumber == 0x12345678U);
    assert(cid.ManufactureYear == 2013);
    assert(cid.ManufactureMonth == 4);
    assert(SDCidDecode(NULL, &cid) == OS_EINVALPARAMS);
    assert(SDCidDecode(g_cid, NULL) == OS_EINVALPARAMS);
    printf("CID decoding passed\n");
}

static void
TestCsdVersion1(void)
{
    uint32_t words[4];
    SDCsd_t  csd;

    // The literal vector matches the fields written by the test encoder.
    memset(words, 0, sizeof(words));
    memcpy(words, g_csd2GiB, sizeof(words));
    __PutBits(words, 62, 12, 4095);
    __PutBits(words, 47, 3, 7);
    __PutBits(words, 80, 4, 10);
    assert(memcmp(words, g_csd2GiB, sizeof(words)) == 0);

    assert(SDCsdDecode(g_csd2GiB, &csd) == OS_EOK);
    assert(csd.Structure == SD_CSD_VERSION_1);
    assert(csd.TransferSpeed == 0x32);
    assert(csd.CommandClasses == 0x5F5);
    assert(csd.ReadBlockLengthLog2 == 10);
    assert(csd.DeviceSize == 4095);
    assert(csd.DeviceSizeMultiplier == 7);
    assert(csd.SectorCount == 4194304ULL);
    assert(!csd.PermanentWriteProtect && !csd.TemporaryWriteProtect);

    // 4 GiB with 2048-byte blocks, the largest version 1 card.
    __PutBits(words, 80, 4, 11);
    assert(SDCsdDecode(words, &csd) == OS_EOK);
    assert(csd.SectorCount == 8388608ULL);

    // 512-byte blocks: C_SIZE 1000, C_SIZE_MULT 3. 1001 * 32 blocks.
    __PutBits(words, 80, 4, 9);
    __PutBits(words, 62, 12, 1000);
    __PutBits(words, 47, 3, 3);
    assert(SDCsdDecode(words, &csd) == OS_EOK);
    assert(csd.SectorCount == 1001ULL * 32ULL);

    // Block lengths below 512 bytes and the reserved values are rejected.
    memset(&csd, 0xA5, sizeof(csd));
    __PutBits(words, 80, 4, 8);
    assert(SDCsdDecode(words, &csd) == OS_EPROTOCOL);
    __PutBits(words, 80, 4, 12);
    assert(SDCsdDecode(words, &csd) == OS_EPROTOCOL);
    assert(csd.Structure == 0xA5);

    // Write protect bits.
    memcpy(words, g_csd2GiB, sizeof(words));
    __PutBits(words, 13, 1, 1);
    assert(SDCsdDecode(words, &csd) == OS_EOK);
    assert(csd.PermanentWriteProtect && !csd.TemporaryWriteProtect);
    __PutBits(words, 13, 1, 0);
    __PutBits(words, 12, 1, 1);
    assert(SDCsdDecode(words, &csd) == OS_EOK);
    assert(!csd.PermanentWriteProtect && csd.TemporaryWriteProtect);
    printf("CSD version 1 decoding passed\n");
}

static void
TestCsdVersion2(void)
{
    uint32_t words[4];
    SDCsd_t  csd;

    __CsdVersion2(words, 0xFFFF);
    assert(memcmp(words, g_csd32GiB, sizeof(words)) == 0);
    assert(SDCsdDecode(g_csd32GiB, &csd) == OS_EOK);
    assert(csd.Structure == SD_CSD_VERSION_2);
    assert(csd.DeviceSize == 0xFFFF);
    assert(csd.ReadBlockLengthLog2 == 9);
    assert(csd.SectorCount == 67108864ULL);

    // 64 GiB.
    __CsdVersion2(words, 0x1FFFF);
    assert(SDCsdDecode(words, &csd) == OS_EOK);
    assert(csd.SectorCount == 134217728ULL);

    // The largest C_SIZE gives 2^32 sectors, one more than 32-bit arithmetic
    // can hold.
    __CsdVersion2(words, 0x3FFFFF);
    assert(SDCsdDecode(words, &csd) == OS_EOK);
    assert(csd.SectorCount == 4294967296ULL);

    // Version 2 always has 512-byte read blocks.
    __CsdVersion2(words, 0xFFFF);
    __PutBits(words, 80, 4, 10);
    assert(SDCsdDecode(words, &csd) == OS_EPROTOCOL);

    // Version 3 (SDUC) and the reserved value are not supported, and the
    // output stays unchanged.
    memset(&csd, 0xA5, sizeof(csd));
    __CsdVersion2(words, 0xFFFF);
    __PutBits(words, 126, 2, 2);
    assert(SDCsdDecode(words, &csd) == OS_ENOTSUPPORTED);
    __PutBits(words, 126, 2, 3);
    assert(SDCsdDecode(words, &csd) == OS_ENOTSUPPORTED);
    assert(csd.Structure == 0xA5);
    assert(SDCsdDecode(NULL, &csd) == OS_EINVALPARAMS);
    assert(SDCsdDecode(words, NULL) == OS_EINVALPARAMS);
    printf("CSD version 2 decoding passed\n");
}

static void
TestScr(void)
{
    uint8_t data[8];
    SDScr_t scr;

    assert(SDScrDecode(g_scr, &scr) == OS_EOK);
    assert(scr.Structure == 0);
    assert(scr.SpecVersion == 2);
    assert(scr.SpecVersion3 && scr.SpecVersion4);
    assert(scr.SpecVersionX == 0);
    assert(!scr.DataAfterErase);
    assert(scr.Security == 3);
    assert(scr.BusWidths == (SD_SCR_BUS_WIDTH_1 | SD_SCR_BUS_WIDTH_4));
    assert(scr.CommandSupport == (SD_SCR_COMMAND_SPEED_CLASS | SD_SCR_COMMAND_SET_BLOCK_COUNT));

    // SD_SPECX spans bytes 2 and 3: bits 41:38 = 0b0110.
    memcpy(data, g_scr, sizeof(data));
    data[2] = 0x81;
    data[3] = 0x80;
    assert(SDScrDecode(data, &scr) == OS_EOK);
    assert(scr.SpecVersionX == 6);
    assert(!scr.SpecVersion4);

    // An unknown structure version and a missing one-line bus are rejected.
    memset(&scr, 0xA5, sizeof(scr));
    memcpy(data, g_scr, sizeof(data));
    data[0] = 0x12;
    assert(SDScrDecode(data, &scr) == OS_ENOTSUPPORTED);
    memcpy(data, g_scr, sizeof(data));
    data[1] = 0x34;
    assert(SDScrDecode(data, &scr) == OS_EPROTOCOL);
    assert(scr.Structure == 0xA5);
    assert(SDScrDecode(NULL, &scr) == OS_EINVALPARAMS);
    printf("SCR decoding passed\n");
}

static void
TestSsr(void)
{
    uint8_t data[64];
    SDSsr_t status;

    // Four lines (0b10 in bits 511:510), secured mode (bit 509) and card
    // type 1 (bits 495:480, bytes 2 and 3).
    memset(data, 0, sizeof(data));
    data[0] = 0xA0;
    data[3] = 0x01;
    assert(SDSsrDecode(data, &status) == OS_EOK);
    assert(status.BusWidth == SD_SSR_BUS_WIDTH_4);
    assert(status.SecuredMode);
    assert(status.CardType == 1);

    // One line, nothing else set. The other bits of byte 0 do not leak in.
    data[0] = 0x1F;
    data[3] = 0x00;
    assert(SDSsrDecode(data, &status) == OS_EOK);
    assert(status.BusWidth == SD_SSR_BUS_WIDTH_1);
    assert(!status.SecuredMode && status.CardType == 0);

    // The reserved widths 1 and 3 are rejected, and the output stays as it was.
    memset(&status, 0xA5, sizeof(status));
    data[0] = 0x40;
    assert(SDSsrDecode(data, &status) == OS_EPROTOCOL);
    data[0] = 0xC0;
    assert(SDSsrDecode(data, &status) == OS_EPROTOCOL);
    assert(status.BusWidth == 0xA5);
    assert(SDSsrDecode(NULL, &status) == OS_EINVALPARAMS);
    assert(SDSsrDecode(data, NULL) == OS_EINVALPARAMS);
    printf("SD status decoding passed\n");
}

static void
TestSwitchStatus(void)
{
    uint8_t          data[64];
    SDSwitchStatus_t status;

    // 200 mA (bits 511:496), group 1 supports functions 0, 1 and 15 (bits
    // 415:400), function 1 selected (bits 379:376), group 2 bits set around
    // it, data structure version 1 (bits 375:368).
    memset(data, 0, sizeof(data));
    data[0] = 0x00;
    data[1] = 0xC8;
    data[12] = 0x80;
    data[13] = 0x03;
    data[16] = 0xF1;
    data[17] = 0x01;
    assert(SDSwitchStatusDecode(data, &status) == OS_EOK);
    assert(status.MaximumCurrentMa == 200);
    assert(status.Group1Support == 0x8003);
    assert(status.Group1Selection == SD_SWITCH_ACCESS_HIGH_SPEED);
    assert(status.StructureVersion == SD_SWITCH_STATUS_VERSION_1);

    // The error value, and version 0.
    data[16] = 0x0F;
    data[17] = 0x00;
    assert(SDSwitchStatusDecode(data, &status) == OS_EOK);
    assert(status.Group1Selection == SD_SWITCH_FUNCTION_ERROR);
    assert(status.StructureVersion == SD_SWITCH_STATUS_VERSION_0);

    // Unknown versions and a group 1 without default speed are rejected,
    // and the output stays as it was.
    memset(&status, 0xA5, sizeof(status));
    data[17] = 0x02;
    assert(SDSwitchStatusDecode(data, &status) == OS_ENOTSUPPORTED);
    data[17] = 0x00;
    data[13] = 0x02;
    assert(SDSwitchStatusDecode(data, &status) == OS_EPROTOCOL);
    assert(status.Group1Selection == 0xA5);
    assert(SDSwitchStatusDecode(NULL, &status) == OS_EINVALPARAMS);
    assert(SDSwitchStatusDecode(data, NULL) == OS_EINVALPARAMS);
    printf("Switch status decoding passed\n");
}

/////////////////////////////////////////////////////////////////////////////
// Sequence runner tests.

#define SCRIPT_STEPS    4
#define SCRIPT_VERDICTS 8

struct ScriptStep {
    SDStart_t   Start;
    SDVerdict_t Verdicts[SCRIPT_VERDICTS];
    int         VerdictCount;
    int         StartCalls;
    int         FinishCalls;
};

static struct ScriptStep g_script[SCRIPT_STEPS];
static SDSequence_t      g_sequence;
static int               g_runnerContext;
// Response format of the commands the script steps send.
static enum SDResponseType g_scriptResponseType;
static int               g_runnerDoneCount;
static oserr_t           g_runnerStatus;
// Order in which the steps started, as step numbers.
static int               g_startOrder[64];
static int               g_startOrderCount;

static SDStart_t
__ScriptStart(
    _In_ int          index,
    _In_ void*        context,
    _In_ SDRequest_t* request)
{
    struct ScriptStep* step = &g_script[index];

    assert(context == &g_runnerContext);
    assert(request == &g_sequence.Request);
    // The runner hands every step a zeroed request.
    assert(request->Opcode == 0 && request->Argument == 0 && request->Complete == NULL);
    step->StartCalls++;
    assert(g_startOrderCount < 64);
    g_startOrder[g_startOrderCount++] = index;
    if (step->Start.Kind == SDStartKindSubmit) {
        request->Opcode = (uint8_t)(10 + index);
        request->ResponseType = g_scriptResponseType;
        request->CommandTimeoutUs = 1000;
    }
    return step->Start;
}

static SDVerdict_t
__ScriptFinish(
    _In_ int               index,
    _In_ void*             context,
    _In_ const SDResult_t* result)
{
    struct ScriptStep* step = &g_script[index];
    int                verdict = step->FinishCalls;

    assert(context == &g_runnerContext);
    assert(result == &g_sequence.Request.Result);
    assert(step->VerdictCount > 0);
    if (verdict >= step->VerdictCount) {
        verdict = step->VerdictCount - 1;
    }
    step->FinishCalls++;
    return step->Verdicts[verdict];
}

#define SCRIPT_STEP_FUNCTIONS(index)                                                     \
    static SDStart_t __Step##index##Start(void* context, SDRequest_t* request)           \
    {                                                                                    \
        return __ScriptStart(index, context, request);                                   \
    }                                                                                    \
    static SDVerdict_t __Step##index##Finish(void* context, const SDResult_t* result)    \
    {                                                                                    \
        return __ScriptFinish(index, context, result);                                   \
    }

SCRIPT_STEP_FUNCTIONS(0)
SCRIPT_STEP_FUNCTIONS(1)
SCRIPT_STEP_FUNCTIONS(2)
SCRIPT_STEP_FUNCTIONS(3)

static const SDStep_t g_scriptSteps[SCRIPT_STEPS] = {
    { "first",  __Step0Start, __Step0Finish },
    { "second", __Step1Start, __Step1Finish },
    { "third",  __Step2Start, __Step2Finish },
    { "fourth", __Step3Start, __Step3Finish },
};

static void
__RunnerDone(
    _In_ void*   context,
    _In_ oserr_t status)
{
    assert(context == &g_runnerContext);
    assert(g_runnerDoneCount == 0);
    assert(g_sequence.State == SDSequenceStateIdle);
    g_runnerDoneCount++;
    g_runnerStatus = status;
}

// Every step submits and goes on to the next one, unless a test changes it.
static void
__ResetScript(void)
{
    int i;

    __ResetHost();
    memset(g_script, 0, sizeof(g_script));
    for (i = 0; i < SCRIPT_STEPS; i++) {
        g_script[i].Start = SDStartSubmit();
        g_script[i].Verdicts[0] = SDVerdictNext();
        g_script[i].VerdictCount = 1;
    }
    memset(&g_sequence, 0, sizeof(g_sequence));
    g_scriptResponseType = SDResponseR1;
    g_runnerDoneCount = 0;
    g_runnerStatus = OS_EUNKNOWN;
    g_startOrderCount = 0;
}

static void
__StartScript(void)
{
    assert(SDSequenceStart(
        &g_sequence, &g_host, "test", g_scriptSteps, SCRIPT_STEPS, __RunnerDone, &g_runnerContext) == OS_EOK);
}

// Answers every request with success and runs every delay until the
// sequence ends.
static void
__RunScript(void)
{
    int guard;

    for (guard = 0; guard < 1000 && g_runnerDoneCount == 0; guard++) {
        if (g_pending != NULL) {
            SDResult_t result = __Success(0);
            __Complete(&result);
        } else if (g_scheduled != NULL) {
            __RunScheduled();
        } else {
            break;
        }
    }
    assert(g_runnerDoneCount == 1);
    assert(g_pending == NULL && g_scheduled == NULL);
}

static void
__CheckStartOrder(
    _In_ const int* order,
    _In_ int        count)
{
    int i;

    assert(g_startOrderCount == count);
    for (i = 0; i < count; i++) {
        assert(g_startOrder[i] == order[i]);
    }
}

static void
TestRunnerNext(void)
{
    static const int order[] = { 0, 1, 2, 3 };
    int              i;

    __ResetScript();
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EOK);
    __CheckStartOrder(order, 4);
    assert(g_eventCount == 4);
    for (i = 0; i < 4; i++) {
        assert(g_events[i].Kind == EventCommand && g_events[i].Request.Opcode == 10 + i);
        assert(g_script[i].FinishCalls == 1);
    }
    assert(g_errorLogs == 0);

    // A finished sequence can start again.
    g_runnerDoneCount = 0;
    g_startOrderCount = 0;
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EOK && g_startOrderCount == 4);
    printf("Runner next passed\n");
}

static void
TestRunnerGoTo(void)
{
    static const int orderNow[] = { 0, 1, 0, 1, 2, 3 };
    static const int orderLater[] = { 0, 1, 1, 2, 3 };

    // Without a delay the target runs at once, and nothing is scheduled.
    __ResetScript();
    g_script[1].Verdicts[0] = SDVerdictGoTo(0, 0);
    g_script[1].Verdicts[1] = SDVerdictNext();
    g_script[1].VerdictCount = 2;
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EOK);
    __CheckStartOrder(orderNow, 6);
    assert(g_eventCount == 6);

    // With a delay the runner schedules it and runs the target afterwards.
    __ResetScript();
    g_script[1].Verdicts[0] = SDVerdictGoTo(1, 500);
    g_script[1].Verdicts[1] = SDVerdictNext();
    g_script[1].VerdictCount = 2;
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EOK);
    __CheckStartOrder(orderLater, 5);
    assert(g_events[2].Kind == EventDelay && g_events[2].DelayUs == 500);
    assert(g_events[3].Kind == EventCommand && g_events[3].Request.Opcode == 11);
    assert(g_nowUs == 500);

    // A target outside the table fails the step.
    __ResetScript();
    g_script[0].Verdicts[0] = SDVerdictGoTo(SCRIPT_STEPS, 0);
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EINVALPARAMS);
    assert(g_errorLogs == 1 && strstr(g_lastError, "first") != NULL);
    // A table error is the driver's, never the card's.
    assert(strstr(g_lastError, "step table error") != NULL);
    assert(g_sequence.Failure == SDSequenceFailureHost);
    printf("Runner go to passed\n");
}

static void
TestRunnerStartKinds(void)
{
    static const int order[] = { 0, 1, 2, 3 };

    // Done and skip go on at once, a delay goes on after the delay. Only the
    // last step sends a command, and only it gets a Finish call.
    __ResetScript();
    g_script[0].Start = SDStartNoCommand();
    g_script[1].Start = SDStartSkip();
    g_script[2].Start = SDStartDelay(300);
    __StartScript();
    assert(g_runnerDoneCount == 0);
    assert(g_eventCount == 1 && g_events[0].Kind == EventDelay && g_events[0].DelayUs == 300);
    __RunScript();
    assert(g_runnerStatus == OS_EOK);
    __CheckStartOrder(order, 4);
    assert(g_eventCount == 2 && g_events[1].Kind == EventCommand && g_events[1].Request.Opcode == 13);
    assert(g_script[0].FinishCalls == 0 && g_script[1].FinishCalls == 0 && g_script[2].FinishCalls == 0);
    assert(g_script[3].FinishCalls == 1);

    // Steps that send nothing can end the sequence before done returns.
    __ResetScript();
    g_script[0].Start = SDStartNoCommand();
    g_script[1].Start = SDStartNoCommand();
    g_script[2].Start = SDStartSkip();
    g_script[3].Start = SDStartNoCommand();
    __StartScript();
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_EOK);
    assert(g_eventCount == 0);

    // A delay on the last step ends the sequence once the delay is over.
    __ResetScript();
    g_script[3].Start = SDStartDelay(40);
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EOK);
    assert(g_events[g_eventCount - 1].Kind == EventDelay && g_nowUs == 40);
    printf("Runner start kinds passed\n");
}

static void
TestRunnerFailures(void)
{
    // A failed Finish stops the sequence, logs the step name and reports the error.
    __ResetScript();
    g_script[1].Verdicts[0] = SDVerdictFail(OS_EDEVFAULT);
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EDEVFAULT);
    assert(g_script[2].StartCalls == 0 && g_script[3].StartCalls == 0);
    assert(g_errorLogs == 1);
    assert(strstr(g_lastError, "test") != NULL && strstr(g_lastError, "second") != NULL);
    // The line carries the command and its result, because the host engine
    // logs a command the card did not answer only as a trace.
    assert(strstr(g_lastError, "CMD11 (argument 0x00000000) ended with 0, transport 0x0000") != NULL);
    // The response shows why a step failed on the card's answer.
    assert(strstr(g_lastError, "response 0x00000000") != NULL);
    assert(g_sequence.Failure == SDSequenceFailureCommand);

    // An R2 response is logged with all four words.
    __ResetScript();
    g_scriptResponseType = SDResponseR2;
    g_script[0].Verdicts[0] = SDVerdictFail(OS_EPROTOCOL);
    __StartScript();
    {
        SDResult_t result = __Success(0x11111111U);

        result.Response[1] = 0x22222222U;
        result.Response[2] = 0x33333333U;
        result.Response[3] = 0x44444444U;
        __Complete(&result);
    }
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_EPROTOCOL);
    assert(strstr(g_lastError, "response 11111111 22222222 33333333 44444444") != NULL);

    // A command without a response says so.
    __ResetScript();
    g_scriptResponseType = SDResponseNone;
    g_script[0].Verdicts[0] = SDVerdictFail(OS_EPROTOCOL);
    __StartScript();
    __RunScript();
    assert(strstr(g_lastError, "no response") != NULL);

    // A failed Start does the same, before done returns.
    __ResetScript();
    g_script[0].Start = SDStartFail(OS_ENOTSUPPORTED);
    __StartScript();
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ENOTSUPPORTED);
    assert(g_eventCount == 0 && g_errorLogs == 1 && strstr(g_lastError, "first") != NULL);
    assert(g_sequence.Failure == SDSequenceFailureHost);

    // A check that found the card in the wrong state ends the same way, but
    // as the card's failure: it counts as a failed command. The line names
    // the step and the status, and no command, because the step had none.
    __ResetScript();
    g_script[0].Start = SDStartCheckFailed(OS_EPROTOCOL);
    __StartScript();
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_EPROTOCOL);
    assert(g_eventCount == 0 && g_errorLogs == 1 && strstr(g_lastError, "first") != NULL);
    assert(strstr(g_lastError, "not in the state the step checks for") != NULL);
    assert(strstr(g_lastError, "CMD") == NULL);
    assert(g_sequence.Failure == SDSequenceFailureCommand);
    assert(g_script[1].StartCalls == 0);
    __ResetScript();
    g_script[0].Start = SDStartCheckFailed(OS_EOK);
    __StartScript();
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_EUNKNOWN);
    assert(g_sequence.Failure == SDSequenceFailureCommand);

    // A failure without an error code still reports an error, from Finish
    // and from Start alike.
    __ResetScript();
    g_script[0].Verdicts[0] = SDVerdictFail(OS_EOK);
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EUNKNOWN);
    __ResetScript();
    g_script[0].Start = SDStartFail(OS_EOK);
    __StartScript();
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_EUNKNOWN);

    // A verdict the runner does not know is a table error, not the card's.
    __ResetScript();
    g_script[0].Verdicts[0].Kind = (enum SDVerdictKind)99;
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EINVALPARAMS && g_sequence.Failure == SDSequenceFailureHost);
    assert(strstr(g_lastError, "step table error") != NULL);

    // End stops early with the given outcome and logs nothing.
    __ResetScript();
    g_script[0].Verdicts[0] = SDVerdictEnd(OS_ENOENT);
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_ENOENT && g_errorLogs == 0 && g_script[1].StartCalls == 0);
    assert(g_sequence.Failure == SDSequenceFailureNone);

    // Finish ends successfully and skips the remaining steps.
    __ResetScript();
    g_script[1].Verdicts[0] = SDVerdictEndSuccess();
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EOK && g_script[2].StartCalls == 0);

    // A rejected submission fails the step with the host's error.
    __ResetScript();
    g_submitFailAt = 2;
    g_submitFailStatus = OS_EBUSY;
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EBUSY && g_errorLogs == 1 && strstr(g_lastError, "second") != NULL);
    assert(g_script[1].FinishCalls == 0);
    assert(g_sequence.Failure == SDSequenceFailureHost);

    // A failed Schedule call fails the step.
    __ResetScript();
    g_script[0].Start = SDStartDelay(10);
    g_scheduleStatus = OS_EINVALPARAMS;
    __StartScript();
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_EINVALPARAMS);
    assert(g_sequence.Failure == SDSequenceFailureHost);
    printf("Runner failures passed\n");
}

static void
TestRunnerHardwareRunning(void)
{
    SDResult_t result;

    // Without proof that the hardware stopped, Finish is not called and the
    // sequence fails with SDSequenceFailureNoStopProof. A request that
    // reported no error still ends with one.
    __ResetScript();
    __StartScript();
    result = __Success(0);
    result.HardwareStopped = false;
    __Complete(&result);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_EUNKNOWN);
    assert(g_sequence.Failure == SDSequenceFailureNoStopProof);
    assert(g_script[0].FinishCalls == 0 && g_script[1].StartCalls == 0);
    assert(g_errorLogs == 1 && strstr(g_lastError, "first") != NULL);

    // The status stays the request's own, so a request that failed with
    // OS_EINPROGRESS cannot be taken for one without stop proof.
    __ResetScript();
    __StartScript();
    result = __Success(0);
    result.Status = OS_ETIMEOUT;
    result.HardwareStopped = false;
    __Complete(&result);
    assert(g_runnerStatus == OS_ETIMEOUT && g_sequence.Failure == SDSequenceFailureNoStopProof);
    __ResetScript();
    g_script[0].Verdicts[0] = SDVerdictFail(OS_EINPROGRESS);
    __StartScript();
    __RunScript();
    assert(g_runnerStatus == OS_EINPROGRESS && g_sequence.Failure == SDSequenceFailureCommand);

    // The same while a cancellation is on its way.
    __ResetScript();
    __StartScript();
    assert(SDSequenceCancel(&g_sequence) == OS_EOK);
    result = __Success(0);
    result.Status = OS_ECANCELLED;
    result.HardwareStopped = false;
    __Complete(&result);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ECANCELLED);
    assert(g_sequence.Failure == SDSequenceFailureNoStopProof);
    printf("Runner hardware not stopped passed\n");
}

static void
TestRunnerCancel(void)
{
    SDResult_t result;

    // A request in flight is stopped, and done follows its completion.
    __ResetScript();
    __StartScript();
    assert(SDSequenceCancel(&g_sequence) == OS_EOK);
    assert(g_runnerDoneCount == 0);
    assert(g_eventCount == 2 && g_events[1].Kind == EventStop);
    assert(SDSequenceCancel(&g_sequence) == OS_EOK);
    assert(g_eventCount == 2);
    result = __Success(0);
    result.Status = OS_ECANCELLED;
    __Complete(&result);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ECANCELLED);
    assert(g_script[0].FinishCalls == 0 && g_script[1].StartCalls == 0);
    assert(g_errorLogs == 0);
    assert(SDSequenceCancel(&g_sequence) == OS_ENOENT);

    // A request that finished before the stop took effect still ends the
    // sequence as cancelled.
    __ResetScript();
    __StartScript();
    assert(SDSequenceCancel(&g_sequence) == OS_EOK);
    result = __Success(0);
    __Complete(&result);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ECANCELLED);
    assert(g_script[0].FinishCalls == 0);

    // A pending delay is removed, and done is called at once.
    __ResetScript();
    g_script[0].Start = SDStartDelay(1000);
    __StartScript();
    assert(g_scheduled != NULL);
    assert(SDSequenceCancel(&g_sequence) == OS_EOK);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ECANCELLED);
    assert(g_scheduled == NULL);
    assert(g_eventCount == 2 && g_events[1].Kind == EventCancelWork);
    assert(g_script[1].StartCalls == 0);
    assert(SDSequenceCancel(&g_sequence) == OS_ENOENT);

    // Cancel on a sequence that never ran.
    __ResetScript();
    assert(SDSequenceCancel(&g_sequence) == OS_ENOENT);

    // A delay the host no longer holds: nothing would end the wait, so the
    // sequence ends at once.
    __ResetScript();
    g_script[0].Start = SDStartDelay(1000);
    __StartScript();
    g_cancelWorkStatus = OS_ENOENT;
    assert(SDSequenceCancel(&g_sequence) == OS_EOK);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ECANCELLED);
    assert(g_sequence.State == SDSequenceStateIdle && g_script[1].StartCalls == 0);

    // A request the host no longer holds ends the same way.
    __ResetScript();
    __StartScript();
    g_stopStatus = OS_ENOENT;
    assert(SDSequenceCancel(&g_sequence) == OS_EOK);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ECANCELLED);
    assert(g_pending == NULL && g_script[0].FinishCalls == 0);

    // An error outside the host contract is returned. The delay or the
    // completion that still follows ends the sequence as cancelled.
    __ResetScript();
    g_script[0].Start = SDStartDelay(1000);
    __StartScript();
    g_cancelWorkStatus = OS_EUNKNOWN;
    assert(SDSequenceCancel(&g_sequence) == OS_EUNKNOWN);
    assert(g_runnerDoneCount == 0 && g_scheduled != NULL);
    assert(SDSequenceCancel(&g_sequence) == OS_EOK);
    __RunScheduled();
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ECANCELLED && g_script[1].StartCalls == 0);

    __ResetScript();
    __StartScript();
    g_stopStatus = OS_EUNKNOWN;
    assert(SDSequenceCancel(&g_sequence) == OS_EUNKNOWN);
    assert(g_runnerDoneCount == 0 && g_pending != NULL);
    result = __Success(0);
    __Complete(&result);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_ECANCELLED && g_script[0].FinishCalls == 0);
    printf("Runner cancellation passed\n");
}

static void
TestRunnerArguments(void)
{
    SDStep_t broken[2];

    __ResetScript();
    memcpy(broken, g_scriptSteps, sizeof(broken));
    broken[1].Start = NULL;
    assert(SDSequenceStart(&g_sequence, &g_host, "test", broken, 2, __RunnerDone, &g_runnerContext) == OS_EINVALPARAMS);
    broken[1] = g_scriptSteps[1];
    broken[0].Name = NULL;
    assert(SDSequenceStart(&g_sequence, &g_host, "test", broken, 2, __RunnerDone, &g_runnerContext) == OS_EINVALPARAMS);
    assert(SDSequenceStart(&g_sequence, &g_host, "test", g_scriptSteps, 0, __RunnerDone, &g_runnerContext) == OS_EINVALPARAMS);
    assert(SDSequenceStart(&g_sequence, &g_host, "test", g_scriptSteps, 4, NULL, &g_runnerContext) == OS_EINVALPARAMS);
    assert(g_runnerDoneCount == 0 && g_eventCount == 0);

    // A step that submits without a Finish function fails.
    broken[0] = g_scriptSteps[0];
    broken[0].Finish = NULL;
    assert(SDSequenceStart(&g_sequence, &g_host, "test", broken, 1, __RunnerDone, &g_runnerContext) == OS_EOK);
    assert(g_runnerDoneCount == 1 && g_runnerStatus == OS_EINVALPARAMS);

    // A running sequence cannot start again.
    __ResetScript();
    __StartScript();
    assert(SDSequenceStart(&g_sequence, &g_host, "test", g_scriptSteps, 4, __RunnerDone, &g_runnerContext) == OS_EBUSY);
    __RunScript();
    assert(g_runnerStatus == OS_EOK);
    printf("Runner arguments passed\n");
}

/////////////////////////////////////////////////////////////////////////////
// Card setup tests.

static void
TestSetupVersion2(void)
{
    struct CardModel model;

    __ResetHost();
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectVersion2Start(0x40300000U);
    __ExpectIdentification(false, 25000000U);
    __CheckEvents();

    assert(g_setupResult == SDCardSetupReady && g_setupStatus == OS_EOK);
    assert(g_card.State == SDCardStateReady);
    assert(g_card.Host == &g_host);
    assert(g_card.MediaGeneration == 1);
    assert(g_card.RelativeAddress == CARD_ADDRESS);
    assert(g_card.SectorCount == 67108864ULL);
    assert(g_card.Addressing == SDCardAddressingSectors);
    assert(g_card.Width == SDBusWidth1 && g_card.Timing == SDBusTimingDefault);
    assert(g_card.ClockHz == 25000000U);
    assert(!g_card.WriteProtected);
    assert(strcmp(g_card.SDRegisters.Cid.ProductName, "SU04G") == 0);
    assert(g_card.SDRegisters.Cid.SerialNumber == 0x12345678U);
    assert(g_card.SDRegisters.Csd.Structure == SD_CSD_VERSION_2);
    assert(g_card.SDRegisters.Scr.BusWidths == (SD_SCR_BUS_WIDTH_1 | SD_SCR_BUS_WIDTH_4));
    // One line when setup starts and one with the card, nothing else.
    assert(g_errorLogs == 0 && g_traceLogs == 2);

    // The next setup is a new medium, and a running setup cannot restart.
    __ModelVersion2(&model);
    __StartSetup();
    assert(g_card.MediaGeneration == 2);
    assert(SDCardSetup(&g_card, &g_host, __SetupDone, &g_setupContext) == OS_EBUSY);
    __RunCard(&model);
    assert(g_setupResult == SDCardSetupReady);
    printf("Setup of a version 2 high capacity card passed\n");
}

static void
TestSetupLegacy(void)
{
    struct CardModel model;

    // No answer to CMD8: no HCS in ACMD41, byte addressing and CMD16. The
    // CMD55 after CMD8 reports ILLEGAL_COMMAND, which is no error.
    __ResetHost();
    __ModelLegacy(&model);
    __Setup(&model);
    __ExpectPowerCycle(400000, POWER_ON_BASE_US + 185);
    __ExpectCommand(0, 0, SDResponseNone);
    __ExpectCommand(8, 0x1AA, SDResponseR7);
    __ExpectCommand(55, 0, SDResponseR1);
    __ExpectCommand(41, 0x00300000U, SDResponseR3);
    __ExpectIdentification(true, 25000000U);
    __CheckEvents();

    assert(g_setupResult == SDCardSetupReady);
    assert(g_card.Addressing == SDCardAddressingBytes);
    assert(g_card.SectorCount == 4194304ULL);
    assert(g_card.SDRegisters.Csd.Structure == SD_CSD_VERSION_1);
    assert(g_errorLogs == 0);
    printf("Setup of a legacy byte addressed card passed\n");
}

static void
TestSetupInterfaceCondition(void)
{
    struct CardModel model;

    // A wrong echo fails setup right after CMD8.
    __ResetHost();
    __ModelVersion2(&model);
    model.WrongEcho = true;
    __Setup(&model);
    __ExpectPowerCycle(400000, POWER_ON_BASE_US + 185);
    __ExpectCommand(0, 0, SDResponseNone);
    __ExpectCommand(8, 0x1AA, SDResponseR7);
    __CheckEvents();
    __ExpectSetupFailed(OS_EPROTOCOL, "CMD8");

    // A CRC error is no legacy card.
    __ResetHost();
    __ModelVersion2(&model);
    model.FaultAt = 2;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    __CheckEvents();
    __ExpectSetupFailed(OS_EDEVFAULT, "CMD8");

    // Neither is a timeout of the host's own deadline, or a timeout together
    // with another error.
    __ResetHost();
    __ModelVersion2(&model);
    model.FaultAt = 2;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_DEADLINE;
    __Setup(&model);
    __ExpectSetupFailed(OS_ETIMEOUT, "CMD8");
    __ResetHost();
    __ModelVersion2(&model);
    model.FaultAt = 2;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_TIMEOUT | SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    __ExpectSetupFailed(OS_ETIMEOUT, "CMD8");
    printf("Setup CMD8 outcomes passed\n");
}

static void
TestSetupOperatingCondition(void)
{
    struct CardModel model;
    int              i;

    // Ready after three busy answers: CMD55 before every ACMD41, and a 10 ms
    // delay before every repeat.
    __ResetHost();
    __ModelVersion2(&model);
    model.BusyAnswers = 3;
    __Setup(&model);
    __ExpectVersion2Start(0x40300000U);
    for (i = 0; i < 3; i++) {
        __ExpectDelay(OCR_RETRY_US);
        __ExpectCommand(55, 0, SDResponseR1);
        __ExpectCommand(41, 0x40300000U, SDResponseR3);
    }
    __ExpectIdentification(false, 25000000U);
    __CheckEvents();
    assert(g_setupResult == SDCardSetupReady);

    // A card that never gets ready: one attempt plus 100 repeats, each 10 ms
    // apart, which uses up the one second budget.
    __ResetHost();
    __ModelVersion2(&model);
    model.BusyAnswers = -1;
    __Setup(&model);
    __ExpectVersion2Start(0x40300000U);
    for (i = 0; i < 100; i++) {
        __ExpectDelay(OCR_RETRY_US);
        __ExpectCommand(55, 0, SDResponseR1);
        __ExpectCommand(41, 0x40300000U, SDResponseR3);
    }
    __CheckEvents();
    assert(__CountCommands(41) == 101 && __CountCommands(55) == 101);
    assert(g_nowUs == 36185U + 10000U + 100U * OCR_RETRY_US);
    __ExpectSetupFailed(OS_ETIMEOUT, "ACMD41");

    // Only the voltage bits of the host's window go into the argument.
    __ResetHost();
    g_host.Limits.SupplyVoltages = 0x00FF8080U;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_events[7].Kind == EventCommand && g_events[7].Request.Opcode == 41);
    assert(g_events[7].Request.Argument == 0x40FF8000U);
    assert(g_setupResult == SDCardSetupReady);

    // A host without any SD voltage cannot set up a card.
    __ResetHost();
    g_host.Limits.SupplyVoltages = 0x00000080U;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(__CountCommands(41) == 0);
    __ExpectSetupHostFailed(OS_ENOTSUPPORTED, "ACMD41");

    // A high capacity answer from a card that did not answer CMD8 is wrong.
    __ResetHost();
    __ModelLegacy(&model);
    model.HighCapacity = true;
    model.CcsWithoutHcs = true;
    __Setup(&model);
    assert(__CountCommands(2) == 0);
    __ExpectSetupFailed(OS_EPROTOCOL, "ACMD41");
    printf("Setup ACMD41 outcomes passed\n");
}

static void
TestSetupNoCard(void)
{
    struct CardModel model;

    // An empty slot: no answer to CMD8 and CMD55. Three commands, no error.
    __ResetHost();
    memset(&model, 0, sizeof(model));
    model.Kind = CardEmpty;
    __Setup(&model);
    __ExpectPowerCycle(400000, POWER_ON_BASE_US + 185);
    __ExpectCommand(0, 0, SDResponseNone);
    __ExpectCommand(8, 0x1AA, SDResponseR7);
    __ExpectCommand(55, 0, SDResponseR1);
    __CheckEvents();
    assert(g_setupResult == SDCardSetupNoCard && g_setupStatus == OS_ENOENT);
    assert(g_card.State == SDCardStateNoCard);
    assert(g_errorLogs == 0 && g_traceLogs == 1);

    // A device that answers CMD55 without APP_CMD is no SD card either.
    __ResetHost();
    __ModelLegacy(&model);
    model.NoAppCommand = true;
    __Setup(&model);
    assert(g_eventCount == 7);
    assert(g_setupResult == SDCardSetupNoCard && g_errorLogs == 0);

    // Nor one that answers CMD55 but not ACMD41.
    __ResetHost();
    __ModelLegacy(&model);
    model.SilentOpCond = true;
    __Setup(&model);
    assert(g_eventCount == 8);
    assert(g_setupResult == SDCardSetupNoCard && g_errorLogs == 0);

    // A card that answered CMD8 and then stops answering has failed.
    __ResetHost();
    __ModelVersion2(&model);
    model.FaultAt = 3;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_TIMEOUT;
    __Setup(&model);
    __ExpectSetupFailed(OS_ETIMEOUT, "CMD55");
    __ResetHost();
    __ModelVersion2(&model);
    model.NoAppCommand = true;
    __Setup(&model);
    __ExpectSetupFailed(OS_EPROTOCOL, "CMD55");

    // And so has a card that answered ACMD41 before.
    __ResetHost();
    __ModelLegacy(&model);
    model.BusyAnswers = 1;
    model.FaultAt = 6;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_TIMEOUT;
    __Setup(&model);
    __ExpectSetupFailed(OS_ETIMEOUT, "ACMD41");
    printf("Setup of an empty slot passed\n");
}

static void
TestSetupRelativeAddress(void)
{
    struct CardModel model;
    uint32_t         address = (uint32_t)CARD_ADDRESS << 16;

    // Two zero addresses, then a valid one: CMD3 three times.
    __ResetHost();
    __ModelVersion2(&model);
    model.ZeroAddressAnswers = 2;
    __Setup(&model);
    __ExpectVersion2Start(0x40300000U);
    __ExpectCommand(2, 0, SDResponseR2);
    __ExpectCommand(3, 0, SDResponseR6);
    __ExpectCommand(3, 0, SDResponseR6);
    __ExpectCommand(3, 0, SDResponseR6);
    __ExpectCommand(9, address, SDResponseR2);
    __ExpectCommand(7, address, SDResponseR1b);
    __ExpectCommand(55, address, SDResponseR1);
    __ExpectCommand(51, 0, SDResponseR1);
    __ExpectCommand(13, address, SDResponseR1);
    __Expect(EventCardState);
    __ExpectBus(25000000U, SDBusPowerOn);
    __CheckEvents();
    assert(g_setupResult == SDCardSetupReady && g_card.RelativeAddress == CARD_ADDRESS);

    // Three zero addresses fail setup.
    __ResetHost();
    __ModelVersion2(&model);
    model.ZeroAddressAnswers = 3;
    __Setup(&model);
    assert(__CountCommands(3) == 3 && __CountCommands(9) == 0);
    __ExpectSetupFailed(OS_EPROTOCOL, "CMD3");

    // The ERROR bit of the R6 status fails setup.
    __ResetHost();
    __ModelVersion2(&model);
    model.CardErrorAt = 6;
    model.CardErrorBits = SD_R6_ERROR;
    __Setup(&model);
    assert(__CountCommands(9) == 0);
    __ExpectSetupFailed(OS_EDEVFAULT, "CMD3");
    printf("Setup relative address passed\n");
}

static void
TestSetupCardErrors(void)
{
    struct CardModel model;

    // An error bit in the R1b answer of CMD7 fails setup at CMD7.
    __ResetHost();
    __ModelVersion2(&model);
    model.CardErrorAt = 8;
    model.CardErrorBits = SD_R1_ERROR;
    __Setup(&model);
    assert(g_events[g_eventCount - 1].Request.Opcode == 7);
    __ExpectSetupFailed(OS_EDEVFAULT, "CMD7");

    // A card that is not in the transfer state when CMD13 runs.
    __ResetHost();
    __ModelVersion2(&model);
    model.FinalState = SD_STATE_STANDBY;
    __Setup(&model);
    __ExpectSetupFailed(OS_EPROTOCOL, "CMD13");

    // A CSD version that does not match the addressing from ACMD41.
    __ResetHost();
    __ModelVersion2(&model);
    memcpy(model.Csd, g_csd2GiB, sizeof(g_csd2GiB));
    __Setup(&model);
    __ExpectSetupFailed(OS_EPROTOCOL, "CMD9");

    // An SDUC card (CSD version 3).
    __ResetHost();
    __ModelVersion2(&model);
    __PutBits(model.Csd, 126, 2, 2);
    __Setup(&model);
    __ExpectSetupFailed(OS_ENOTSUPPORTED, "CMD9");

    // An SCR with an unknown structure version.
    __ResetHost();
    __ModelVersion2(&model);
    model.Scr[0] = 0x12;
    __Setup(&model);
    __ExpectSetupFailed(OS_ENOTSUPPORTED, "ACMD51");
    printf("Setup card errors passed\n");
}

// A transport error at every command of a full setup stops it right there.
static void
TestSetupTransportErrors(void)
{
    static const char* names[] = {
        "CMD0", "CMD8", "CMD55 APP_CMD for ACMD41", "ACMD41", "CMD2", "CMD3", "CMD9", "CMD7",
        "CMD55 APP_CMD for ACMD51", "ACMD51", "CMD13"
    };
    struct CardModel   model;
    int                i;

    for (i = 0; i < 11; i++) {
        __ResetHost();
        __ModelVersion2(&model);
        model.FaultAt = i + 1;
        model.FaultStatus = OS_EDEVFAULT;
        model.FaultTransport = SD_TRANSPORT_COMMAND_CRC;
        __Setup(&model);
        assert(g_submitCount == i + 1);
        __ExpectSetupFailed(OS_EDEVFAULT, names[i]);
    }

    // A removed card is reported as no card.
    __ResetHost();
    __ModelVersion2(&model);
    model.FaultAt = 5;
    model.FaultStatus = OS_ENOENT;
    model.FaultTransport = SD_TRANSPORT_CARD_REMOVED;
    __Setup(&model);
    assert(g_setupResult == SDCardSetupNoCard && g_setupStatus == OS_ENOENT);
    printf("Setup transport errors passed\n");
}

static void
TestSetupScrRead(void)
{
    struct CardModel model;

    // The SCR is read only after the ACMD51 completion, with HardwareStopped.
    __ResetHost();
    __ModelVersion2(&model);
    model.FaultAt = 10;
    model.FaultStatus = OS_EOK;
    model.FaultHardwareRunning = true;
    __Setup(&model);
    assert(g_setupResult == SDCardSetupNoStopProof && g_setupStatus == OS_EUNKNOWN);
    assert(g_card.SDRegisters.Scr.BusWidths == 0);
    assert(g_errorLogs == 1 && strstr(g_lastError, "ACMD51") != NULL);

    // A control buffer that is not four-byte aligned.
    __ResetHost();
    g_controlBuffer.Segments[0].Address = CONTROL_ADDRESS + 2;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(__CountCommands(51) == 0);
    __ExpectControlBufferRefused(OS_EINVALPARAMS, "ACMD51", "not 4-byte aligned for CMD51");

    // A host without a control buffer.
    __ResetHost();
    g_host.ControlBuffer = NULL;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectControlBufferRefused(OS_ENOTSUPPORTED, "ACMD51", "the host has none");
    printf("Setup SCR read passed\n");
}

static void
TestSetupBus(void)
{
    struct CardModel model;

    // A BCM2711-like host: 200 kHz minimum and a base clock that gives
    // 396,825 Hz for a 400 kHz request. 74 cycles take 187 microseconds.
    __ResetHost();
    g_host.Limits.MinimumClockHz = 200000U;
    g_baseClockHz = 41666666U;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectVersion2Start(0x40300000U);
    g_expected[2].ClockHz = 400000U;
    g_expected[3].DelayUs = POWER_ON_BASE_US + 187U;
    __ExpectIdentification(false, 25000000U);
    __CheckEvents();
    assert(g_card.ClockHz == 41666666U / 2U);

    // A host whose fastest clock is below 400 kHz sets up at that clock, and
    // stays there.
    __ResetHost();
    g_host.Limits.MaximumClockHz = 250000U;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_events[2].Kind == EventBus && g_events[2].Bus.ClockHz == 250000U);
    assert(g_events[3].DelayUs == POWER_ON_BASE_US + 296U);
    assert(g_events[g_eventCount - 1].Bus.ClockHz == 250000U);
    assert(g_setupResult == SDCardSetupReady);

    // A host with a 20 MHz maximum raises the clock to 20 MHz only.
    __ResetHost();
    g_host.Limits.MaximumClockHz = 20000000U;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_events[g_eventCount - 1].Bus.ClockHz == 20000000U);
    assert(g_card.ClockHz == 20000000U);

    // A host that cannot run at 400 kHz or below cannot set up a card.
    __ResetHost();
    g_host.Limits.MinimumClockHz = 500000U;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_submitCount == 0 && g_eventCount == 2);
    __ExpectSetupHostFailed(OS_ENOTSUPPORTED, "power on");

    // SetBus failures at power off, power on and the final clock raise.
    __ResetHost();
    g_setBusFailAt = 1;
    g_setBusFailStatus = OS_ETIMEOUT;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectSetupHostFailed(OS_ETIMEOUT, "power off");
    __ResetHost();
    g_setBusFailAt = 2;
    g_setBusFailStatus = OS_ETIMEOUT;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_submitCount == 0);
    __ExpectSetupHostFailed(OS_ETIMEOUT, "power on");
    __ResetHost();
    g_setBusFailAt = 3;
    g_setBusFailStatus = OS_ETIMEOUT;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectSetupHostFailed(OS_ETIMEOUT, "data clock");
    printf("Setup bus settings passed\n");
}

// Every step of setup that fails in the host, before a command reaches the
// card, reports SDCardSetupHostFailed with the host's error. A card command
// that fails right after a host step still reports SDCardSetupFailed.
static void
TestSetupHostFailures(void)
{
    static const struct {
        int         SetBusCall;
        const char* StepName;
        int         Submits;
    } setBusSteps[] = {
        { 1, "power off", 0 },
        { 2, "power on", 0 },
        { 3, "data clock", 11 },
    };
    struct CardModel model;
    unsigned int     i;

    // SetBus fails with OS_EDEVFAULT, as on a Raspberry Pi 4 whose firmware
    // cannot switch the card supply.
    for (i = 0; i < sizeof(setBusSteps) / sizeof(setBusSteps[0]); i++) {
        __ResetHost();
        g_setBusFailAt = setBusSteps[i].SetBusCall;
        g_setBusFailStatus = OS_EDEVFAULT;
        __ModelVersion2(&model);
        __Setup(&model);
        assert(g_submitCount == setBusSteps[i].Submits);
        __ExpectSetupHostFailed(OS_EDEVFAULT, setBusSteps[i].StepName);
        assert(g_card.Setup.Sequence.Failure == SDSequenceFailureHost);
    }

    // The host refuses a command: the card never sees it.
    __ResetHost();
    g_submitFailAt = 4;
    g_submitFailStatus = OS_EDEVFAULT;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectSetupHostFailed(OS_EDEVFAULT, "ACMD41");

    // A host that refuses because it knows the slot is empty: no card.
    __ResetHost();
    g_submitFailAt = 1;
    g_submitFailStatus = OS_ENOENT;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_setupResult == SDCardSetupNoCard && g_setupStatus == OS_ENOENT);

    // Reading the write protect switch fails.
    __ResetHost();
    g_cardStateStatus = OS_ETIMEOUT;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectSetupHostFailed(OS_ETIMEOUT, "write protect");

    // A command that fails after the host steps is still the card's.
    __ResetHost();
    __ModelVersion2(&model);
    model.FaultAt = 1;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    __ExpectSetupFailed(OS_EDEVFAULT, "CMD0");
    assert(g_card.Setup.Sequence.Failure == SDSequenceFailureCommand);
    printf("Setup host failures passed\n");
}

static void
TestSetupWriteProtect(void)
{
    struct CardModel model;

    // The switch is set.
    __ResetHost();
    g_cardState = SD_SLOT_SWITCH_CARD_PRESENT | SD_SLOT_SWITCH_WRITE_PROTECTED;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_setupResult == SDCardSetupReady && g_card.WriteProtected);

    // The CSD says the card is protected for now.
    __ResetHost();
    __ModelVersion2(&model);
    __PutBits(model.Csd, 12, 1, 1);
    __Setup(&model);
    assert(g_setupResult == SDCardSetupReady && g_card.WriteProtected);

    // No working card detect: the CSD decides.
    __ResetHost();
    g_cardState = SD_SLOT_SWITCH_CARD_PRESENT | SD_SLOT_SWITCH_WRITE_PROTECTED;
    g_cardStateStatus = OS_ENOTSUPPORTED;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_setupResult == SDCardSetupReady && !g_card.WriteProtected);

    // A host without a switch is not asked.
    __ResetHost();
    g_host.Limits.Flags = SD_HOST_FLAG_REMOVABLE;
    g_cardState = SD_SLOT_SWITCH_CARD_PRESENT | SD_SLOT_SWITCH_WRITE_PROTECTED;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_setupResult == SDCardSetupReady && !g_card.WriteProtected);
    assert(g_events[g_eventCount - 2].Kind == EventCommand);

    // The card is gone by the end of setup.
    __ResetHost();
    g_cardState = 0;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_setupResult == SDCardSetupNoCard && g_setupStatus == OS_ENOENT);
    printf("Setup write protection passed\n");
}

static void
TestSetupCancel(void)
{
    struct CardModel model;
    SDResult_t       result;
    int              guard;

    // Cancel while ACMD41 waits for its next attempt.
    __ResetHost();
    __ModelVersion2(&model);
    model.BusyAnswers = -1;
    memset(&g_card, 0, sizeof(g_card));
    __StartSetup();
    for (guard = 0; guard < 20; guard++) {
        if (g_pending != NULL) {
            result = __Answer(&model, g_pending);
            __Complete(&result);
        } else if (g_scheduled != NULL && __CountCommands(41) < 2) {
            __RunScheduled();
        }
    }
    assert(g_scheduled != NULL && g_setupDoneCount == 0);
    assert(SDCardSetupCancel(&g_card) == OS_EOK);
    assert(g_setupDoneCount == 1 && g_setupResult == SDCardSetupFailed && g_setupStatus == OS_ECANCELLED);
    assert(g_scheduled == NULL && g_card.State == SDCardStateFailed && g_errorLogs == 0);

    // Cancel while CMD2 is with the host.
    __ResetHost();
    __ModelVersion2(&model);
    memset(&g_card, 0, sizeof(g_card));
    __StartSetup();
    while (__CountCommands(2) == 0) {
        if (g_pending != NULL) {
            result = __Answer(&model, g_pending);
            __Complete(&result);
        } else {
            __RunScheduled();
        }
    }
    assert(g_pending != NULL);
    assert(SDCardSetupCancel(&g_card) == OS_EOK);
    assert(g_events[g_eventCount - 1].Kind == EventStop && g_setupDoneCount == 0);
    result = __Success(0);
    result.Status = OS_ECANCELLED;
    __Complete(&result);
    assert(g_setupDoneCount == 1 && g_setupStatus == OS_ECANCELLED);
    assert(SDCardSetupCancel(&g_card) == OS_ENOENT);
    printf("Setup cancellation passed\n");
}


/////////////////////////////////////////////////////////////////////////////
// Four data lines and high speed.

#define ADDRESS_ARG ((uint32_t)CARD_ADDRESS << 16)

// Command numbers of a version 2 setup with four lines and high speed.
#define NUMBER_WIDTH_APP     11
#define NUMBER_BUS_WIDTH     12
#define NUMBER_STATUS_APP    13
#define NUMBER_SD_STATUS     14
#define NUMBER_SWITCH_CHECK  15
#define NUMBER_SWITCH        16
#define NUMBER_SEND_STATUS   17

// A host wired for four lines, with high speed.
static void
__ResetFeatureHost(void)
{
    __ResetHost();
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4;
    g_host.Limits.Timings |= SD_HOST_TIMING_HIGH_SPEED;
}

// A version 2 setup from power on up to ACMD51.
static void
__ExpectUntilScr(void)
{
    __ExpectVersion2Start(0x40300000U);
    __ExpectCommand(2, 0, SDResponseR2);
    __ExpectCommand(3, 0, SDResponseR6);
    __ExpectCommand(9, ADDRESS_ARG, SDResponseR2);
    __ExpectCommand(7, ADDRESS_ARG, SDResponseR1b);
    __ExpectCommand(55, ADDRESS_ARG, SDResponseR1);
    __ExpectCommand(51, 0, SDResponseR1);
}

// The card switches first, then the host, then the SD status is read on
// four lines at the setup clock.
static void
__ExpectWidthSwitch(void)
{
    __ExpectCommand(55, ADDRESS_ARG, SDResponseR1);
    __ExpectCommand(6, 2, SDResponseR1);
    __ExpectBusWith(400000U, SDBusWidth4, SDBusTimingDefault, SDBusPowerOn);
    __ExpectCommand(55, ADDRESS_ARG, SDResponseR1);
    __ExpectCommand(13, 0, SDResponseR1);
}

// Check mode, switch mode, the 8 clock wait and then the host timing, still
// at the setup clock.
static void
__ExpectSpeedSwitch(
    _In_ enum SDBusWidth width)
{
    __ExpectCommand(6, SWITCH_CHECK_ARG, SDResponseR1);
    __ExpectCommand(6, SWITCH_SET_ARG, SDResponseR1);
    __ExpectDelay(SWITCH_WAIT_US);
    __ExpectBusWith(400000U, width, SDBusTimingHighSpeed, SDBusPowerOn);
}

// CMD13, the write protect switch and the data clock.
static void
__ExpectFinal(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing)
{
    __ExpectCommand(13, ADDRESS_ARG, SDResponseR1);
    __Expect(EventCardState);
    __ExpectBusWith(clockHz, width, timing, SDBusPowerOn);
}

static void
__ExpectReady(
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing,
    _In_ uint32_t         clockHz)
{
    if (g_setupResult != SDCardSetupReady) {
        fprintf(stderr, "setup result %d after \"%s\"\n", (int)g_setupResult, g_lastError);
    }
    assert(g_setupResult == SDCardSetupReady && g_setupStatus == OS_EOK);
    assert(g_card.State == SDCardStateReady);
    assert(g_card.Width == width && g_card.Timing == timing && g_card.ClockHz == clockHz);
    assert(g_errorLogs == 0);
}

static void
TestSetupFourLinesHighSpeed(void)
{
    struct CardModel model;

    __ResetFeatureHost();
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectSpeedSwitch(SDBusWidth4);
    __ExpectFinal(50000000U, SDBusWidth4, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 50000000U);
    assert(model.BusWidthArgument == 2 && model.AccessMode == 1);
    // Setup start, card ready, four lines and high-speed timing.
    assert(g_traceLogs == 4);

    // A byte addressed card takes the same path after CMD16.
    __ResetFeatureHost();
    __ModelLegacy(&model);
    __Setup(&model);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 50000000U);
    printf("Setup with four data lines and high speed passed\n");
}

static void
TestSetupWithoutFeatures(void)
{
    struct CardModel model;

    // An SCR without four lines: no ACMD6, high speed on one line.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.Scr[1] = 0x31;
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectSpeedSwitch(SDBusWidth1);
    __ExpectFinal(50000000U, SDBusWidth1, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth1, SDBusTimingHighSpeed, 50000000U);

    // A host wired for one line: the same.
    __ResetFeatureHost();
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectSpeedSwitch(SDBusWidth1);
    __ExpectFinal(50000000U, SDBusWidth1, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth1, SDBusTimingHighSpeed, 50000000U);

    // A host without high speed: four lines, no CMD6, 25 MHz.
    __ResetFeatureHost();
    g_host.Limits.Timings &= ~SD_HOST_TIMING_HIGH_SPEED;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectFinal(25000000U, SDBusWidth4, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);

    // A card that follows version 1.0 or 1.01 (SD_SPEC 0) has no CMD6.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.Scr[0] = 0x00;
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectFinal(25000000U, SDBusWidth4, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);

    // A card that follows version 1.10 (SD_SPEC 1) has CMD6.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.Scr[0] = 0x01;
    __Setup(&model);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 50000000U);

    // A card outside command class 10 (CSD bit 94) has no CMD6.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    __PutBits(model.Csd, 94, 1, 0);
    __Setup(&model);
    assert(__CountCommands(6) == 1);
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);
    printf("Setup without four lines or high speed passed\n");
}

static void
TestSetupSpeedNotOffered(void)
{
    struct CardModel model;

    // Check mode reports the error value: a card without high speed is
    // normal, a TRACE line and default speed.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.Group1Support = 0x8001U;
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectCommand(6, SWITCH_CHECK_ARG, SDResponseR1);
    __ExpectFinal(25000000U, SDBusWidth4, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);
    assert(g_traceLogs == 4 && model.AccessMode == 0);

    // A card that names function 1 without listing it as supported.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.Group1Support = 0x8001U;
    model.EchoSelection = true;
    __Setup(&model);
    assert(__CountCommands(6) == 2);
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);

    // A check mode status the decoder rejects changes nothing either.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.SwitchVersion = 7;
    __Setup(&model);
    assert(__CountCommands(6) == 2);
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);

    // Nor does an error bit in the answer to check mode.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.CardErrorAt = NUMBER_SWITCH_CHECK;
    model.CardErrorBits = SD_R1_ERROR;
    __Setup(&model);
    assert(__CountCommands(6) == 2);
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);

    // Switch mode reports the error value: the card stays at default speed.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.SwitchSelection = 0xF;
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectCommand(6, SWITCH_CHECK_ARG, SDResponseR1);
    __ExpectCommand(6, SWITCH_SET_ARG, SDResponseR1);
    __ExpectFinal(25000000U, SDBusWidth4, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);

    // Switch mode reports another function: the card's timing is unknown.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.SwitchSelection = 0;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EPROTOCOL, "CMD6 SWITCH_FUNC switch");
    printf("Setup when the card offers no high speed passed\n");
}

static void
TestSetupWidthRefused(void)
{
    struct CardModel model;

    // ACMD6 with an error bit: the card did not switch. One line, and high
    // speed goes on.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.CardErrorAt = NUMBER_BUS_WIDTH;
    model.CardErrorBits = SD_R1_ERROR;
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectCommand(55, ADDRESS_ARG, SDResponseR1);
    __ExpectCommand(6, 2, SDResponseR1);
    __ExpectSpeedSwitch(SDBusWidth1);
    __ExpectFinal(50000000U, SDBusWidth1, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth1, SDBusTimingHighSpeed, 50000000U);

    // ACMD6 without an answer, as for an illegal command.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.SilentBusWidth = true;
    __Setup(&model);
    assert(__CountCommands(6) == 3);
    __ExpectReady(SDBusWidth1, SDBusTimingHighSpeed, 50000000U);

    // CMD55 before ACMD6 with an error bit.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.CardErrorAt = NUMBER_WIDTH_APP;
    model.CardErrorBits = SD_R1_ERROR;
    __Setup(&model);
    assert(__CountCommands(6) == 2);
    __ExpectReady(SDBusWidth1, SDBusTimingHighSpeed, 50000000U);

    // After a refused width, a later failure is no width failure.
    __ResetFeatureHost();
    g_host.Limits.Timings &= ~SD_HOST_TIMING_HIGH_SPEED;
    __ModelVersion2(&model);
    model.SilentBusWidth = true;
    model.FinalState = SD_STATE_STANDBY;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EPROTOCOL, "CMD13");
    printf("Setup when the card refuses four lines passed\n");
}

static void
TestSetupFeatureFailures(void)
{
    static const struct {
        int                    Number;
        uint32_t               Transport;
        enum SDCardSetupResult Result;
        const char*            Name;
    } faults[] = {
        { NUMBER_WIDTH_APP,    SD_TRANSPORT_COMMAND_CRC, SDCardSetupBusWidthFailed,  "CMD55 APP_CMD for ACMD6" },
        { NUMBER_BUS_WIDTH,    SD_TRANSPORT_COMMAND_CRC, SDCardSetupBusWidthFailed,  "ACMD6" },
        { NUMBER_STATUS_APP,   SD_TRANSPORT_COMMAND_CRC, SDCardSetupBusWidthFailed,  "CMD55 APP_CMD for ACMD13" },
        { NUMBER_SD_STATUS,    SD_TRANSPORT_DATA_CRC,    SDCardSetupBusWidthFailed,  "ACMD13" },
        { NUMBER_SWITCH_CHECK, SD_TRANSPORT_DATA_CRC,    SDCardSetupTimingFailed, "CMD6 SWITCH_FUNC check" },
        { NUMBER_SWITCH,       SD_TRANSPORT_COMMAND_CRC, SDCardSetupTimingFailed, "CMD6 SWITCH_FUNC switch" },
        { NUMBER_SEND_STATUS,  SD_TRANSPORT_COMMAND_CRC, SDCardSetupTimingFailed, "CMD13" },
    };
    struct CardModel model;
    unsigned int     i;

    // A transport error at each new command, and at CMD13 after high speed.
    for (i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
        __ResetFeatureHost();
        __ModelVersion2(&model);
        model.FaultAt = faults[i].Number;
        model.FaultStatus = OS_EDEVFAULT;
        model.FaultTransport = faults[i].Transport;
        __Setup(&model);
        assert(g_submitCount == faults[i].Number);
        __ExpectSetupResult(faults[i].Result, OS_EDEVFAULT, faults[i].Name);
    }

    // A data timeout in check mode: the card may still be sending.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.FaultAt = NUMBER_SWITCH_CHECK;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_DATA_TIMEOUT;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_ETIMEOUT, "CMD6 SWITCH_FUNC check");

    // No answer to switch mode.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.FaultAt = NUMBER_SWITCH;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_TIMEOUT;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_ETIMEOUT, "CMD6 SWITCH_FUNC switch");

    // A switch mode status the decoder rejects.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.CorruptSwitchMode = true;
    __Setup(&model);
    assert(__CountCommands(6) == 3);
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_ENOTSUPPORTED, "CMD6 SWITCH_FUNC switch");

    // The SD status says one line after the switch, or a reserved width.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.SsrWidth = 0;
    __Setup(&model);
    assert(__CountCommands(6) == 1);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_EPROTOCOL, "ACMD13");
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.SsrWidth = 3;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_EPROTOCOL, "ACMD13");

    // CMD13 fails after four lines without high speed: a width failure.
    __ResetFeatureHost();
    g_host.Limits.Timings &= ~SD_HOST_TIMING_HIGH_SPEED;
    __ModelVersion2(&model);
    model.FinalState = SD_STATE_STANDBY;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_EPROTOCOL, "CMD13");

    // And after a card that offers no high speed.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.Group1Support = 0x8001U;
    model.FinalState = SD_STATE_STANDBY;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_EPROTOCOL, "CMD13");

    // A request without stop proof in the width part needs a host reset,
    // whatever the part.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    model.FaultAt = NUMBER_SD_STATUS;
    model.FaultStatus = OS_EOK;
    model.FaultHardwareRunning = true;
    __Setup(&model);
    assert(g_setupResult == SDCardSetupNoStopProof && g_setupStatus == OS_EUNKNOWN);

    // SetBus fails after the card switched: a host failure.
    __ResetFeatureHost();
    g_setBusFailAt = 3;
    g_setBusFailStatus = OS_ETIMEOUT;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_submitCount == NUMBER_BUS_WIDTH);
    __ExpectSetupHostFailed(OS_ETIMEOUT, "host bus width");
    __ResetFeatureHost();
    g_setBusFailAt = 4;
    g_setBusFailStatus = OS_ETIMEOUT;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_submitCount == NUMBER_SWITCH);
    __ExpectSetupHostFailed(OS_ETIMEOUT, "host timing");
    printf("Setup failures with four lines and high speed passed\n");
}

// A host that answers a request for a running clock with OS_EOK and a
// stopped clock breaks the host contract. Every SetBus call that asks for a
// clock fails its step as a host failure, with a WARNING that names the
// problem, before a later step divides by the clock or a ready card is left
// without one.
static void
TestSetupZeroClock(void)
{
    static const struct {
        bool        Features;
        int         SetBusCall;
        const char* StepName;
    } zeroSteps[] = {
        { false, 3, "data clock" },
        { true,  3, "host bus width" },
        { true,  4, "host timing" },
        { true,  5, "data clock" },
        { false, 2, "power on" },
    };
    struct CardModel model;
    unsigned int     i;

    for (i = 0; i < sizeof(zeroSteps) / sizeof(zeroSteps[0]); i++) {
        if (zeroSteps[i].Features) {
            __ResetFeatureHost();
        } else {
            __ResetHost();
        }
        g_setBusZeroClockAt = zeroSteps[i].SetBusCall;
        __ModelVersion2(&model);
        __Setup(&model);
        assert(g_setBusCount == zeroSteps[i].SetBusCall);
        assert(g_warningLogs == 1);
        __ExpectSetupHostFailed(OS_EDEVFAULT, zeroSteps[i].StepName);
        assert(g_card.Setup.Sequence.Failure == SDSequenceFailureHost);
    }

    // Power off asks for a stopped clock, so zero is the right answer there.
    __ResetHost();
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_events[0].Kind == EventBus && g_events[0].Bus.ClockHz == 0);
    assert(g_setupResult == SDCardSetupReady && g_warningLogs == 0);
    printf("Setup with a stopped host clock passed\n");
}

static void
TestSetupFeatureLimits(void)
{
    SDCardSetupOptions_t options;
    struct CardModel     model;

    // Width limited to one line: no ACMD6, high speed on one line.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    memset(&options, 0, sizeof(options));
    options.WidthLimit = SDCardWidthLimitOneLine;
    __SetupWithOptions(&model, &options);
    __ExpectUntilScr();
    __ExpectSpeedSwitch(SDBusWidth1);
    __ExpectFinal(50000000U, SDBusWidth1, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth1, SDBusTimingHighSpeed, 50000000U);

    // High speed blocked: four lines, no CMD6, 25 MHz at default timing.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    memset(&options, 0, sizeof(options));
    options.BlockedTimings = SD_HOST_TIMING_HIGH_SPEED;
    __SetupWithOptions(&model, &options);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectFinal(25000000U, SDBusWidth4, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingDefault, 25000000U);

    // The default timing cannot be blocked, and its bit blocks nothing else:
    // high speed still runs.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    memset(&options, 0, sizeof(options));
    options.BlockedTimings = SD_HOST_TIMING_DEFAULT;
    __SetupWithOptions(&model, &options);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectSpeedSwitch(SDBusWidth4);
    __ExpectFinal(50000000U, SDBusWidth4, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 50000000U);

    // A host that lists MMC HS200 and HS400 with enhanced strobe too changes
    // nothing for an SD card. SD setup has neither, so high speed runs as
    // before.
    __ResetFeatureHost();
    g_host.Limits.Timings |= SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_MMC_HS400_ES;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectSpeedSwitch(SDBusWidth4);
    __ExpectFinal(50000000U, SDBusWidth4, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 50000000U);

    // A data clock limit below 50 MHz caps high speed. The fake host makes
    // 25 MHz of a 30 MHz request.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    memset(&options, 0, sizeof(options));
    options.DataClockLimitHz = 30000000U;
    __SetupWithOptions(&model, &options);
    __ExpectUntilScr();
    __ExpectWidthSwitch();
    __ExpectSpeedSwitch(SDBusWidth4);
    __ExpectFinal(30000000U, SDBusWidth4, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 25000000U);

    // A limit above 50 MHz changes nothing, and the host maximum caps the
    // rate: QEMU's sdhci-pci has a 52 MHz base clock.
    __ResetFeatureHost();
    g_host.Limits.MaximumClockHz = 52000000U;
    g_baseClockHz = 52000000U;
    __ModelVersion2(&model);
    memset(&options, 0, sizeof(options));
    options.DataClockLimitHz = 80000000U;
    __SetupWithOptions(&model, &options);
    assert(g_events[g_eventCount - 1].Bus.ClockHz == 50000000U);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 26000000U);
    __ResetFeatureHost();
    g_host.Limits.MaximumClockHz = 40000000U;
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_events[g_eventCount - 1].Bus.ClockHz == 40000000U);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 33333333U);
    printf("Setup limits for four lines and high speed passed\n");
}

// Every SetBus call of a setup names the signaling voltage (checked in
// __FakeSetBus): 3.3 V on a host that lists it, also when it lists 1.8 V as
// well, and 1.8 V on a host that lists only 1.8 V, as a slot whose I/O
// supply is fixed at 1.8 V does. Power off counts too.
static void
TestSetupSignal(void)
{
    struct CardModel model;
    int              busCount = 0;
    int              i;

    __ResetFeatureHost();
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 50000000U);
    assert(g_card.Signal == SDBusSignal330);

    __ResetFeatureHost();
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_180;
    g_expectedSignal = SDBusSignal180;
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 50000000U);
    assert(g_card.Signal == SDBusSignal180);
    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventBus) {
            assert(g_events[i].Bus.Signal == SDBusSignal180);
            busCount++;
        }
    }
    // Power off, power on, four lines, high speed and the data clock.
    assert(busCount == 5);
    assert(g_events[0].Kind == EventBus && g_events[0].Bus.Power == SDBusPowerOff);
    printf("Setup signaling voltage passed\n");
}


/////////////////////////////////////////////////////////////////////////////
// SD UHS-I.

// ACMD41 argument with HCS and S18R.
#define OP_COND_S18R      0x41300000U
#define UHS_BASE_CLOCK_HZ 208000000U
// Group 1 support of a card with every UHS-I timing: SDR12 (0), SDR25 (1),
// SDR50 (2), SDR104 (3) and DDR50 (4), and bit 15.
#define UHS_SUPPORT_ALL   0x801FU
// CMD6 arguments for function f of group 1, every other group kept.
#define UHS_CHECK_ARG(f)  (0x00FFFFF0U | (f))
#define UHS_SWITCH_ARG(f) (0x80FFFFF0U | (f))
// Command numbers of a setup that switches to 1.8 V.
#define UHS_NUMBER_CMD11  5
#define UHS_NUMBER_CMD2   6
#define UHS_NUMBER_ACMD6  13
#define UHS_NUMBER_CHECK  16
#define UHS_NUMBER_SWITCH 17
#define UHS_NUMBER_CMD13  18

// A host with both voltages and every UHS-I timing. It tunes at SDR104 and
// SDR50. The base clock gives 400 kHz and 208 MHz exactly.
static void
__ResetUhsHost(void)
{
    __ResetFeatureHost();
    g_host.Limits.MaximumClockHz = UHS_BASE_CLOCK_HZ;
    g_baseClockHz = UHS_BASE_CLOCK_HZ;
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180;
    g_host.Limits.Timings |= SD_HOST_TIMINGS_SD_UHS;
    g_host.Limits.TuningTimings = SD_HOST_TIMING_SD_SDR104 | SD_HOST_TIMING_SD_SDR50;
}

// A host like the Raspberry Pi 4: SDR50 and DDR50 without SDR104, and
// tuning at SDR50 only.
static void
__ResetPiHost(void)
{
    __ResetUhsHost();
    g_host.Limits.Timings &= ~SD_HOST_TIMING_SD_SDR104;
    g_host.Limits.TuningTimings = SD_HOST_TIMING_SD_SDR50;
}

static void
__ModelUhs(
    _Out_ struct CardModel* model,
    _In_  uint16_t          support)
{
    __ModelVersion2(model);
    model->Uhs = true;
    model->Group1Support = support;
}

// Power on to ACMD41 with S18R, the switch to 1.8 V, and then up to ACMD51
// at 1.8 V.
static void
__ExpectUntilScrAt180(void)
{
    g_expectBusSignal = SDBusSignal330;
    __ExpectVersion2Start(OP_COND_S18R);
    __ExpectCommand(11, 0, SDResponseR1);
    __ExpectDelay(1000);
    __Expect(EventDataLines);
    g_expectBusSignal = SDBusSignal180;
    __ExpectBusWith(0, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    __ExpectDelay(10000);
    __ExpectBusWith(400000U, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    __ExpectDelay(1000);
    __Expect(EventDataLines);
    __ExpectCommand(2, 0, SDResponseR2);
    __ExpectCommand(3, 0, SDResponseR6);
    __ExpectCommand(9, ADDRESS_ARG, SDResponseR2);
    __ExpectCommand(7, ADDRESS_ARG, SDResponseR1b);
    __ExpectCommand(55, ADDRESS_ARG, SDResponseR1);
    __ExpectCommand(51, 0, SDResponseR1);
}

// Check mode asks for function asked, switch mode selects function chosen,
// the 8 clock wait, and the host follows at the setup clock on four lines.
static void
__ExpectUhsSwitch(
    _In_ uint32_t         asked,
    _In_ uint32_t         chosen,
    _In_ enum SDBusTiming timing)
{
    __ExpectCommand(6, UHS_CHECK_ARG(asked), SDResponseR1);
    __ExpectCommand(6, UHS_SWITCH_ARG(chosen), SDResponseR1);
    __ExpectDelay(SWITCH_WAIT_US);
    __ExpectBusWith(400000U, SDBusWidth4, timing, SDBusPowerOn);
}

static uint32_t
__OpCondArgument(void)
{
    int i;

    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventCommand && g_events[i].Request.Opcode == 41) {
            return g_events[i].Request.Argument;
        }
    }
    assert(!"no ACMD41");
    return 0;
}

static void
__ExpectReadyAt180(
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing,
    _In_ uint32_t         clockHz)
{
    __ExpectReady(width, timing, clockHz);
    assert(g_card.Signal == SDBusSignal180);
}

static void
TestUhsConstants(void)
{
    assert(SDBusTimingSdSdr12 == 4 && SDBusTimingSdSdr25 == 5 && SDBusTimingSdSdr50 == 6);
    assert(SDBusTimingSdDdr50 == 7 && SDBusTimingSdSdr104 == 8);
    assert(SD_HOST_TIMING_SD_SDR12 == 0x10U && SD_HOST_TIMING_SD_SDR104 == 0x100U);
    assert(SD_HOST_TIMINGS_SD_UHS == 0x1F0U);
    assert(SD_DATA_LINE_DAT0 == 0x1U && SD_DATA_LINE_DAT3 == 0x8U);
    assert(SD_CMD_VOLTAGE_SWITCH == 11 && SD_CMD_SEND_TUNING_BLOCK == 19 && SD_TUNING_BLOCK_SIZE == 64);
    assert(SD_OCR_S18R == 0x01000000U && SD_OCR_S18A == 0x01000000U);
    assert(SDOpCondArgument(HOST_VOLTAGES, true, true) == OP_COND_S18R);
    assert(SDOpCondArgument(HOST_VOLTAGES, false, false) == HOST_VOLTAGES);
    assert(SD_SWITCH_ACCESS_SDR12 == 0 && SD_SWITCH_ACCESS_SDR25 == 1 && SD_SWITCH_ACCESS_SDR50 == 2);
    assert(SD_SWITCH_ACCESS_SDR104 == 3 && SD_SWITCH_ACCESS_DDR50 == 4);
    assert(SD_CARD_UHS_SDR12_CLOCK_HZ == 25000000U && SD_CARD_UHS_SDR25_CLOCK_HZ == 50000000U);
    assert(SD_CARD_UHS_SDR50_CLOCK_HZ == 100000000U && SD_CARD_UHS_DDR50_CLOCK_HZ == 50000000U);
    assert(SD_CARD_UHS_SDR104_CLOCK_HZ == 208000000U);
    assert(strcmp(SDCardTimingText(SDBusTimingSdSdr12), "UHS SDR12") == 0);
    assert(strcmp(SDCardTimingText(SDBusTimingSdSdr25), "UHS SDR25") == 0);
    assert(strcmp(SDCardTimingText(SDBusTimingSdSdr50), "UHS SDR50") == 0);
    assert(strcmp(SDCardTimingText(SDBusTimingSdDdr50), "UHS DDR50") == 0);
    assert(strcmp(SDCardTimingText(SDBusTimingSdSdr104), "UHS SDR104") == 0);
    printf("SD UHS-I constants passed\n");
}

// The full order of a setup that ends at SDR104, at DDR50 and at SDR50.
static void
TestUhsOrder(void)
{
    struct CardModel model;

    // SDR104: switch to 1.8 V, four lines, CMD6 for function 3, the clock at
    // 208 MHz and CMD19 last.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    __ExpectUntilScrAt180();
    __ExpectWidthSwitch();
    __ExpectUhsSwitch(3, 3, SDBusTimingSdSdr104);
    __ExpectFinal(208000000U, SDBusWidth4, SDBusTimingSdSdr104);
    __ExpectCommand(19, 0, SDResponseR1);
    __CheckEvents();
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr104, 208000000U);
    assert(model.AccessMode == 3 && model.TuningRequests == 1);
    assert(g_warningLogs == 0);
    assert(g_card.Tuning == SDCardTuningTuned);

    // DDR50 on a card without SDR104: check mode asks for SDR104, the
    // support bits lead to DDR50, which this host does not tune at.
    __ResetUhsHost();
    __ModelUhs(&model, 0x8017U);
    __Setup(&model);
    __ExpectUntilScrAt180();
    __ExpectWidthSwitch();
    __ExpectUhsSwitch(3, 4, SDBusTimingSdDdr50);
    __ExpectFinal(50000000U, SDBusWidth4, SDBusTimingSdDdr50);
    __CheckEvents();
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdDdr50, 41600000U);
    assert(model.AccessMode == 4 && model.TuningRequests == 0);

    // SDR50 on the Raspberry Pi 4 host with a card without DDR50 and
    // SDR104: check mode asks for DDR50, SDR50 follows and is tuned.
    __ResetPiHost();
    __ModelUhs(&model, 0x8007U);
    __Setup(&model);
    __ExpectUntilScrAt180();
    __ExpectWidthSwitch();
    __ExpectUhsSwitch(4, 2, SDBusTimingSdSdr50);
    __ExpectFinal(100000000U, SDBusWidth4, SDBusTimingSdSdr50);
    __ExpectCommand(19, 0, SDResponseR1);
    __CheckEvents();
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr50, 69333333U);
    assert(model.AccessMode == 2 && model.TuningRequests == 1);
    assert(g_card.Tuning == SDCardTuningTuned);
    printf("SD UHS-I setup order passed\n");
}

// S18R needs both voltages, a CMD8 answer, four lines and one of SDR50,
// DDR50 and SDR104. Each condition alone keeps the card at 3.3 V.
static void
TestUhsNotAsked(void)
{
    SDCardSetupOptions_t options;
    struct CardModel     model;

    // A host that lists 3.3 V alone.
    __ResetUhsHost();
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_330;
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    assert(__OpCondArgument() == 0x40300000U && __CountCommands(11) == 0);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 41600000U);
    assert(g_card.Signal == SDBusSignal330);

    // A version 1 card, which does not answer CMD8.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.Kind = CardLegacy;
    model.HighCapacity = false;
    memcpy(model.Csd, g_csd2GiB, sizeof(g_csd2GiB));
    __Setup(&model);
    assert(__OpCondArgument() == 0x00300000U && __CountCommands(11) == 0);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 41600000U);

    // A slot wired for one line.
    __ResetUhsHost();
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1;
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    assert(__OpCondArgument() == 0x40300000U && __CountCommands(11) == 0);
    __ExpectReady(SDBusWidth1, SDBusTimingHighSpeed, 41600000U);

    // Options that limit the width to one line.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    memset(&options, 0, sizeof(options));
    options.WidthLimit = SDCardWidthLimitOneLine;
    __SetupWithOptions(&model, &options);
    assert(__OpCondArgument() == 0x40300000U && __CountCommands(11) == 0);
    __ExpectReady(SDBusWidth1, SDBusTimingHighSpeed, 41600000U);

    // A host that lists SDR12 and SDR25 alone: no reason to switch.
    __ResetUhsHost();
    g_host.Limits.Timings &= ~(SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_DDR50 | SD_HOST_TIMING_SD_SDR104);
    g_host.Limits.TuningTimings = 0;
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    assert(__OpCondArgument() == 0x40300000U && __CountCommands(11) == 0);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 41600000U);

    // Options that block SDR50, DDR50 and SDR104. Each one alone that is
    // left open is enough to ask.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    memset(&options, 0, sizeof(options));
    options.BlockedTimings = SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_DDR50 | SD_HOST_TIMING_SD_SDR104;
    __SetupWithOptions(&model, &options);
    assert(__OpCondArgument() == 0x40300000U && __CountCommands(11) == 0);
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 41600000U);
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    options.BlockedTimings = SD_HOST_TIMING_SD_DDR50 | SD_HOST_TIMING_SD_SDR104;
    __SetupWithOptions(&model, &options);
    assert(__OpCondArgument() == OP_COND_S18R);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr50, 69333333U);
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    options.BlockedTimings = SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_SDR104;
    __SetupWithOptions(&model, &options);
    assert(__OpCondArgument() == OP_COND_S18R);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdDdr50, 41600000U);
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    options.BlockedTimings = SD_HOST_TIMING_SD_SDR50 | SD_HOST_TIMING_SD_DDR50;
    __SetupWithOptions(&model, &options);
    assert(__OpCondArgument() == OP_COND_S18R);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr104, 208000000U);

    // A card that does not set S18A stays at 3.3 V after S18R: no CMD11,
    // and high speed as before.
    __ResetUhsHost();
    __ModelVersion2(&model);
    __Setup(&model);
    __ExpectUntilScr();
    // ACMD41 is the eighth event, after the power cycle and CMD0, CMD8 and
    // CMD55. It asked for 1.8 V.
    assert(g_expected[7].Opcode == 41);
    g_expected[7].Argument = OP_COND_S18R;
    __ExpectWidthSwitch();
    __ExpectSpeedSwitch(SDBusWidth4);
    __ExpectFinal(50000000U, SDBusWidth4, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady(SDBusWidth4, SDBusTimingHighSpeed, 41600000U);
    assert(g_card.Signal == SDBusSignal330);

    // S18A without CCS still starts the switch, as in Linux.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.Kind = CardVersion2;
    model.HighCapacity = false;
    memcpy(model.Csd, g_csd2GiB, sizeof(g_csd2GiB));
    __Setup(&model);
    assert(__CountCommands(11) == 1);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr104, 208000000U);
    assert(g_card.Addressing == SDCardAddressingBytes);
    printf("SD UHS-I conditions for S18R passed\n");
}

// Every failure from CMD11 on that is the card's doing gives
// SDCardSetupSignalFailed. A failed SetBus or GetDataLines call is a host
// failure.
static void
TestUhsSignalFailures(void)
{
    struct CardModel model;

    // CMD11 with a CRC error, and CMD11 with an error bit.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.FaultAt = UHS_NUMBER_CMD11;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupSignalFailed, OS_EDEVFAULT, "CMD11 VOLTAGE_SWITCH");
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.CardErrorAt = UHS_NUMBER_CMD11;
    model.CardErrorBits = SD_R1_ERROR;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupSignalFailed, OS_EDEVFAULT, "CMD11 VOLTAGE_SWITCH");
    assert(__CountCommands(2) == 0);

    // DAT0 stays high after CMD11: the host never switches.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.LinesHighAfterSwitch = true;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupSignalFailed, OS_EPROTOCOL, "DAT0 low after CMD11");
    assert(g_setBusCount == 2 && g_warningLogs == 1);
    assert(g_card.Setup.Sequence.Failure == SDSequenceFailureCommand);

    // DAT0 stays low at 1.8 V.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.LinesLowAt180 = true;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupSignalFailed, OS_EPROTOCOL, "DAT0 high at 1.8 V");
    assert(g_setBusCount == 4 && g_warningLogs == 1 && __CountCommands(2) == 0);
    assert(g_card.Signal == SDBusSignal180);

    // A failure at 1.8 V before the four-line part, at CMD2.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.FaultAt = UHS_NUMBER_CMD2;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupSignalFailed, OS_EDEVFAULT, "CMD2");

    // SetBus fails at the switch and at the clock after it: host failures.
    __ResetUhsHost();
    g_setBusFailAt = 3;
    g_setBusFailStatus = OS_ETIMEOUT;
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    __ExpectSetupHostFailed(OS_ETIMEOUT, "host switch to 1.8 V");
    __ResetUhsHost();
    g_setBusFailAt = 4;
    g_setBusFailStatus = OS_ETIMEOUT;
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    __ExpectSetupHostFailed(OS_ETIMEOUT, "clock at 1.8 V");

    // GetDataLines fails, or the host has none: host failures. The card
    // layer names the cause in its own ERROR line before the runner's.
    __ResetUhsHost();
    g_dataLinesStatus = OS_EDEVFAULT;
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    assert(g_errorLogs == 2 && strstr(g_firstError, "reading the data lines failed") != NULL);
    g_errorLogs = 1;
    __ExpectSetupHostFailed(OS_EDEVFAULT, "DAT0 low after CMD11");
    __ResetUhsHost();
    g_host.Operations = &g_operationsWithoutLines;
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    assert(g_errorLogs == 2 && strstr(g_firstError, "cannot read the data lines") != NULL);
    g_errorLogs = 1;
    __ExpectSetupHostFailed(OS_ENOTSUPPORTED, "DAT0 low after CMD11");
    printf("SD UHS-I switch failures passed\n");
}

// The timing choice: fastest first, with blocked timings and cards that lack
// some of them, down to SDR12, which is switched with CMD6 like the others.
static void
TestUhsChoice(void)
{
    SDCardSetupOptions_t options;
    struct CardModel     model;

    // SDR104 blocked: DDR50.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    memset(&options, 0, sizeof(options));
    options.BlockedTimings = SD_HOST_TIMING_SD_SDR104;
    __SetupWithOptions(&model, &options);
    assert(__CountCommands(6) == 3 && g_events[g_eventCount - 1].Bus.ClockHz == 50000000U);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdDdr50, 41600000U);
    assert(model.AccessMode == 4 && model.TuningRequests == 0);

    // A card with SDR25 alone above SDR12: check mode asks for SDR104, the
    // card gets SDR25 at 50 MHz.
    __ResetUhsHost();
    __ModelUhs(&model, 0x8003U);
    __Setup(&model);
    __ExpectUntilScrAt180();
    __ExpectWidthSwitch();
    __ExpectUhsSwitch(3, 1, SDBusTimingSdSdr25);
    __ExpectFinal(50000000U, SDBusWidth4, SDBusTimingSdSdr25);
    __CheckEvents();
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr25, 41600000U);

    // SDR25 blocked as well: SDR12 is the last choice, still with a CMD6
    // switch, for function 0, at 25 MHz.
    __ResetUhsHost();
    __ModelUhs(&model, 0x8003U);
    memset(&options, 0, sizeof(options));
    options.BlockedTimings = SD_HOST_TIMING_SD_SDR25;
    __SetupWithOptions(&model, &options);
    __ExpectUntilScrAt180();
    __ExpectWidthSwitch();
    __ExpectUhsSwitch(3, 0, SDBusTimingSdSdr12);
    __ExpectFinal(25000000U, SDBusWidth4, SDBusTimingSdSdr12);
    __CheckEvents();
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr12, 23111111U);
    assert(model.AccessMode == 0);

    // SDR12 blocked too, with SDR104 left open so 1.8 V is still asked for:
    // check mode finds nothing the card supports, and the card stays at
    // default timing at 1.8 V without a switch. Opcode 6 counts ACMD6 and
    // check mode.
    __ResetUhsHost();
    __ModelUhs(&model, 0x8003U);
    options.BlockedTimings = SD_HOST_TIMING_SD_SDR25 | SD_HOST_TIMING_SD_SDR12 | SD_HOST_TIMING_SD_DDR50 |
                             SD_HOST_TIMING_SD_SDR50;
    __SetupWithOptions(&model, &options);
    assert(__CountCommands(11) == 1 && __CountCommands(6) == 2);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingDefault, 23111111U);

    // Check mode answers that the card would not select SDR104, although it
    // lists it: the next timing it lists follows, DDR50.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.CheckSelection = 0xF;
    __Setup(&model);
    assert(model.AccessMode == 4);
    assert(__CountCommands(6) == 3);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdDdr50, 41600000U);

    // A card that refuses ACMD6 at 1.8 V stays at default timing on one
    // line, at 25 MHz, without CMD6.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.CardErrorAt = UHS_NUMBER_ACMD6;
    model.CardErrorBits = SD_R1_ERROR;
    __Setup(&model);
    assert(__CountCommands(6) == 1);
    assert(g_events[g_eventCount - 1].Bus.ClockHz == 25000000U);
    __ExpectReadyAt180(SDBusWidth1, SDBusTimingDefault, 23111111U);

    // Then a CMD13 that fails counts against the switch to 1.8 V.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.CardErrorAt = UHS_NUMBER_ACMD6;
    model.CardErrorBits = SD_R1_ERROR;
    model.FinalState = SD_STATE_STANDBY;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupSignalFailed, OS_EPROTOCOL, "CMD13");

    // A data clock limit of the options caps SDR104.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    memset(&options, 0, sizeof(options));
    options.DataClockLimitHz = 100000000U;
    __SetupWithOptions(&model, &options);
    assert(g_events[g_eventCount - 2].Kind == EventBus && g_events[g_eventCount - 2].Bus.ClockHz == 100000000U);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr104, 69333333U);
    printf("SD UHS-I timing choice passed\n");
}

// Tuning runs only at the timings the host lists in TuningTimings, and its
// failure fails the timing, except at DDR50.
static void
TestUhsTuning(void)
{
    struct CardModel model;

    // A host that does not tune at SDR50 sends no CMD19 there.
    __ResetPiHost();
    g_host.Limits.TuningTimings = 0;
    __ModelUhs(&model, 0x8007U);
    __Setup(&model);
    assert(__CountCommands(19) == 0);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdSdr50, 69333333U);
    assert(g_card.Tuning == SDCardTuningNone);

    // A host that tunes at DDR50 sends CMD19 there.
    __ResetUhsHost();
    g_host.Limits.TuningTimings |= SD_HOST_TIMING_SD_DDR50;
    __ModelUhs(&model, 0x8017U);
    __Setup(&model);
    assert(__CountCommands(19) == 1);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdDdr50, 41600000U);
    assert(g_card.Tuning == SDCardTuningTuned);

    // Failed tuning at SDR104 and at SDR50 fails that timing.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.TuningStatus = OS_EDEVFAULT;
    __Setup(&model);
    g_expectedFailedTiming = SDBusTimingSdSdr104;
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EDEVFAULT, "CMD19 SEND_TUNING_BLOCK");
    __ResetPiHost();
    __ModelUhs(&model, 0x8007U);
    model.TuningStatus = OS_ETIMEOUT;
    __Setup(&model);
    g_expectedFailedTiming = SDBusTimingSdSdr50;
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_ETIMEOUT, "CMD19 SEND_TUNING_BLOCK");

    // Failed tuning at DDR50 is a WARNING, and the card is ready.
    __ResetUhsHost();
    g_host.Limits.TuningTimings |= SD_HOST_TIMING_SD_DDR50;
    __ModelUhs(&model, 0x8017U);
    model.TuningStatus = OS_EDEVFAULT;
    __Setup(&model);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingSdDdr50, 41600000U);
    assert(g_warningLogs == 1 && model.TuningRequests == 1);
    // The host samples at its untuned point, so the card has no tuning
    // result, and a request to tune again does not apply to it.
    assert(g_card.Tuning == SDCardTuningNone);
    assert(!SDCardWantRetune(&g_card));
    printf("SD UHS-I tuning passed\n");
}

// The tuning state that setup leaves, and the rule that every SetBus call
// drops the tuning result, also one that fails.
static void
TestTuningState(void)
{
    struct CardModel model;

    // A card at high speed has no tuning result.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    __Setup(&model);
    assert(g_setupResult == SDCardSetupReady && g_card.Tuning == SDCardTuningNone);

    // A tuned card asked to tune again, then a SetBus call drops the result.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    __Setup(&model);
    assert(g_card.Tuning == SDCardTuningTuned);
    assert(SDCardWantRetune(&g_card) && g_card.Tuning == SDCardTuningWanted);
    assert(!SDCardWantRetune(&g_card) && g_card.Tuning == SDCardTuningWanted);
    assert(SDSetupSetBus(&g_card, 208000000U, SDBusWidth4, SDBusTimingSdSdr104, SDBusPowerOn) == OS_EOK);
    assert(g_card.Tuning == SDCardTuningNone);

    g_card.Tuning = SDCardTuningTuned;
    g_setBusFailAt = g_setBusCount + 1;
    g_setBusFailStatus = OS_ETIMEOUT;
    assert(SDSetupSetBus(&g_card, 208000000U, SDBusWidth4, SDBusTimingSdSdr104, SDBusPowerOn) == OS_ETIMEOUT);
    assert(g_card.Tuning == SDCardTuningNone);
    g_setBusFailAt = 0;

    // A failed tuning at SDR104 fails setup without a tuning result.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.TuningStatus = OS_EDEVFAULT;
    __Setup(&model);
    assert(g_setupResult == SDCardSetupTimingFailed && g_card.Tuning == SDCardTuningNone);
    printf("SD tuning state after setup passed\n");
}

// A failure in the timing part at 1.8 V names the timing that was asked
// for, or the one chosen after check mode.
static void
TestUhsTimingFailures(void)
{
    struct CardModel model;

    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.FaultAt = UHS_NUMBER_CHECK;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_DATA_CRC;
    __Setup(&model);
    g_expectedFailedTiming = SDBusTimingSdSdr104;
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EDEVFAULT, "CMD6 SWITCH_FUNC check");

    __ResetUhsHost();
    __ModelUhs(&model, 0x8017U);
    model.FaultAt = UHS_NUMBER_SWITCH;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_DATA_CRC;
    __Setup(&model);
    g_expectedFailedTiming = SDBusTimingSdDdr50;
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EDEVFAULT, "CMD6 SWITCH_FUNC switch");

    // Switch mode reports another function than DDR50.
    __ResetUhsHost();
    __ModelUhs(&model, 0x8017U);
    model.SwitchSelection = 2;
    __Setup(&model);
    g_expectedFailedTiming = SDBusTimingSdDdr50;
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EPROTOCOL, "CMD6 SWITCH_FUNC switch");

    // Switch mode reports the error value: default timing at 1.8 V.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.SwitchSelection = 0xF;
    __Setup(&model);
    __ExpectReadyAt180(SDBusWidth4, SDBusTimingDefault, 23111111U);
    assert(g_warningLogs == 1);

    // CMD13 fails at SDR104.
    __ResetUhsHost();
    __ModelUhs(&model, UHS_SUPPORT_ALL);
    model.FinalState = SD_STATE_STANDBY;
    __Setup(&model);
    g_expectedFailedTiming = SDBusTimingSdSdr104;
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EPROTOCOL, "CMD13");

    // A card with SDR12 alone switches to it with CMD6, so a failing CMD13
    // then counts against SDR12.
    __ResetUhsHost();
    __ModelUhs(&model, 0x8001U);
    model.FinalState = SD_STATE_STANDBY;
    __Setup(&model);
    assert(__CountCommands(6) == 3 && model.AccessMode == 0);
    g_expectedFailedTiming = SDBusTimingSdSdr12;
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EPROTOCOL, "CMD13");
    printf("SD UHS-I timing failures passed\n");
}

static void
TestSetupFeatureCancel(void)
{
    struct CardModel model;
    SDResult_t       result;

    // A setup cancelled in the width part is no width failure.
    __ResetFeatureHost();
    __ModelVersion2(&model);
    memset(&g_card, 0, sizeof(g_card));
    __StartSetup();
    while (__CountCommands(13) == 0) {
        if (g_pending != NULL) {
            result = __Answer(&model, g_pending);
            __Complete(&result);
        } else {
            __RunScheduled();
        }
    }
    assert(g_pending != NULL && g_pending->Opcode == 13);
    assert(SDCardSetupCancel(&g_card) == OS_EOK);
    result = __Success(0);
    result.Status = OS_ECANCELLED;
    __Complete(&result);
    assert(g_setupDoneCount == 1 && g_setupResult == SDCardSetupFailed && g_setupStatus == OS_ECANCELLED);
    printf("Setup cancellation in the width part passed\n");
}

int
main(void)
{
    TestCid();
    TestCsdVersion1();
    TestCsdVersion2();
    TestScr();
    TestSsr();
    TestSwitchStatus();
    TestRunnerNext();
    TestRunnerGoTo();
    TestRunnerStartKinds();
    TestRunnerFailures();
    TestRunnerHardwareRunning();
    TestRunnerCancel();
    TestRunnerArguments();
    TestSetupVersion2();
    TestSetupLegacy();
    TestSetupInterfaceCondition();
    TestSetupOperatingCondition();
    TestSetupNoCard();
    TestSetupRelativeAddress();
    TestSetupCardErrors();
    TestSetupTransportErrors();
    TestSetupScrRead();
    TestSetupBus();
    TestSetupHostFailures();
    TestSetupWriteProtect();
    TestSetupCancel();
    TestSetupFourLinesHighSpeed();
    TestSetupWithoutFeatures();
    TestSetupSpeedNotOffered();
    TestSetupWidthRefused();
    TestSetupFeatureFailures();
    TestSetupZeroClock();
    TestSetupFeatureLimits();
    TestSetupSignal();
    TestSetupFeatureCancel();
    TestUhsConstants();
    TestUhsOrder();
    TestUhsNotAsked();
    TestUhsSignalFailures();
    TestUhsChoice();
    TestUhsTuning();
    TestTuningState();
    TestUhsTimingFailures();
    printf("SD card tests passed\n");
    return 0;
}
