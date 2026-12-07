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
 * Host test for the MMC and eMMC setup. The real
 * modules/storage/sd/sequence.c, sd_registers.c, setup.c, sd_setup.c,
 * mmc_registers.c and mmc_setup.c run against a scripted fake host, built the
 * same way as in sd_card_test.c:
 *
 * - Submit records the request and returns. The test answers it later and
 *   calls Complete from outside Submit, as the host contract requires.
 * - Schedule and CancelWork use a fake clock that moves only when the test
 *   runs the scheduled work item.
 * - SetBus and GetCardState record their arguments.
 * - DMABufferData and DMABufferSegments work on plain memory.
 *
 * Setup tests answer requests with a small model of an eMMC device: its OCR,
 * CID, CSD and a 512-byte EXT_CSD that CMD6 changes. Every test checks the
 * exact list of bus settings, delays and commands (with their arguments,
 * response formats, error masks, timeouts and data descriptions), not only
 * the final outcome.
 *
 * Expected values are written out as numbers here instead of being taken
 * from the production headers, so a changed constant fails a test.
 */

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ddk/dma.h>
#include <ddk/utils.h>
#include "sd/mmc_setup.h"

#define MAX_EVENTS 1024

// The values the setup must use, written out independently.
// SD_R1_ERROR_MASK without bit 3, with SWITCH_ERROR (bit 7).
#define R1_MASK            0xFD390080U
#define COMMAND_TIMEOUT_US 20000U
#define BUSY_TIMEOUT_US    500000U
#define EXT_CSD_TIMEOUT_US 1000000U
#define OCR_RETRY_US       10000U
#define CONTROL_ADDRESS    0x2000ULL
// The address the host gives the device, in bits 31:16 of the argument.
#define ADDRESS_ARGUMENT   0x00010000U
#define HOST_VOLTAGES      0x00300000U
// CMD1 argument: the host voltages and the sector access mode (bit 30).
#define OP_COND_ARGUMENT   0x40300000U
// GENERIC_CMD6_TIME of the default device: 25 units of 10 ms.
#define SWITCH_US          250000U
// Longest time of the whole tuning at HS200: 40 tuning blocks of 50 ms.
#define TUNING_TIMEOUT_US  2000000U
// DEVICE_TYPE bit of HS400 at 1.8 V and STROBE_SUPPORT of a device with
// enhanced strobe.
#define CARD_TYPE_HS400    0x40U
#define STROBE_SUPPORTED   0x01U

// EXT_CSD byte indices, written out independently.
#define EXT_CACHE_CTRL     33
#define EXT_PART_CONFIG    179
#define EXT_BUS_WIDTH      183
#define EXT_STROBE_SUPPORT 184
#define EXT_HS_TIMING      185
#define EXT_REV            192
#define EXT_STRUCTURE      194
#define EXT_CARD_TYPE      196
#define EXT_PART_TIME      199
#define EXT_SEC_COUNT      212
#define EXT_GENERIC_TIME   248

/////////////////////////////////////////////////////////////////////////////
// Logging.

static int  g_errorLogs;
static int  g_warningLogs;
static char g_lastError[256];
// The first ERROR line since the counters were cleared.
static char g_firstError[256];
// The last line below WARNING.
static char g_lastNotice[256];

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
    } else {
        // NOTICE lines share the TRACE level, so this is the last line of
        // either kind. The ready line is the last one a setup writes.
        memcpy(g_lastNotice, text, sizeof(text));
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
    EventCardState
};

struct Event {
    enum EventKind  Kind;
    SDBusSettings_t Bus;
    uint32_t        DelayUs;
    SDRequest_t     Request;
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
static int          g_setBusCount;
static int          g_setBusFailAt;
static oserr_t      g_setBusFailStatus;
// SetBus call that succeeds but reports a stopped clock, against the host
// contract. Zero for none.
static int          g_setBusZeroClockAt;
static uint32_t     g_cardState;
// Signaling voltage every SetBus call must name. __ResetHost sets 3.3 V.
static enum SDBusSignal g_expectedSignal;
// The host's sampling point is tuned: set when a tuning request succeeds,
// cleared by every SetBus call, as host.h describes. A device at HS200 must
// end setup with it set, which proves that no SetBus call followed tuning.
static bool         g_hostTuned;
// Timing of the last SetBus call that succeeded. A tuning request is valid
// only while it is in the host's TuningTimings (host.h).
static enum SDBusTiming g_busTiming;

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
        // A tuning request has no buffer (host.h).
        assert(request->Data.Segments == NULL && request->Data.SegmentCount == 0 && request->Data.Length == 0);
        assert(request->BlockCount == 1 && request->BlockSize != 0);
        assert((host->Limits.TuningTimings & SDBusTimingBit(g_busTiming)) != 0);
    } else if (request->Direction != SDDataNone) {
        assert(request->Data.SegmentCount == 1);
        assert(request->Data.Length == (uint64_t)request->BlockSize * request->BlockCount);
        assert(request->Data.Segments[0].Length == request->Data.Length);
    }

    event = __Record(EventCommand);
    event->Request = *request;
    if (request->Data.Segments != NULL) {
        event->SegmentAddress = request->Data.Segments[0].Address;
        event->SegmentLength = request->Data.Segments[0].Length;
    }
    g_pending = request;
    return OS_EOK;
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
    // for an MMC device, and the signaling voltage.
    assert(settings->Device == SDBusDeviceMmc);
    if (settings->Signal != g_expectedSignal) {
        fprintf(stderr, "SetBus with signaling voltage %u, expected %u\n", settings->Signal, g_expectedSignal);
    }
    assert(settings->Signal == g_expectedSignal);
    // HS400 with enhanced strobe always comes with eight lines at 1.8 V
    // (host.h).
    if (settings->Timing == SDBusTimingMmcHs400Es) {
        assert(settings->Width == SDBusWidth8 && settings->Signal == SDBusSignal180);
    }
    event = __Record(EventBus);
    event->Bus = *settings;
    g_setBusCount++;
    g_hostTuned = false;
    if (g_setBusCount == g_setBusFailAt) {
        return g_setBusFailStatus;
    }
    // A timing the host does not list is refused before any change.
    if ((SDBusTimingBit(settings->Timing) & host->Limits.Timings) == 0) {
        return OS_ENOTSUPPORTED;
    }
    g_busTiming = settings->Timing;
    if (settings->ClockHz == 0 || g_setBusCount == g_setBusZeroClockAt) {
        *clockHzOut = 0;
        return OS_EOK;
    }
    if (settings->ClockHz < host->Limits.MinimumClockHz || settings->ClockHz > host->Limits.MaximumClockHz) {
        return OS_ENOTSUPPORTED;
    }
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
    return OS_EOK;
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
    *stateOut = g_cardState;
    return OS_EOK;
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
    g_scheduled = NULL;
    return OS_EOK;
}

static const SDHostOperations_t g_operations = {
    .Submit = __FakeSubmit,
    .SetBus = __FakeSetBus,
    .Stop = __FakeStop,
    .Reset = __FakeReset,
    .GetCardState = __FakeGetCardState,
    .Schedule = __FakeSchedule,
    .CancelWork = __FakeCancelWork
};

// A host with a 52 MHz base clock, wired for eight data lines, with high
// speed and a 3.2 to 3.4 V supply. 400 kHz, 26 MHz and 52 MHz are exact
// dividers of the base clock. It has no write protect switch.
static void
__ResetHost(void)
{
    memset(&g_host, 0, sizeof(g_host));
    memset(&g_controlBuffer, 0, sizeof(g_controlBuffer));
    g_host.Operations = &g_operations;
    g_host.Limits.MaximumClockHz = 52000000U;
    g_host.Limits.MinimumClockHz = 50000U;
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4 | SD_HOST_BUS_WIDTH_8;
    g_host.Limits.Timings = SD_HOST_TIMING_DEFAULT | SD_HOST_TIMING_HIGH_SPEED;
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_330;
    g_host.Limits.SupplyVoltages = HOST_VOLTAGES;
    g_host.Limits.MaximumBlockSize = 512;
    g_host.Limits.MaximumBlockCount = 65535;
    g_host.Limits.Flags = 0;
    g_host.ControlBuffer = &g_controlBuffer;
    g_expectedSignal = SDBusSignal330;
    g_controlBuffer.Segments[0].Address = CONTROL_ADDRESS;
    g_controlBuffer.Segments[0].Length = sizeof(g_controlBuffer.Memory);
    g_controlBuffer.SegmentCount = 1;

    g_eventCount = 0;
    g_pending = NULL;
    g_scheduled = NULL;
    g_nowUs = 0;
    g_baseClockHz = 52000000U;
    g_setBusCount = 0;
    g_setBusFailAt = 0;
    g_setBusZeroClockAt = 0;
    g_hostTuned = false;
    g_cardState = SD_SLOT_SWITCH_CARD_PRESENT;
    g_errorLogs = 0;
    g_warningLogs = 0;
    g_lastError[0] = '\0';
    g_lastNotice[0] = '\0';
}

static void
__Complete(
    _In_ const SDResult_t* result)
{
    SDRequest_t* request = g_pending;

    assert(request != NULL);
    g_pending = NULL;
    if (request->Direction == SDDataTuning && result->Status == OS_EOK) {
        g_hostTuned = true;
    }
    request->Result = *result;
    request->Complete(request);
}

// A host for HS200: a 200 MHz base clock, eight lines, every timing up to
// HS200, and a slot whose I/O supply is fixed at 1.8 V, so it lists 1.8 V
// alone. 400 kHz and 200 MHz are exact dividers of the base clock. A request
// for 52 MHz gets 50 MHz (divider 4).
static void
__ResetHs200Host(void)
{
    __ResetHost();
    g_host.Limits.MaximumClockHz = 200000000U;
    g_host.Limits.Timings |= SD_HOST_TIMING_MMC_HS200;
    g_host.Limits.TuningTimings = SD_HOST_TIMING_MMC_HS200;
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_180;
    g_expectedSignal = SDBusSignal180;
    g_baseClockHz = 200000000U;
}

// A host for HS400 with enhanced strobe: the HS200 host that lists the
// timing as well.
static void
__ResetHs400EsHost(void)
{
    __ResetHs200Host();
    g_host.Limits.Timings |= SD_HOST_TIMING_MMC_HS400_ES;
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
    // R1b busy timeout, or the data timeout of a read.
    uint32_t            DataTimeoutUs;
    uint32_t            DelayUs;
    uint32_t            ClockHz;
    enum SDBusPower     Power;
    enum SDBusWidth     Width;
    enum SDBusTiming    Timing;
    // Tuning block size of a tuning request.
    uint32_t            BlockSize;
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
__ExpectBus(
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
    if (opcode == 7) {
        expect->DataTimeoutUs = BUSY_TIMEOUT_US;
    } else if (opcode == 8) {
        expect->DataTimeoutUs = EXT_CSD_TIMEOUT_US;
    }
}

// CMD6 SWITCH in write byte mode with the normal command set, R1b.
static void
__ExpectSwitch(
    _In_ uint8_t  index,
    _In_ uint8_t  value,
    _In_ uint32_t timeoutUs)
{
    struct Expect* expect = __Expect(EventCommand);

    expect->Opcode = 6;
    expect->Argument = 0x03000000U | ((uint32_t)index << 16) | ((uint32_t)value << 8) | 0x1U;
    expect->Type = SDResponseR1b;
    expect->DataTimeoutUs = timeoutUs;
}

static void
__ExpectStatus(void)
{
    __ExpectCommand(13, ADDRESS_ARGUMENT, SDResponseR1);
}

// The bus setup and CMD0. The SD setup that ran before has power cycled
// the device, so there is no power off and no wait: one SetBus with power
// on, 400 kHz, one data line and default timing, then CMD0 at once.
static void
__ExpectBusSetup(void)
{
    g_expectedCount = 0;
    __ExpectBus(400000, SDBusWidth1, SDBusTimingDefault, SDBusPowerOn);
    __ExpectCommand(0, 0, SDResponseNone);
}

// Everything from CMD1 to the first EXT_CSD read for a device that is ready
// at once.
static void
__ExpectIdentification(
    _In_ bool blockLength)
{
    __ExpectCommand(1, OP_COND_ARGUMENT, SDResponseR3);
    __ExpectCommand(2, 0, SDResponseR2);
    __ExpectCommand(3, ADDRESS_ARGUMENT, SDResponseR1);
    __ExpectCommand(9, ADDRESS_ARGUMENT, SDResponseR2);
    __ExpectCommand(7, ADDRESS_ARGUMENT, SDResponseR1b);
    if (blockLength) {
        __ExpectCommand(16, 512, SDResponseR1);
    }
    __ExpectCommand(8, 0, SDResponseR1);
}

// The switch to wider lines: CMD6 of BUS_WIDTH, CMD13, SetBus, CMD8 again.
static void
__ExpectWidth(
    _In_ enum SDBusWidth width)
{
    __ExpectSwitch(EXT_BUS_WIDTH, width == SDBusWidth8 ? 2 : 1, SWITCH_US);
    __ExpectStatus();
    __ExpectBus(400000, width, SDBusTimingDefault, SDBusPowerOn);
    __ExpectCommand(8, 0, SDResponseR1);
}

// The switch to high speed: CMD6 of HS_TIMING, CMD13, SetBus.
static void
__ExpectHighSpeed(
    _In_ enum SDBusWidth width)
{
    __ExpectSwitch(EXT_HS_TIMING, 1, SWITCH_US);
    __ExpectStatus();
    __ExpectBus(400000, width, SDBusTimingHighSpeed, SDBusPowerOn);
}

// The switch to HS200: CMD6 of HS_TIMING with value 2 and driver strength
// 0, the host at HS200 timing and the high speed clock, then CMD13.
static void
__ExpectHs200(
    _In_ uint32_t        highSpeedClockHz,
    _In_ enum SDBusWidth width)
{
    __ExpectSwitch(EXT_HS_TIMING, 0x02, SWITCH_US);
    __ExpectBus(highSpeedClockHz, width, SDBusTimingMmcHs200, SDBusPowerOn);
    __ExpectStatus();
}

// The tuning request: CMD21, R1, one block of the tuning block size, no
// buffer, no stop, 2 s for the whole tuning.
static void
__ExpectTuning(
    _In_ uint32_t blockSize)
{
    struct Expect* expect = __Expect(EventCommand);

    expect->Opcode = 21;
    expect->Argument = 0;
    expect->Type = SDResponseR1;
    expect->DataTimeoutUs = TUNING_TIMEOUT_US;
    expect->BlockSize = blockSize;
}

// The final CMD13 and the data clock.
static void
__ExpectFinish(
    _In_ uint32_t         clockHz,
    _In_ enum SDBusWidth  width,
    _In_ enum SDBusTiming timing)
{
    __ExpectStatus();
    __ExpectBus(clockHz, width, timing, SDBusPowerOn);
}

static void
__CheckCommandDetails(
    _In_ const struct Event*  event,
    _In_ const struct Expect* expect)
{
    const SDRequest_t* request = &event->Request;
    bool               r1 = request->ResponseType == SDResponseR1 || request->ResponseType == SDResponseR1b;

    assert(request->CardErrorMask == (r1 ? R1_MASK : 0U));
    assert(request->CommandTimeoutUs == COMMAND_TIMEOUT_US);
    assert(request->StopPolicy == SDStopNone);
    if (request->Direction == SDDataTuning || request->Opcode == 21) {
        // Only CMD21 tunes, and it is always a tuning request.
        assert(request->Opcode == 21 && request->Direction == SDDataTuning);
        if (request->BlockSize != expect->BlockSize) {
            fprintf(stderr, "CMD21: block size %u, expected %u\n", request->BlockSize, expect->BlockSize);
        }
        assert(request->BlockSize == expect->BlockSize && request->BlockCount == 1);
        assert(request->Data.Segments == NULL && request->Data.SegmentCount == 0 && request->Data.Length == 0);
        assert(event->SegmentAddress == 0 && event->SegmentLength == 0);
        assert(request->DataTimeoutUs == expect->DataTimeoutUs);
        return;
    }
    if (request->Direction != SDDataNone) {
        // Only CMD8 SEND_EXT_CSD moves data: 512 bytes into the control
        // buffer.
        assert(request->Opcode == 8);
        assert(request->Direction == SDDataRead);
        assert(request->BlockSize == 512 && request->BlockCount == 1);
        assert(request->Data.Length == 512);
        assert(event->SegmentAddress == CONTROL_ADDRESS && event->SegmentLength == 512);
        assert(request->DataTimeoutUs == expect->DataTimeoutUs);
        return;
    }
    assert(request->Opcode != 8);
    if (request->DataTimeoutUs != expect->DataTimeoutUs) {
        fprintf(stderr, "CMD%u: data timeout %u, expected %u\n", request->Opcode, request->DataTimeoutUs,
                expect->DataTimeoutUs);
    }
    assert(request->DataTimeoutUs == expect->DataTimeoutUs);
    assert(request->BlockSize == 0 && request->BlockCount == 0);
    assert(request->Data.Segments == NULL && request->Data.Length == 0);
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
                __CheckCommandDetails(event, expect);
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

// CID: MID 0x15, CBX 1 (BGA), OID 0x01, PNM "8GTF4R", PRV 0x10, PSN
// 0xA1B2C3D4, month 6, year field 3.
static void
__BuildCid(
    _Out_ uint32_t words[4])
{
    const char*  name = "8GTF4R";
    unsigned int i;

    memset(words, 0, 4 * sizeof(uint32_t));
    __PutBits(words, 120, 8, 0x15);
    __PutBits(words, 112, 2, 1);
    __PutBits(words, 104, 8, 0x01);
    for (i = 0; i < 6; i++) {
        __PutBits(words, 96 - 8 * i, 8, (uint8_t)name[i]);
    }
    __PutBits(words, 48, 8, 0x10);
    __PutBits(words, 16, 32, 0xA1B2C3D4U);
    __PutBits(words, 12, 4, 6);
    __PutBits(words, 8, 4, 3);
}

// CSD: structure 3, SPEC_VERS 4, TAAC 0x27 (1.5 times 10 ms), NSAC 1,
// TRAN_SPEED 0x32, CCC 0x8F5, READ_BL_LEN 9, C_SIZE 4095, C_SIZE_MULT 7,
// R2W_FACTOR 2. As a byte addressed device that is 4096 * 512 blocks of
// 512 bytes, 1 GiB or 2,097,152 sectors.
static void
__BuildCsd(
    _Out_ uint32_t words[4])
{
    memset(words, 0, 4 * sizeof(uint32_t));
    __PutBits(words, 126, 2, 3);
    __PutBits(words, 122, 4, 4);
    __PutBits(words, 112, 8, 0x27);
    __PutBits(words, 104, 8, 0x01);
    __PutBits(words, 96, 8, 0x32);
    __PutBits(words, 84, 12, 0x8F5);
    __PutBits(words, 80, 4, 9);
    __PutBits(words, 62, 12, 4095);
    __PutBits(words, 47, 3, 7);
    __PutBits(words, 26, 3, 2);
}

// EXT_CSD of an eMMC 5.1 device: revision 8, structure 2, high speed at 26
// and 52 MHz, 15,269,888 sectors, GENERIC_CMD6_TIME 25 (250 ms),
// PARTITION_SWITCH_TIME 10 (100 ms), and some read only fields that the
// comparison after the width switch looks at.
static void
__BuildExtCsd(
    _Out_ uint8_t data[512])
{
    memset(data, 0, 512);
    data[EXT_REV] = 8;
    data[EXT_STRUCTURE] = 2;
    data[EXT_CARD_TYPE] = 0x57;
    data[EXT_PART_TIME] = 10;
    data[EXT_SEC_COUNT + 0] = 0x00;
    data[EXT_SEC_COUNT + 1] = 0x00;
    data[EXT_SEC_COUNT + 2] = 0xE9;
    data[EXT_SEC_COUNT + 3] = 0x00;
    data[EXT_GENERIC_TIME] = 25;
    data[160] = 0x07;
    data[224] = 0x01;
    data[229] = 0x11;
    data[232] = 0x02;
    data[249] = 0x00;
    data[250] = 0x04;
}

/////////////////////////////////////////////////////////////////////////////
// Device model.

struct DeviceModel {
    // An empty slot answers nothing but CMD0.
    bool     Present;
    // CMD1 answers with READY clear this many times first. -1 is forever.
    int      BusyAnswers;
    // Access mode bits 30:29 of the OCR once ready.
    uint32_t AccessMode;
    uint32_t Cid[4];
    uint32_t Csd[4];
    uint8_t  ExtCsd[512];
    // EXT_CSD byte whose CMD6 the device refuses with SWITCH_ERROR, or -1.
    int      RefuseIndex;
    // After a CMD6 of this EXT_CSD byte the device stays in the programming
    // state, or -1.
    int      ProgramAfterIndex;
    // EXT_CSD byte that reads back changed once the bus is wider than one
    // line, or -1.
    int      CorruptWideByte;

    // Fault injection by 1-based command number.
    int      FaultAt;
    oserr_t  FaultStatus;
    uint32_t FaultTransport;
    int      CardErrorAt;
    uint32_t CardErrorBits;

    // State while running.
    int      CommandNumber;
    uint32_t State;
    bool     SwitchErrorPending;
    bool     ProgramPending;
};

static void
__ModelDevice(
    _Out_ struct DeviceModel* model)
{
    memset(model, 0, sizeof(*model));
    model->Present = true;
    model->AccessMode = 2U << 29;
    __BuildCid(model->Cid);
    __BuildCsd(model->Csd);
    __BuildExtCsd(model->ExtCsd);
    model->RefuseIndex = -1;
    model->ProgramAfterIndex = -1;
    model->CorruptWideByte = -1;
}

static uint32_t
__Status(
    _In_ const struct DeviceModel* model)
{
    return (model->State << 9) | MMC_R1_READY_FOR_DATA;
}

// CMD8: the EXT_CSD into the control buffer.
static SDResult_t
__AnswerExtCsd(
    _InOut_ struct DeviceModel* model,
    _In_    const SDRequest_t*  request)
{
    uint64_t   offset = request->Data.Segments[0].Address - CONTROL_ADDRESS;
    SDResult_t result;

    assert(request->Direction == SDDataRead);
    assert(offset + 512 <= sizeof(g_controlBuffer.Memory));
    memcpy(&g_controlBuffer.Memory[offset], model->ExtCsd, 512);
    if (model->CorruptWideByte >= 0 && model->ExtCsd[EXT_BUS_WIDTH] != 0) {
        g_controlBuffer.Memory[offset + (uint64_t)model->CorruptWideByte] ^= 0x5A;
    }
    result = __Success(__Status(model));
    result.ConfirmedBytes = 512;
    return result;
}

// The order of the HS400 selection in JESD84-B51: eight lines at dual data
// rate (BUS_WIDTH 6) need high speed timing first, and HS400 timing
// (HS_TIMING 3) needs eight lines at dual data rate. The model refuses a
// switch that breaks this order with SWITCH_ERROR, so a setup that sends the
// switches in another order fails.
static bool
__SwitchOutOfOrder(
    _In_ const struct DeviceModel* model,
    _In_ uint32_t                  index,
    _In_ uint32_t                  value)
{
    if (index == EXT_BUS_WIDTH && (value & 0x0FU) == 6) {
        return (model->ExtCsd[EXT_HS_TIMING] & 0x0FU) != 1;
    }
    if (index == EXT_HS_TIMING && (value & 0x0FU) == 3) {
        return (model->ExtCsd[EXT_BUS_WIDTH] & 0x0FU) != 6;
    }
    return false;
}

// CMD6: write one EXT_CSD byte, or refuse with SWITCH_ERROR in the next
// status.
static SDResult_t
__AnswerSwitch(
    _InOut_ struct DeviceModel* model,
    _In_    const SDRequest_t*  request)
{
    uint32_t index = (request->Argument >> 16) & 0xFFU;
    uint32_t value = (request->Argument >> 8) & 0xFFU;

    assert((request->Argument >> 24) == 0x3U);
    assert((request->Argument & 0x7U) == 0x1U);
    assert(index == EXT_CACHE_CTRL || index == EXT_PART_CONFIG || index == EXT_BUS_WIDTH ||
           index == EXT_HS_TIMING);
    if ((int)index == model->RefuseIndex || __SwitchOutOfOrder(model, index, value)) {
        model->SwitchErrorPending = true;
    } else {
        model->ExtCsd[index] = (uint8_t)value;
    }
    if ((int)index == model->ProgramAfterIndex) {
        model->ProgramPending = true;
    }
    return __Success(__Status(model));
}

static SDResult_t
__AnswerByOpcode(
    _InOut_ struct DeviceModel* model,
    _In_    const SDRequest_t*  request)
{
    SDResult_t result;
    uint32_t   status;

    switch (request->Opcode) {
        case 0:
            model->State = 0;
            return __Success(0);
        case 1:
            assert(model->State == 0 || model->State == 1);
            if (model->BusyAnswers != 0) {
                if (model->BusyAnswers > 0) {
                    model->BusyAnswers--;
                }
                return __Success(0x00FF8080U);
            }
            model->State = 1;
            return __Success(0x80FF8080U | model->AccessMode);
        case 2:
            result = __Success(0);
            memcpy(result.Response, model->Cid, sizeof(model->Cid));
            model->State = 2;
            return result;
        case 3:
            assert(request->Argument == ADDRESS_ARGUMENT);
            result = __Success(model->State << 9);
            model->State = 3;
            return result;
        case 9:
            assert(request->Argument == ADDRESS_ARGUMENT);
            result = __Success(0);
            memcpy(result.Response, model->Csd, sizeof(model->Csd));
            return result;
        case 7:
            result = __Success(model->State << 9);
            model->State = 4;
            return result;
        case 16:
            assert(request->Argument == 512);
            return __Success(__Status(model));
        case 8:
            return __AnswerExtCsd(model, request);
        case 6:
            return __AnswerSwitch(model, request);
        case 21:
            // CMD21 is only valid in the transfer state at HS200, which the
            // device runs at once HS_TIMING holds 2.
            // The host delivers no response for a tuning request (host.h).
            assert(request->Direction == SDDataTuning);
            assert(model->State == 4 && (model->ExtCsd[EXT_HS_TIMING] & 0x0FU) == 2);
            return __Success(0);
        case 13:
            assert(request->Argument == ADDRESS_ARGUMENT);
            status = __Status(model);
            if (model->SwitchErrorPending) {
                status |= MMC_R1_SWITCH_ERROR;
                model->SwitchErrorPending = false;
            }
            if (model->ProgramPending) {
                status = 7U << 9;
                model->ProgramPending = false;
            }
            return __Success(status);
        default:
            fprintf(stderr, "unexpected CMD%u\n", request->Opcode);
            assert(!"unexpected command");
            return __Success(0);
    }
}

static SDResult_t
__Answer(
    _InOut_ struct DeviceModel* model,
    _In_    const SDRequest_t*  request)
{
    SDResult_t result = { 0 };

    model->CommandNumber++;
    if (model->CommandNumber == model->FaultAt) {
        result.Status = model->FaultStatus;
        result.TransportErrors = model->FaultTransport;
        result.HardwareStopped = true;
        return result;
    }
    if (!model->Present) {
        if (request->ResponseType == SDResponseNone) {
            return __Success(0);
        }
        result.Status = OS_ETIMEOUT;
        result.TransportErrors = SD_TRANSPORT_COMMAND_TIMEOUT;
        result.HardwareStopped = true;
        return result;
    }
    result = __AnswerByOpcode(model, request);
    if (model->CommandNumber == model->CardErrorAt) {
        result.Response[0] |= model->CardErrorBits;
    }
    if (request->ResponseType == SDResponseR1 || request->ResponseType == SDResponseR1b) {
        result.CardErrors = result.Response[0] & request->CardErrorMask;
    }
    return result;
}

static void
__RunDevice(
    _InOut_ struct DeviceModel* model)
{
    int guard;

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
        return;
    }
    assert(!"the sequence did not end");
}

/////////////////////////////////////////////////////////////////////////////
// Setup helpers.

// Setup options with every value zero: the normal setup.
static const SDCardSetupOptions_t g_noOptions = { 0 };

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
__StartSetup(
    _In_ const SDCardSetupOptions_t* options)
{
    g_setupDoneCount = 0;
    g_setupResult = (enum SDCardSetupResult)-1;
    g_setupStatus = OS_EUNKNOWN;
    // MMC setup follows an SD setup that found no SD card (mmc_setup.h).
    g_card.State = SDCardStateNoCard;
    g_card.Kind = SDCardKindSd;
    assert(MMCSetupWithOptions(&g_card, &g_host, options, __SetupDone, &g_setupContext) == OS_EOK);
}

static void
__SetupWithOptions(
    _InOut_ struct DeviceModel*         model,
    _In_    const SDCardSetupOptions_t* options)
{
    memset(&g_card, 0, sizeof(g_card));
    __StartSetup(options);
    __RunDevice(model);
    assert(g_setupDoneCount == 1);
    assert(g_pending == NULL && g_scheduled == NULL);
}

static void
__Setup(
    _InOut_ struct DeviceModel* model)
{
    __SetupWithOptions(model, &g_noOptions);
}

static void
__ExpectReady(void)
{
    if (g_setupResult != SDCardSetupReady) {
        fprintf(stderr, "setup result %d (%u), last error \"%s\"\n", (int)g_setupResult, g_setupStatus, g_lastError);
    }
    assert(g_setupResult == SDCardSetupReady && g_setupStatus == OS_EOK);
    assert(g_card.State == SDCardStateReady);
    assert(g_card.Kind == SDCardKindMmc);
    assert(g_errorLogs == 0);
}

// A failed setup with one ERROR line that names the failed step. After
// SDCardSetupTimingFailed, the failed timing must be failedTiming.
static void
__ExpectFailure(
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status,
    _In_ const char*            stepName,
    _In_ enum SDBusTiming       failedTiming)
{
    if (g_setupResult != result || g_setupStatus != status) {
        fprintf(stderr, "setup result %d (%u), expected %d (%u), after \"%s\"\n", (int)g_setupResult,
                g_setupStatus, (int)result, status, g_lastError);
    }
    assert(g_setupResult == result);
    assert(g_setupStatus == status);
    assert(g_card.State == SDCardStateFailed);
    assert(g_errorLogs == 1);
    if (result == SDCardSetupTimingFailed) {
        assert(SDCardSetupFailedTiming(&g_card) == failedTiming);
    }
    if (strstr(g_lastError, stepName) == NULL) {
        fprintf(stderr, "error log \"%s\" does not name \"%s\"\n", g_lastError, stepName);
    }
    assert(strstr(g_lastError, stepName) != NULL);
}

// A failed setup on a host without HS200, where the only timing an MMC
// setup switches to is high speed.
static void
__ExpectSetupResult(
    _In_ enum SDCardSetupResult result,
    _In_ oserr_t                status,
    _In_ const char*            stepName)
{
    __ExpectFailure(result, status, stepName, SDBusTimingHighSpeed);
}

// The full event list of a sector addressed device on the default host:
// eight lines, high speed at 52 MHz.
static void
__ExpectFullSetup(void)
{
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHighSpeed(SDBusWidth8);
    __ExpectFinish(52000000, SDBusWidth8, SDBusTimingHighSpeed);
}

/////////////////////////////////////////////////////////////////////////////
// Register tests.

static void
TestRegisters(void)
{
    uint32_t    words[4];
    uint8_t     extCsd[512];
    uint8_t     other[512];
    MMCCid_t    cid;
    MMCCsd_t    csd;
    MMCExtCsd_t decoded;

    __BuildCid(words);
    assert(MMCCidDecode(words, &cid) == OS_EOK);
    assert(cid.ManufacturerId == 0x15 && cid.Cbx == 1 && cid.OemId == 0x01);
    assert(strcmp(cid.ProductName, "8GTF4R") == 0);
    assert(cid.ProductRevision == 0x10 && cid.SerialNumber == 0xA1B2C3D4U);
    assert(cid.ManufactureMonth == 6 && cid.ManufactureYear == 2000);
    // From EXT_CSD revision 5 on, the years before 2010 move on by 16.
    MMCCidYearForRevision(&cid, 4);
    assert(cid.ManufactureYear == 2000);
    MMCCidYearForRevision(&cid, 5);
    assert(cid.ManufactureYear == 2016);
    MMCCidYearForRevision(&cid, 8);
    assert(cid.ManufactureYear == 2016);
    assert(MMCCidDecode(NULL, &cid) == OS_EINVALPARAMS);

    __BuildCsd(words);
    assert(MMCCsdDecode(words, &csd) == OS_EOK);
    assert(csd.Structure == 3 && csd.SpecVersion == 4);
    assert(csd.ReadAccessTime == 0x27 && csd.ReadAccessClocks == 1 && csd.TransferSpeed == 0x32);
    assert(csd.CommandClasses == 0x8F5 && csd.ReadBlockLengthLog2 == 9);
    assert(csd.DeviceSize == 4095 && csd.DeviceSizeMultiplier == 7 && csd.WriteSpeedFactor == 2);
    assert(csd.SectorCount == 2097152ULL);
    assert(!csd.PermanentWriteProtect && !csd.TemporaryWriteProtect);
    // 2048-byte blocks give four times as many sectors.
    __PutBits(words, 80, 4, 11);
    assert(MMCCsdDecode(words, &csd) == OS_EOK && csd.SectorCount == 8388608ULL);
    // A block length below 512 bytes leaves no capacity.
    __PutBits(words, 80, 4, 8);
    assert(MMCCsdDecode(words, &csd) == OS_EOK && csd.SectorCount == 0);
    // Write protect bits.
    __BuildCsd(words);
    __PutBits(words, 13, 1, 1);
    assert(MMCCsdDecode(words, &csd) == OS_EOK && csd.PermanentWriteProtect);
    // CSD structure version 1.0 is rejected, and the output stays as it was.
    memset(&csd, 0xA5, sizeof(csd));
    __PutBits(words, 126, 2, 0);
    assert(MMCCsdDecode(words, &csd) == OS_ENOTSUPPORTED);
    assert(csd.Structure == 0xA5);

    __BuildExtCsd(extCsd);
    extCsd[EXT_CACHE_CTRL] = 1;
    extCsd[EXT_PART_CONFIG] = 0x49;
    extCsd[EXT_HS_TIMING] = 1;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK);
    assert(decoded.Revision == 8 && decoded.Structure == 2 && decoded.DeviceType == 0x57);
    assert(decoded.SectorCount == 15269888U);
    assert(decoded.GenericSwitchTimeMs == 250 && decoded.PartitionSwitchTimeMs == 100);
    assert(decoded.CacheSizeKiB == 1024U);
    assert(decoded.CacheControl == 1 && decoded.PartitionConfig == 0x49 && decoded.HsTiming == 1);
    // DEVICE_TYPE bits: HS_26 is bit 0, HS_52 bit 1 and HS200 at 1.8 V bit 4.
    // The default device (0x57) lists all three. HS200 at 1.2 V (bit 5) is
    // not HS200 at 1.8 V.
    assert(MMC_DEVICE_TYPE_HS_26 == 0x01 && MMC_DEVICE_TYPE_HS_52 == 0x02 && MMC_DEVICE_TYPE_HS200_1_8V == 0x10);
    assert((decoded.DeviceType & MMC_DEVICE_TYPE_HS200_1_8V) != 0);
    extCsd[EXT_CARD_TYPE] = 0x20;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && decoded.DeviceType == 0x20);
    assert((decoded.DeviceType & MMC_DEVICE_TYPE_HS200_1_8V) == 0);
    // HS400 at 1.8 V is bit 6, which the default device lists too. HS400
    // at 1.2 V (bit 7) is not HS400 at 1.8 V.
    assert(MMC_DEVICE_TYPE_HS400_1_8V == 0x40);
    extCsd[EXT_CARD_TYPE] = 0x57;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && (decoded.DeviceType & MMC_DEVICE_TYPE_HS400_1_8V) != 0);
    extCsd[EXT_CARD_TYPE] = 0x17;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && (decoded.DeviceType & MMC_DEVICE_TYPE_HS400_1_8V) == 0);
    extCsd[EXT_CARD_TYPE] = 0x80;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && decoded.DeviceType == 0x80);
    assert((decoded.DeviceType & MMC_DEVICE_TYPE_HS400_1_8V) == 0);
    extCsd[EXT_CARD_TYPE] = 0x57;
    // STROBE_SUPPORT [184], next to HS_TIMING [185], which holds 1 here.
    // It is read from revision 8 (version 5.1) on. Before that the byte is
    // reserved and decodes as zero.
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && decoded.StrobeSupport == 0);
    extCsd[EXT_STROBE_SUPPORT] = 0x01;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && decoded.StrobeSupport == 0x01);
    extCsd[EXT_REV] = 9;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && decoded.StrobeSupport == 0x01);
    extCsd[EXT_REV] = 7;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && decoded.StrobeSupport == 0);
    extCsd[EXT_REV] = 8;
    extCsd[EXT_STROBE_SUPPORT] = 0;
    // Fields are read only from the revision that defines them.
    extCsd[EXT_REV] = 5;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK);
    assert(decoded.GenericSwitchTimeMs == 0 && decoded.CacheSizeKiB == 0 && decoded.PartitionSwitchTimeMs == 100);
    extCsd[EXT_REV] = 2;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK);
    assert(decoded.PartitionSwitchTimeMs == 0 && decoded.SectorCount == 15269888U);
    extCsd[EXT_REV] = 1;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && decoded.SectorCount == 0);
    // Every revision is accepted, a revision newer than 5.1 too.
    extCsd[EXT_REV] = 9;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_EOK && decoded.Revision == 9);
    // A structure version above 2 is not.
    memset(&decoded, 0xA5, sizeof(decoded));
    extCsd[EXT_STRUCTURE] = 3;
    assert(MMCExtCsdDecode(extCsd, &decoded) == OS_ENOTSUPPORTED);
    assert(decoded.Revision == 0xA5);
    assert(MMCExtCsdDecode(NULL, &decoded) == OS_EINVALPARAMS);

    // Only the read only fields are compared.
    __BuildExtCsd(extCsd);
    memcpy(other, extCsd, sizeof(other));
    other[EXT_BUS_WIDTH] = 2;
    other[EXT_HS_TIMING] = 1;
    other[246] = 0x01;
    assert(MMCExtCsdSameProperties(extCsd, other));
    other[EXT_SEC_COUNT] ^= 0x01;
    assert(!MMCExtCsdSameProperties(extCsd, other));
    memcpy(other, extCsd, sizeof(other));
    other[253] = 0x33;
    assert(!MMCExtCsdSameProperties(extCsd, other));
    memcpy(other, extCsd, sizeof(other));
    other[160] = 0x00;
    assert(!MMCExtCsdSameProperties(extCsd, other));
    printf("MMC register decoding passed\n");
}

static void
TestCommandHelpers(void)
{
    assert(MMCSwitchArgument(183, 2) == 0x03B70201U);
    assert(MMCRelativeAddressArgument(1) == 0x00010000U);
    assert(MMCOpCondArgument(0xFFFFFFFFU) == 0x40FF8000U);
    assert(MMC_R1_ERROR_MASK == R1_MASK);
    // HS_TIMING for HS200 with driver strength 0, and CMD21 with its block
    // sizes.
    assert(MMCSwitchArgument(MMC_EXT_CSD_HS_TIMING, (uint8_t)(MMC_HS_TIMING_HS200 |
           (MMC_DRIVER_STRENGTH_DEFAULT << MMC_HS_TIMING_DRIVER_SHIFT))) == 0x03B90201U);
    assert(MMC_CMD_SEND_TUNING_BLOCK_HS200 == 21);
    assert(MMC_TUNING_BLOCK_SIZE_8_LINES == 128 && MMC_TUNING_BLOCK_SIZE_4_LINES == 64);
    // The timing, its host bit and its name.
    assert(SDBusTimingMmcHs200 == 2 && SD_HOST_TIMING_MMC_HS200 == 0x4U);
    assert(SDBusTimingBit(SDBusTimingMmcHs200) == SD_HOST_TIMING_MMC_HS200);
    assert(strcmp(SDCardTimingText(SDBusTimingMmcHs200), "HS200") == 0);
    // BUS_WIDTH of HS400 with enhanced strobe: eight lines at dual data rate
    // (6) with the strobe bit (bit 7). HS_TIMING of HS400 with driver
    // strength 0.
    assert(MMCSwitchArgument(MMC_EXT_CSD_BUS_WIDTH, MMC_BUS_WIDTH_8_DDR | MMC_BUS_WIDTH_STROBE) == 0x03B78601U);
    assert(MMCSwitchArgument(MMC_EXT_CSD_HS_TIMING, (uint8_t)(MMC_HS_TIMING_HS400 |
           (MMC_DRIVER_STRENGTH_DEFAULT << MMC_HS_TIMING_DRIVER_SHIFT))) == 0x03B90301U);
    // The timing, its host bit, no tuning, its clock and its name.
    assert(SDBusTimingMmcHs400Es == 3 && SD_HOST_TIMING_MMC_HS400_ES == 0x8U);
    assert(SDBusTimingBit(SDBusTimingMmcHs400Es) == SD_HOST_TIMING_MMC_HS400_ES);
    assert(SD_CARD_MMC_HS400_ES_CLOCK_HZ == 200000000U);
    assert(strcmp(SDCardTimingText(SDBusTimingMmcHs400Es), "HS400 with enhanced strobe") == 0);
    printf("MMC command helpers passed\n");
}

/////////////////////////////////////////////////////////////////////////////
// Setup tests.

static void
TestNoDevice(void)
{
    struct DeviceModel model;

    // No answer to the first CMD1: the slot holds no MMC device either.
    __ResetHost();
    __ModelDevice(&model);
    model.Present = false;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectCommand(1, OP_COND_ARGUMENT, SDResponseR3);
    __CheckEvents();
    assert(g_setupResult == SDCardSetupNoCard && g_setupStatus == OS_ENOENT);
    assert(g_card.State == SDCardStateNoCard && g_card.Kind == SDCardKindMmc);
    assert(g_errorLogs == 0 && g_warningLogs == 0);
    printf("MMC setup of an empty slot passed\n");
}

static void
TestSectorDevice(void)
{
    struct DeviceModel   model;
    SDCardSetupOptions_t quiet = { 0 };
    uint32_t             generation;
    size_t               length;

    __ResetHost();
    __ModelDevice(&model);
    memset(&g_card, 0, sizeof(g_card));
    g_card.MediaGeneration = 6;
    // A card the SD setup left behind keeps nothing but the generation.
    g_card.SDRegisters.Cid.SerialNumber = 0x1234;
    generation = g_card.MediaGeneration;
    __StartSetup(&g_noOptions);
    __RunDevice(&model);
    __ExpectFullSetup();
    __CheckEvents();
    __ExpectReady();
    assert(g_card.MediaGeneration == generation + 1);
    assert(g_card.SDRegisters.Cid.SerialNumber == 0);
    assert(g_card.RelativeAddress == 1);
    assert(g_card.Addressing == SDCardAddressingSectors);
    assert(g_card.SectorCount == 15269888ULL);
    assert(g_card.Width == SDBusWidth8 && g_card.Timing == SDBusTimingHighSpeed);
    assert(g_card.ClockHz == 52000000U);
    assert(!g_card.WriteProtected);
    assert(strcmp(g_card.MMCRegisters.Cid.ProductName, "8GTF4R") == 0);
    assert(g_card.MMCRegisters.Cid.ManufactureYear == 2016);
    assert(g_card.MMCRegisters.ExtCsd.Revision == 8);
    assert(model.ExtCsd[EXT_BUS_WIDTH] == 2 && model.ExtCsd[EXT_HS_TIMING] == 1);
    quiet.Quiet = true;

    // The ready line names everything and fits the log.
    length = strlen(g_lastNotice);
    assert(length < 127);
    assert(strcmp(g_lastNotice, "MMC: device ready, manufacturer 0x15, product \"8GTF4R\", 7456 MiB, sector "
                                "addressing, 8 data lines, high speed, 52000000 Hz") == 0);

    // The quiet option leaves the line out.
    __ResetHost();
    __ModelDevice(&model);
    __SetupWithOptions(&model, &quiet);
    __ExpectReady();
    assert(strstr(g_lastNotice, "device ready") == NULL);
    printf("MMC setup of a sector addressed device passed\n");
}

static void
TestByteDevice(void)
{
    struct DeviceModel model;

    // A byte addressed device gets CMD16 and takes its capacity from the
    // CSD, while SEC_COUNT is ignored.
    __ResetHost();
    __ModelDevice(&model);
    model.AccessMode = 0;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(true);
    __ExpectWidth(SDBusWidth8);
    __ExpectHighSpeed(SDBusWidth8);
    __ExpectFinish(52000000, SDBusWidth8, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();
    assert(g_card.Addressing == SDCardAddressingBytes);
    assert(g_card.SectorCount == 2097152ULL);
    assert(strstr(g_lastNotice, "1024 MiB, byte addressing") != NULL);

    // A byte addressed device whose CSD gives no capacity fails.
    __ResetHost();
    __ModelDevice(&model);
    model.AccessMode = 0;
    __PutBits(model.Csd, 80, 4, 8);
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EPROTOCOL, "CMD9");

    // A reserved access mode fails.
    __ResetHost();
    __ModelDevice(&model);
    model.AccessMode = 1U << 29;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EPROTOCOL, "CMD1");

    // Write protect bits of the CSD.
    __ResetHost();
    __ModelDevice(&model);
    __PutBits(model.Csd, 12, 1, 1);
    __Setup(&model);
    __ExpectReady();
    assert(g_card.WriteProtected);
    printf("MMC setup of a byte addressed device passed\n");
}

static void
TestPowerUp(void)
{
    struct DeviceModel model;
    int                i;

    // Busy for three answers, then ready: CMD1 again every 10 ms.
    __ResetHost();
    __ModelDevice(&model);
    model.BusyAnswers = 3;
    __Setup(&model);
    __ExpectBusSetup();
    for (i = 0; i < 3; i++) {
        __ExpectCommand(1, OP_COND_ARGUMENT, SDResponseR3);
        __ExpectDelay(OCR_RETRY_US);
    }
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHighSpeed(SDBusWidth8);
    __ExpectFinish(52000000, SDBusWidth8, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();

    // Busy for good: the first CMD1 and 100 more over 1 s, then a timeout.
    __ResetHost();
    __ModelDevice(&model);
    model.BusyAnswers = -1;
    __Setup(&model);
    assert(__CountCommands(1) == 101);
    __ExpectSetupResult(SDCardSetupFailed, OS_ETIMEOUT, "CMD1");
    assert(g_nowUs == 100U * OCR_RETRY_US);

    // An answer, then silence: a failure, not an empty slot.
    __ResetHost();
    __ModelDevice(&model);
    model.BusyAnswers = 1;
    model.FaultAt = 3;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_TIMEOUT;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_ETIMEOUT, "CMD1");

    // A CRC error on the first CMD1 is no empty slot either.
    __ResetHost();
    __ModelDevice(&model);
    model.FaultAt = 2;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EDEVFAULT, "CMD1");

    // A host without a supply window fails before CMD1.
    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.SupplyVoltages = 0x80U;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupHostFailed, OS_ENOTSUPPORTED, "CMD1");
    printf("MMC power up passed\n");
}

static void
TestUnsupportedDevices(void)
{
    struct DeviceModel model;

    // System specification 3.x: no EXT_CSD, not supported.
    __ResetHost();
    __ModelDevice(&model);
    __PutBits(model.Csd, 122, 4, 3);
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_ENOTSUPPORTED, "CMD9");
    assert(g_warningLogs == 1);
    assert(__CountCommands(8) == 0 && __CountCommands(7) == 0);

    // An EXT_CSD structure the decoder does not know.
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_STRUCTURE] = 3;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_ENOTSUPPORTED, "CMD8");
    assert(__CountCommands(6) == 0);

    // A revision newer than the decoder knows is accepted (forward
    // compatible layout).
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_REV] = 9;
    __Setup(&model);
    __ExpectReady();

    // A sector addressed device without SEC_COUNT: revision 1, or zero.
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_REV] = 1;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EPROTOCOL, "CMD8");
    __ResetHost();
    __ModelDevice(&model);
    memset(&model.ExtCsd[EXT_SEC_COUNT], 0, 4);
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EPROTOCOL, "CMD8");
    printf("MMC unsupported devices passed\n");
}

static void
TestWidths(void)
{
    struct DeviceModel   model;
    SDCardSetupOptions_t options = { 0 };

    // Four lines when the host is wired for four.
    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth4);
    __ExpectHighSpeed(SDBusWidth4);
    __ExpectFinish(52000000, SDBusWidth4, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();
    assert(model.ExtCsd[EXT_BUS_WIDTH] == 1);

    // One line when the host is wired for one: no switch, no second read.
    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectHighSpeed(SDBusWidth1);
    __ExpectFinish(52000000, SDBusWidth1, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();
    assert(__CountCommands(8) == 1);

    // The limit of four lines on an eight-line host.
    __ResetHost();
    __ModelDevice(&model);
    options.WidthLimit = SDCardWidthLimitFourLines;
    __SetupWithOptions(&model, &options);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth4);
    __ExpectHighSpeed(SDBusWidth4);
    __ExpectFinish(52000000, SDBusWidth4, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();

    // The limit of one line.
    __ResetHost();
    __ModelDevice(&model);
    options.WidthLimit = SDCardWidthLimitOneLine;
    __SetupWithOptions(&model, &options);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectHighSpeed(SDBusWidth1);
    __ExpectFinish(52000000, SDBusWidth1, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();
    printf("MMC bus widths passed\n");
}

static void
TestWidthFailures(void)
{
    struct DeviceModel model;

    // The device refuses BUS_WIDTH: SWITCH_ERROR in the CMD13 after it.
    __ResetHost();
    __ModelDevice(&model);
    model.RefuseIndex = EXT_BUS_WIDTH;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_EDEVFAULT, "CMD13 after BUS_WIDTH");
    assert(g_setBusCount == 1);

    // The device stays busy programming after the switch.
    __ResetHost();
    __ModelDevice(&model);
    model.ProgramAfterIndex = EXT_BUS_WIDTH;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_EPROTOCOL, "CMD13 after BUS_WIDTH");

    // The EXT_CSD read on eight lines differs in SEC_COUNT.
    __ResetHost();
    __ModelDevice(&model);
    model.CorruptWideByte = EXT_SEC_COUNT;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_EPROTOCOL, "CMD8 SEND_EXT_CSD on the new width");
    assert(g_warningLogs == 1);
    assert(__CountCommands(8) == 2 && g_card.Width == SDBusWidth8);

    // A field that may differ (BKOPS_STATUS) does not fail the check.
    __ResetHost();
    __ModelDevice(&model);
    model.CorruptWideByte = 246;
    __Setup(&model);
    __ExpectReady();

    // A data CRC error on the second read.
    __ResetHost();
    __ModelDevice(&model);
    model.FaultAt = 10;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_DATA_CRC;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_EDEVFAULT, "CMD8 SEND_EXT_CSD on the new width");

    // A timeout of the switch itself.
    __ResetHost();
    __ModelDevice(&model);
    model.FaultAt = 8;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_BUSY_TIMEOUT;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupBusWidthFailed, OS_ETIMEOUT, "CMD6 SWITCH BUS_WIDTH");

    // The host fails to follow: a host failure, not a width failure.
    __ResetHost();
    __ModelDevice(&model);
    g_setBusFailAt = 2;
    g_setBusFailStatus = OS_ETIMEOUT;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupHostFailed, OS_ETIMEOUT, "host bus width");
    printf("MMC bus width failures passed\n");
}

static void
TestHighSpeed(void)
{
    struct DeviceModel   model;
    SDCardSetupOptions_t options = { 0 };

    // A device that offers high speed at 26 MHz only.
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_CARD_TYPE] = 0x01;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHighSpeed(SDBusWidth8);
    __ExpectFinish(26000000, SDBusWidth8, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();

    // A device without high speed: default timing at 26 MHz.
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_CARD_TYPE] = 0x00;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectFinish(26000000, SDBusWidth8, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady();
    assert(model.ExtCsd[EXT_HS_TIMING] == 0);

    // A host without high speed.
    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.Timings = SD_HOST_TIMING_DEFAULT;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectFinish(26000000, SDBusWidth8, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady();

    // High speed blocked by the setup options: no HS_TIMING switch.
    __ResetHost();
    __ModelDevice(&model);
    options.BlockedTimings = SD_HOST_TIMING_HIGH_SPEED;
    __SetupWithOptions(&model, &options);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectFinish(26000000, SDBusWidth8, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady();
    assert(model.ExtCsd[EXT_HS_TIMING] == 0);

    // The device refuses HS_TIMING.
    __ResetHost();
    __ModelDevice(&model);
    model.RefuseIndex = EXT_HS_TIMING;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EDEVFAULT, "CMD13 after HS_TIMING");

    // The final CMD13 fails after high speed: counted against high speed.
    __ResetHost();
    __ModelDevice(&model);
    model.FaultAt = 13;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EDEVFAULT, "CMD13 SEND_STATUS");

    // The host fails to follow the timing.
    __ResetHost();
    __ModelDevice(&model);
    g_setBusFailAt = 3;
    g_setBusFailStatus = OS_EDEVFAULT;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupHostFailed, OS_EDEVFAULT, "host high speed timing");
    printf("MMC high speed passed\n");
}

static void
TestClockLimits(void)
{
    struct DeviceModel   model;
    SDCardSetupOptions_t options = { 0 };

    // A data clock limit from the options.
    __ResetHost();
    __ModelDevice(&model);
    options.DataClockLimitHz = 10000000U;
    __SetupWithOptions(&model, &options);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHighSpeed(SDBusWidth8);
    __ExpectFinish(10000000, SDBusWidth8, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();

    // A limit below the setup clock is raised to it.
    __ResetHost();
    __ModelDevice(&model);
    options.DataClockLimitHz = 100000U;
    __SetupWithOptions(&model, &options);
    __ExpectReady();
    assert(g_events[g_eventCount - 1].Bus.ClockHz == 400000U);

    // The host maximum caps the clock.
    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.MaximumClockHz = 40000000U;
    __Setup(&model);
    __ExpectReady();
    assert(g_events[g_eventCount - 1].Bus.ClockHz == 40000000U);
    printf("MMC clock limits passed\n");
}

static void
TestPartitionAndCache(void)
{
    struct DeviceModel model;

    // PARTITION_ACCESS 1 (boot partition 1) with boot bits 0x48: switched to
    // the user area, boot bits kept. The time is at least 300 ms. Then the
    // cache, which was on, is turned off with at least 1.6 s.
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_PART_CONFIG] = 0x49;
    model.ExtCsd[EXT_CACHE_CTRL] = 0x01;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectSwitch(EXT_PART_CONFIG, 0x48, 300000);
    __ExpectStatus();
    __ExpectSwitch(EXT_CACHE_CTRL, 0x00, 1600000);
    __ExpectStatus();
    __ExpectWidth(SDBusWidth8);
    __ExpectHighSpeed(SDBusWidth8);
    __ExpectFinish(52000000, SDBusWidth8, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();
    assert(model.ExtCsd[EXT_PART_CONFIG] == 0x48 && model.ExtCsd[EXT_CACHE_CTRL] == 0);
    assert(g_card.MMCRegisters.ExtCsd.PartitionConfig == 0x48 && g_card.MMCRegisters.ExtCsd.CacheControl == 0);

    // A long PARTITION_SWITCH_TIME is used as it is.
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_PART_CONFIG] = 0x02;
    model.ExtCsd[EXT_PART_TIME] = 90;
    __Setup(&model);
    __ExpectReady();
    assert(g_events[8].Request.Opcode == 6 && g_events[8].Request.DataTimeoutUs == 900000U);

    // A refused partition switch fails setup in the basic part.
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_PART_CONFIG] = 0x01;
    model.RefuseIndex = EXT_PART_CONFIG;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EDEVFAULT, "CMD13 after PARTITION_CONFIG");

    // A refused cache switch too.
    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_CACHE_CTRL] = 0x01;
    model.RefuseIndex = EXT_CACHE_CTRL;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EDEVFAULT, "CMD13 after CACHE_CTRL");
    printf("MMC partition and cache passed\n");
}

// The BUS_WIDTH switch timeout for a given EXT_CSD revision and
// GENERIC_CMD6_TIME.
static uint32_t
__WidthSwitchTimeout(
    _In_ uint8_t revision,
    _In_ uint8_t genericTime)
{
    struct DeviceModel model;
    int                i;

    __ResetHost();
    __ModelDevice(&model);
    model.ExtCsd[EXT_REV] = revision;
    model.ExtCsd[EXT_GENERIC_TIME] = genericTime;
    __Setup(&model);
    __ExpectReady();
    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventCommand && g_events[i].Request.Opcode == 6) {
            return g_events[i].Request.DataTimeoutUs;
        }
    }
    assert(!"no CMD6");
    return 0;
}

static void
TestSwitchTimeouts(void)
{
    assert(__WidthSwitchTimeout(8, 25) == 250000U);
    // No GENERIC_CMD6_TIME: 500 ms, with revision 6 and zero, and before
    // revision 6.
    assert(__WidthSwitchTimeout(8, 0) == 500000U);
    assert(__WidthSwitchTimeout(5, 25) == 500000U);
    // Bounds: 10 ms is raised to 100 ms, 2550 ms stays.
    assert(__WidthSwitchTimeout(8, 1) == 100000U);
    assert(__WidthSwitchTimeout(8, 255) == 2550000U);
    printf("MMC switch timeouts passed\n");
}

static void
TestErrorMask(void)
{
    struct DeviceModel model;

    // Bit 3 (AKE_SEQ_ERROR on SD) is reserved on MMC and no error.
    __ResetHost();
    __ModelDevice(&model);
    model.CardErrorAt = 6;
    model.CardErrorBits = 1U << 3;
    __Setup(&model);
    __ExpectReady();

    // SWITCH_ERROR in the final status is an error.
    __ResetHost();
    __ModelDevice(&model);
    model.CardErrorAt = 13;
    model.CardErrorBits = MMC_R1_SWITCH_ERROR;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupTimingFailed, OS_EDEVFAULT, "CMD13 SEND_STATUS");

    // A card error on CMD3.
    __ResetHost();
    __ModelDevice(&model);
    model.CardErrorAt = 4;
    model.CardErrorBits = MMC_R1_ERROR;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupFailed, OS_EDEVFAULT, "CMD3");
    printf("MMC card error mask passed\n");
}

static void
TestWriteProtectSwitch(void)
{
    struct DeviceModel model;

    // A host with a write protect switch: the slot's switch counts too.
    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.Flags |= SD_HOST_FLAG_WRITE_PROTECT;
    g_cardState = SD_SLOT_SWITCH_CARD_PRESENT | SD_SLOT_SWITCH_WRITE_PROTECTED;
    __Setup(&model);
    __ExpectReady();
    assert(g_card.WriteProtected);

    // A card that is gone by then: no card.
    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.Flags |= SD_HOST_FLAG_WRITE_PROTECT;
    g_cardState = 0;
    __Setup(&model);
    assert(g_setupResult == SDCardSetupNoCard && g_setupStatus == OS_ENOENT);
    printf("MMC write protection passed\n");
}

static void
TestCancel(void)
{
    struct DeviceModel model;
    SDResult_t         cancelled = { 0 };

    // During the wait between CMD1 attempts.
    __ResetHost();
    __ModelDevice(&model);
    model.BusyAnswers = -1;
    memset(&g_card, 0, sizeof(g_card));
    __StartSetup(&g_noOptions);
    while (__CountCommands(1) == 0) {
        if (g_pending != NULL) {
            SDResult_t result = __Answer(&model, g_pending);
            __Complete(&result);
        } else {
            __RunScheduled();
        }
    }
    __Complete(&(SDResult_t){ .Status = OS_EOK, .Response = { 0x00FF8080U }, .HardwareStopped = true });
    assert(g_scheduled != NULL);
    assert(SDCardSetupCancel(&g_card) == OS_EOK);
    assert(g_setupDoneCount == 1);
    assert(g_setupResult == SDCardSetupFailed && g_setupStatus == OS_ECANCELLED);
    assert(g_scheduled == NULL);

    // While the EXT_CSD read is with the host: Stop, then the completion.
    __ResetHost();
    __ModelDevice(&model);
    memset(&g_card, 0, sizeof(g_card));
    __StartSetup(&g_noOptions);
    while (__CountCommands(8) == 0) {
        if (g_pending != NULL) {
            SDResult_t result = __Answer(&model, g_pending);
            __Complete(&result);
        } else {
            __RunScheduled();
        }
    }
    assert(g_pending != NULL && g_pending->Opcode == 8);
    assert(SDCardSetupCancel(&g_card) == OS_EOK);
    assert(g_events[g_eventCount - 1].Kind == EventStop);
    assert(g_setupDoneCount == 0);
    cancelled.Status = OS_ECANCELLED;
    cancelled.HardwareStopped = true;
    __Complete(&cancelled);
    assert(g_setupDoneCount == 1);
    assert(g_setupResult == SDCardSetupFailed && g_setupStatus == OS_ECANCELLED);
    assert(SDCardSetupCancel(&g_card) == OS_ENOENT);

    // A second setup while one runs is refused.
    __ResetHost();
    __ModelDevice(&model);
    memset(&g_card, 0, sizeof(g_card));
    __StartSetup(&g_noOptions);
    assert(MMCSetupWithOptions(&g_card, &g_host, &g_noOptions, __SetupDone, &g_setupContext) == OS_EBUSY);
    assert(MMCSetupWithOptions(NULL, &g_host, &g_noOptions, __SetupDone, NULL) == OS_EINVALPARAMS);
    assert(MMCSetupWithOptions(&g_card, &g_host, NULL, __SetupDone, NULL) == OS_EINVALPARAMS);
    __RunDevice(&model);
    __ExpectReady();
    printf("MMC setup cancellation passed\n");
}

static void
TestSetupPrecondition(void)
{
    static const struct {
        enum SDCardState State;
        enum SDCardKind  Kind;
    } refused[] = {
        // Never set up, so no SD setup power cycled the device.
        { SDCardStateIdle,   SDCardKindSd },
        // The SD setup found an SD card, or failed on one.
        { SDCardStateReady,  SDCardKindSd },
        { SDCardStateFailed, SDCardKindSd },
        // The last setup was an MMC setup that found nothing.
        { SDCardStateNoCard, SDCardKindMmc },
    };
    size_t i;

    // MMC setup starts only after an SD setup that ended with "no card",
    // which the card still says before setup clears it.
    for (i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        __ResetHost();
        memset(&g_card, 0, sizeof(g_card));
        g_card.State = refused[i].State;
        g_card.Kind = refused[i].Kind;
        g_setupDoneCount = 0;
        assert(MMCSetupWithOptions(&g_card, &g_host, &g_noOptions, __SetupDone, &g_setupContext) ==
               OS_EINVALPARAMS);
        assert(g_setupDoneCount == 0 && g_eventCount == 0);
        assert(g_errorLogs == 1 && strstr(g_lastError, "must follow an SD setup") != NULL);
        assert(g_card.State == refused[i].State && g_card.Kind == refused[i].Kind);
    }
    printf("MMC setup precondition passed\n");
}

static void
TestBusSetup(void)
{
    struct DeviceModel model;
    int                i;

    // A full setup sets the bus four times and never removes power or
    // waits: setup state, eight lines, high speed and data clock.
    __ResetHost();
    __ModelDevice(&model);
    __Setup(&model);
    __ExpectReady();
    assert(g_setBusCount == 4);
    for (i = 0; i < g_eventCount; i++) {
        assert(g_events[i].Kind != EventDelay);
        if (g_events[i].Kind == EventBus) {
            assert(g_events[i].Bus.Power == SDBusPowerOn);
        }
    }

    // The bus setup comes before CMD0 and takes the clock the host chose:
    // a 1 MHz base clock divided by 3, 333,333 Hz, the fastest rate at or
    // below 400 kHz. The width switch asks for that clock.
    __ResetHost();
    __ModelDevice(&model);
    g_baseClockHz = 1000000U;
    g_host.Limits.MaximumClockHz = 1000000U;
    g_host.Limits.MinimumClockHz = 100000U;
    __Setup(&model);
    __ExpectReady();
    assert(g_events[0].Kind == EventBus && g_events[0].Bus.ClockHz == 400000U);
    assert(g_events[1].Kind == EventCommand && g_events[1].Request.Opcode == 0);
    for (i = 1; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventBus) {
            break;
        }
    }
    assert(g_events[i].Bus.Width == SDBusWidth8 && g_events[i].Bus.ClockHz == 333333U);
    assert(g_card.ClockHz == 1000000U);
    assert(g_events[g_eventCount - 1].Bus.ClockHz == 1000000U);

    // A SetBus failure in the bus setup is a host failure, before any
    // command.
    __ResetHost();
    __ModelDevice(&model);
    g_setBusFailAt = 1;
    g_setBusFailStatus = OS_EDEVFAULT;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupHostFailed, OS_EDEVFAULT, "bus setup");
    assert(__CountCommands(0) == 0 && g_eventCount == 1);

    // A host that cannot run at 400 kHz or below.
    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.MinimumClockHz = 500000U;
    __Setup(&model);
    __ExpectSetupResult(SDCardSetupHostFailed, OS_ENOTSUPPORTED, "bus setup");
    assert(g_eventCount == 0);
    printf("MMC bus setup passed\n");
}

// Every SetBus call of MMC setup names the signaling voltage (checked in
// __FakeSetBus). A host whose slot I/O supply is fixed at 1.8 V lists only
// 1.8 V, and the device is set up at 1.8 V from the first SetBus call. A
// host that lists 3.3 V as well starts at 3.3 V.
static void
TestSignal(void)
{
    struct DeviceModel model;
    int                busCount = 0;
    int                i;

    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_180;
    g_expectedSignal = SDBusSignal180;
    __Setup(&model);
    __ExpectReady();
    assert(g_card.Signal == SDBusSignal180);
    assert(g_card.Timing == SDBusTimingHighSpeed && g_card.ClockHz == 52000000U);
    for (i = 0; i < g_eventCount; i++) {
        if (g_events[i].Kind == EventBus) {
            assert(g_events[i].Bus.Signal == SDBusSignal180);
            busCount++;
        }
    }
    assert(busCount == 4);

    __ResetHost();
    __ModelDevice(&model);
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180;
    __Setup(&model);
    __ExpectReady();
    assert(g_card.Signal == SDBusSignal330);
    printf("MMC signaling voltage passed\n");
}

// A host that answers a request for a running clock with OS_EOK and a
// stopped clock breaks the host contract. Every SetBus call of MMC setup
// asks for a clock, and each one then fails its step as a host failure, with
// a WARNING that names the problem, so no ready device is left without a
// clock.
static void
TestZeroClock(void)
{
    static const struct {
        int         SetBusCall;
        const char* StepName;
    } zeroSteps[] = {
        { 4, "data clock" },
        { 3, "host high speed timing" },
        { 2, "host bus width" },
        { 1, "bus setup" },
    };
    struct DeviceModel model;
    unsigned int       i;

    for (i = 0; i < sizeof(zeroSteps) / sizeof(zeroSteps[0]); i++) {
        __ResetHost();
        __ModelDevice(&model);
        g_setBusZeroClockAt = zeroSteps[i].SetBusCall;
        __Setup(&model);
        assert(g_setBusCount == zeroSteps[i].SetBusCall);
        assert(g_warningLogs == 1);
        __ExpectSetupResult(SDCardSetupHostFailed, OS_EDEVFAULT, zeroSteps[i].StepName);
        assert(g_card.Setup.Sequence.Failure == SDSequenceFailureHost);
    }
    printf("MMC setup with a stopped host clock passed\n");
}

static void
TestControlBuffer(void)
{
    struct DeviceModel model;

    // No control buffer: the EXT_CSD read cannot start.
    __ResetHost();
    __ModelDevice(&model);
    g_host.ControlBuffer = NULL;
    __Setup(&model);
    // One ERROR line names the cause, the runner's line names the step.
    assert(g_errorLogs == 2 && strstr(g_firstError, "the host has none") != NULL);
    g_errorLogs = 1;
    __ExpectSetupResult(SDCardSetupHostFailed, OS_ENOTSUPPORTED, "CMD8");

    // One that is too small for 512 bytes.
    __ResetHost();
    __ModelDevice(&model);
    g_controlBuffer.Segments[0].Length = 256;
    __Setup(&model);
    assert(g_errorLogs == 2 && strstr(g_firstError, "holds 256 bytes in its first segment, CMD8 needs 512") != NULL);
    g_errorLogs = 1;
    __ExpectSetupResult(SDCardSetupHostFailed, OS_EINVALPARAMS, "CMD8");
    printf("MMC control buffer checks passed\n");
}

/////////////////////////////////////////////////////////////////////////////
// HS200.

// The event list of a sector addressed device at HS200 on the HS200 host,
// with the given width: the width part, HS200 at the high speed clock with
// its CMD13, 200 MHz and tuning last. The final CMD13 is skipped at HS200.
static void
__ExpectHs200Setup(
    _In_ enum SDBusWidth width)
{
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(width);
    __ExpectHs200(52000000, width);
    __ExpectBus(200000000, width, SDBusTimingMmcHs200, SDBusPowerOn);
    __ExpectTuning(width == SDBusWidth8 ? 128 : 64);
}

// A device that ended setup at HS200 with this clock, tuned, with nothing
// after the tuning request.
static void
__ExpectReadyAtHs200(
    _In_ enum SDBusWidth width,
    _In_ uint32_t        clockHz)
{
    __ExpectReady();
    assert(g_card.Timing == SDBusTimingMmcHs200 && g_card.Width == width);
    assert(g_card.ClockHz == clockHz && g_card.Signal == SDBusSignal180);
    assert(g_hostTuned);
    assert(g_card.Tuning == SDCardTuningTuned);
    assert(g_events[g_eventCount - 1].Kind == EventCommand && g_events[g_eventCount - 1].Request.Opcode == 21);
    assert(__CountCommands(21) == 1);
}

static void
TestHs200(void)
{
    struct DeviceModel model;

    // Eight lines: the whole HS200 path. The host gives 50 MHz for the
    // 52 MHz request while it follows the device, then 200 MHz.
    __ResetHs200Host();
    __ModelDevice(&model);
    __Setup(&model);
    __ExpectHs200Setup(SDBusWidth8);
    __CheckEvents();
    __ExpectReadyAtHs200(SDBusWidth8, 200000000U);
    assert(model.ExtCsd[EXT_BUS_WIDTH] == 2 && model.ExtCsd[EXT_HS_TIMING] == 0x02);
    assert(g_setBusCount == 4);
    assert(strcmp(g_lastNotice, "MMC: device ready, manufacturer 0x15, product \"8GTF4R\", 7456 MiB, sector "
                                "addressing, 8 data lines, HS200, 200000000 Hz") == 0);

    // Four lines: the tuning block is 64 bytes.
    __ResetHs200Host();
    __ModelDevice(&model);
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4;
    __Setup(&model);
    __ExpectHs200Setup(SDBusWidth4);
    __CheckEvents();
    __ExpectReadyAtHs200(SDBusWidth4, 200000000U);
    assert(model.ExtCsd[EXT_BUS_WIDTH] == 1);

    // The limit of four lines on an eight-line host.
    __ResetHs200Host();
    __ModelDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .WidthLimit = SDCardWidthLimitFourLines });
    __ExpectHs200Setup(SDBusWidth4);
    __CheckEvents();
    __ExpectReadyAtHs200(SDBusWidth4, 200000000U);

    // A device with high speed at 26 MHz only follows at 26 MHz before the
    // data clock.
    __ResetHs200Host();
    __ModelDevice(&model);
    model.ExtCsd[EXT_CARD_TYPE] = 0x11;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHs200(26000000, SDBusWidth8);
    __ExpectBus(200000000, SDBusWidth8, SDBusTimingMmcHs200, SDBusPowerOn);
    __ExpectTuning(128);
    __CheckEvents();
    __ExpectReadyAtHs200(SDBusWidth8, 200000000U);
    printf("MMC HS200 passed\n");
}

// HS200 is left out, and high speed runs exactly as on a host without HS200.
static void
__ExpectHighSpeedInstead(
    _In_ enum SDBusWidth width)
{
    __ExpectBusSetup();
    __ExpectIdentification(false);
    if (width != SDBusWidth1) {
        __ExpectWidth(width);
    }
    __ExpectHighSpeed(width);
    __ExpectFinish(52000000, width, SDBusTimingHighSpeed);
    __CheckEvents();
    __ExpectReady();
    assert(g_card.Timing == SDBusTimingHighSpeed && g_card.Width == width);
    assert(__CountCommands(21) == 0);
    assert(g_card.Tuning == SDCardTuningNone);
}

static void
TestHs200NotChosen(void)
{
    struct DeviceModel model;

    // The device does not list HS200 at 1.8 V. HS200 at 1.2 V is no help.
    __ResetHs200Host();
    __ModelDevice(&model);
    model.ExtCsd[EXT_CARD_TYPE] = 0x23;
    __Setup(&model);
    __ExpectHighSpeedInstead(SDBusWidth8);
    assert(model.ExtCsd[EXT_HS_TIMING] == 1);
    assert(g_card.ClockHz == 50000000U);

    // The host does not list HS200.
    __ResetHs200Host();
    __ModelDevice(&model);
    g_host.Limits.Timings &= ~SD_HOST_TIMING_MMC_HS200;
    g_host.Limits.TuningTimings = 0;
    __Setup(&model);
    __ExpectHighSpeedInstead(SDBusWidth8);

    // The setup options block HS200, as a slot does after a failure.
    __ResetHs200Host();
    __ModelDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .BlockedTimings = SD_HOST_TIMING_MMC_HS200 });
    __ExpectHighSpeedInstead(SDBusWidth8);

    // The bus signals at 3.3 V: a host that lists both voltages starts at
    // 3.3 V, and setup has no voltage switch.
    __ResetHs200Host();
    __ModelDevice(&model);
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180;
    g_expectedSignal = SDBusSignal330;
    __Setup(&model);
    __ExpectHighSpeedInstead(SDBusWidth8);
    assert(g_card.Signal == SDBusSignal330);

    // The bus stayed at one line: a host wired for one line, and the limit
    // of one line.
    __ResetHs200Host();
    __ModelDevice(&model);
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1;
    __Setup(&model);
    __ExpectHighSpeedInstead(SDBusWidth1);
    __ResetHs200Host();
    __ModelDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .WidthLimit = SDCardWidthLimitOneLine });
    __ExpectHighSpeedInstead(SDBusWidth1);

    // HS200 and high speed both blocked: default timing at 26 MHz.
    __ResetHs200Host();
    __ModelDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){
        .BlockedTimings = SD_HOST_TIMING_MMC_HS200 | SD_HOST_TIMING_HIGH_SPEED });
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectFinish(26000000, SDBusWidth8, SDBusTimingDefault);
    __CheckEvents();
    __ExpectReady();
    assert(model.ExtCsd[EXT_HS_TIMING] == 0);
    printf("MMC HS200 left out passed\n");
}

// A setup at HS200 that ended with SDCardSetupTimingFailed, then the next
// setup with HS200 blocked, as the slot runs it: high speed.
static void
__ExpectHs200FailureThenHighSpeed(
    _In_ oserr_t     status,
    _In_ const char* stepName)
{
    struct DeviceModel   next;
    SDCardSetupOptions_t options = { 0 };

    __ExpectFailure(SDCardSetupTimingFailed, status, stepName, SDBusTimingMmcHs200);
    assert(g_card.Tuning == SDCardTuningNone);
    options.BlockedTimings = SDBusTimingBit(SDCardSetupFailedTiming(&g_card));

    __ResetHs200Host();
    __ModelDevice(&next);
    __SetupWithOptions(&next, &options);
    __ExpectHighSpeedInstead(SDBusWidth8);
}

static void
TestHs200Failures(void)
{
    struct DeviceModel model;

    // The CMD6 of HS_TIMING times out in its busy wait (command 11).
    __ResetHs200Host();
    __ModelDevice(&model);
    model.FaultAt = 11;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_BUSY_TIMEOUT;
    __Setup(&model);
    assert(g_setBusCount == 2);
    __ExpectHs200FailureThenHighSpeed(OS_ETIMEOUT, "CMD6 SWITCH HS_TIMING to HS200");

    // The device refuses HS200: SWITCH_ERROR in the CMD13 after it.
    __ResetHs200Host();
    __ModelDevice(&model);
    model.RefuseIndex = EXT_HS_TIMING;
    __Setup(&model);
    assert(g_setBusCount == 3);
    __ExpectHs200FailureThenHighSpeed(OS_EDEVFAULT, "CMD13 after HS_TIMING to HS200");

    // The CMD13 after the switch (command 12) gets no answer, a CRC error
    // together with a timeout, or a CRC error together with an end bit
    // error. Only a CRC error alone is let pass (TestHs200StatusCrc).
    __ResetHs200Host();
    __ModelDevice(&model);
    model.FaultAt = 12;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_TIMEOUT;
    __Setup(&model);
    __ExpectHs200FailureThenHighSpeed(OS_ETIMEOUT, "CMD13 after HS_TIMING to HS200");
    __ResetHs200Host();
    __ModelDevice(&model);
    model.FaultAt = 12;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_TIMEOUT | SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    __ExpectHs200FailureThenHighSpeed(OS_ETIMEOUT, "CMD13 after HS_TIMING to HS200");
    __ResetHs200Host();
    __ModelDevice(&model);
    model.FaultAt = 12;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_CRC | SD_TRANSPORT_COMMAND_END_BIT;
    __Setup(&model);
    __ExpectHs200FailureThenHighSpeed(OS_EDEVFAULT, "CMD13 after HS_TIMING to HS200");

    // Tuning fails: a tuning block did not arrive, or the host found no
    // sampling point. Only the status counts (TestHs200TuningResponse).
    __ResetHs200Host();
    __ModelDevice(&model);
    model.FaultAt = 13;
    model.FaultStatus = OS_ETIMEOUT;
    model.FaultTransport = SD_TRANSPORT_DATA_TIMEOUT;
    __Setup(&model);
    assert(g_setBusCount == 4 && __CountCommands(21) == 1);
    __ExpectHs200FailureThenHighSpeed(OS_ETIMEOUT, "CMD21 SEND_TUNING_BLOCK");
    __ResetHs200Host();
    __ModelDevice(&model);
    model.FaultAt = 13;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = 0;
    __Setup(&model);
    __ExpectHs200FailureThenHighSpeed(OS_EDEVFAULT, "CMD21 SEND_TUNING_BLOCK");

    // The host fails to follow the device to HS200, or to raise the clock
    // to 200 MHz: host failures, as on every SetBus call.
    __ResetHs200Host();
    __ModelDevice(&model);
    g_setBusFailAt = 3;
    g_setBusFailStatus = OS_ETIMEOUT;
    __Setup(&model);
    __ExpectFailure(SDCardSetupHostFailed, OS_ETIMEOUT, "host HS200 timing", SDBusTimingMmcHs200);
    assert(__CountCommands(21) == 0);
    __ResetHs200Host();
    __ModelDevice(&model);
    g_setBusFailAt = 4;
    g_setBusFailStatus = OS_EDEVFAULT;
    __Setup(&model);
    __ExpectFailure(SDCardSetupHostFailed, OS_EDEVFAULT, "data clock", SDBusTimingMmcHs200);
    assert(__CountCommands(21) == 0);
    printf("MMC HS200 failures passed\n");
}

// The CMD13 after the switch to HS200 runs before tuning, where the host
// samples the response at its untuned point. A command CRC error alone is
// logged once and setup goes on to tuning, as Linux does in
// mmc_switch_status(card, false).
static void
TestHs200StatusCrc(void)
{
    struct DeviceModel model;
    int                warnings;

    __ResetHs200Host();
    __ModelDevice(&model);
    model.FaultAt = 12;
    model.FaultStatus = OS_EDEVFAULT;
    model.FaultTransport = SD_TRANSPORT_COMMAND_CRC;
    __Setup(&model);
    warnings = g_warningLogs;
    __ExpectHs200Setup(SDBusWidth8);
    __CheckEvents();
    __ExpectReadyAtHs200(SDBusWidth8, 200000000U);
    assert(warnings == 1);
    // Exactly one CMD13 after the HS200 switch: the width check's CMD13 and
    // this one.
    assert(__CountCommands(13) == 2);
    printf("MMC HS200 status CRC error before tuning passed\n");
}

// The host does not deliver the responses of the tuning commands (host.h),
// because it read them at sampling points it was still trying out. A host
// that leaves error bits in the response and in CardErrors anyway does not
// fail a tuning whose status is OS_EOK.
static void
TestHs200TuningResponse(void)
{
    struct DeviceModel model;

    __ResetHs200Host();
    __ModelDevice(&model);
    model.CardErrorAt = 13;
    model.CardErrorBits = MMC_R1_ERROR;
    __Setup(&model);
    __ExpectHs200Setup(SDBusWidth8);
    __CheckEvents();
    __ExpectReadyAtHs200(SDBusWidth8, 200000000U);
    printf("MMC HS200 tuning response ignored passed\n");
}

static void
TestHs200ClockLimits(void)
{
    struct DeviceModel model;

    // A data clock limit of 100 MHz: 52 MHz while the host follows, then
    // 100 MHz, and tuning at that clock.
    __ResetHs200Host();
    __ModelDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .DataClockLimitHz = 100000000U });
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHs200(52000000, SDBusWidth8);
    __ExpectBus(100000000, SDBusWidth8, SDBusTimingMmcHs200, SDBusPowerOn);
    __ExpectTuning(128);
    __CheckEvents();
    __ExpectReadyAtHs200(SDBusWidth8, 100000000U);

    // A limit below the high speed clock caps the clock the host follows
    // at too.
    __ResetHs200Host();
    __ModelDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .DataClockLimitHz = 40000000U });
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHs200(40000000, SDBusWidth8);
    __ExpectBus(40000000, SDBusWidth8, SDBusTimingMmcHs200, SDBusPowerOn);
    __ExpectTuning(128);
    __CheckEvents();
    __ExpectReadyAtHs200(SDBusWidth8, 40000000U);

    // The host maximum caps the clock: 150 MHz asked, 100 MHz given.
    __ResetHs200Host();
    __ModelDevice(&model);
    g_host.Limits.MaximumClockHz = 150000000U;
    __Setup(&model);
    assert(g_events[g_eventCount - 2].Kind == EventBus && g_events[g_eventCount - 2].Bus.ClockHz == 150000000U);
    __ExpectReadyAtHs200(SDBusWidth8, 100000000U);
    printf("MMC HS200 clock limits passed\n");
}

/////////////////////////////////////////////////////////////////////////////
// HS400 with enhanced strobe.

// A device that lists HS400 at 1.8 V and supports enhanced strobe. The
// default DEVICE_TYPE (0x57) lists HS400 at 1.8 V already, so only
// STROBE_SUPPORT is new.
static void
__ModelHs400EsDevice(
    _Out_ struct DeviceModel* model)
{
    __ModelDevice(model);
    model->ExtCsd[EXT_CARD_TYPE] |= CARD_TYPE_HS400;
    model->ExtCsd[EXT_STROBE_SUPPORT] = STROBE_SUPPORTED;
}

// The HS400 part, in the order of mmc_select_hs400es in Linux:
// - CMD6 of HS_TIMING to high speed (1), the host at high speed timing and
//   the high speed clock, CMD13.
// - CMD6 of BUS_WIDTH to eight lines at dual data rate with the strobe bit
//   (0x86), CMD13.
// - CMD6 of HS_TIMING to HS400 with driver strength 0 (3), the host at HS400
//   timing with enhanced strobe, CMD13.
// highSpeedClockHz is the clock setup asks for at high speed, and
// selectedClockHz the one the host gave. The host keeps that clock when it
// follows the device to HS400.
static void
__ExpectHs400Es(
    _In_ uint32_t highSpeedClockHz,
    _In_ uint32_t selectedClockHz)
{
    __ExpectSwitch(EXT_HS_TIMING, 0x01, SWITCH_US);
    __ExpectBus(highSpeedClockHz, SDBusWidth8, SDBusTimingHighSpeed, SDBusPowerOn);
    __ExpectStatus();
    __ExpectSwitch(EXT_BUS_WIDTH, 0x86, SWITCH_US);
    __ExpectStatus();
    __ExpectSwitch(EXT_HS_TIMING, 0x03, SWITCH_US);
    __ExpectBus(selectedClockHz, SDBusWidth8, SDBusTimingMmcHs400Es, SDBusPowerOn);
    __ExpectStatus();
}

// The event list of a sector addressed device at HS400 with enhanced strobe
// on the HS400 host: the width part at eight lines, the HS400 part with
// 52 MHz asked and 50 MHz given, and the data clock last. No final CMD13 and
// no tuning follow.
static void
__ExpectHs400EsSetup(
    _In_ uint32_t dataClockHz)
{
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHs400Es(52000000, 50000000);
    __ExpectBus(dataClockHz, SDBusWidth8, SDBusTimingMmcHs400Es, SDBusPowerOn);
}

// A device that ended setup at HS400 with enhanced strobe, at this clock.
// The device holds BUS_WIDTH 0x86 and HS_TIMING 3, no tuning request was
// sent, and the data clock was the last event.
static void
__ExpectReadyAtHs400Es(
    _In_ const struct DeviceModel* model,
    _In_ uint32_t                  clockHz)
{
    __ExpectReady();
    assert(g_card.Timing == SDBusTimingMmcHs400Es && g_card.Width == SDBusWidth8);
    assert(g_card.ClockHz == clockHz && g_card.Signal == SDBusSignal180);
    assert(model->ExtCsd[EXT_BUS_WIDTH] == 0x86 && model->ExtCsd[EXT_HS_TIMING] == 0x03);
    assert(__CountCommands(21) == 0);
    assert(g_events[g_eventCount - 1].Kind == EventBus);
    // The strobe needs no tuning, so there is no tuning result.
    assert(g_card.Tuning == SDCardTuningNone);
}

static void
TestHs400Es(void)
{
    struct DeviceModel model;

    // The whole path. The host gives 50 MHz for the 52 MHz request while it
    // follows the device, keeps it at HS400 timing, then runs at 200 MHz.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    __Setup(&model);
    __ExpectHs400EsSetup(200000000);
    __CheckEvents();
    __ExpectReadyAtHs400Es(&model, 200000000U);
    assert(g_setBusCount == 5);
    // One CMD13 after the width switch and three in the HS400 part.
    assert(__CountCommands(13) == 4);
    assert(strlen(g_lastNotice) < 160);
    assert(strcmp(g_lastNotice, "MMC: device ready, manufacturer 0x15, product \"8GTF4R\", 7456 MiB, sector "
                                "addressing, 8 data lines, HS400 with enhanced strobe, 200000000 Hz") == 0);

    // A host that does not list HS200 still reaches HS400 with enhanced
    // strobe, which needs no tuning.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_host.Limits.Timings &= ~SD_HOST_TIMING_MMC_HS200;
    g_host.Limits.TuningTimings = 0;
    __Setup(&model);
    __ExpectHs400EsSetup(200000000);
    __CheckEvents();
    __ExpectReadyAtHs400Es(&model, 200000000U);

    // A device with high speed at 26 MHz only (DEVICE_TYPE HS_26, HS200 and
    // HS400) follows at 26 MHz. The host gives 25 MHz for it.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    model.ExtCsd[EXT_CARD_TYPE] = 0x51;
    __Setup(&model);
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHs400Es(26000000, 25000000);
    __ExpectBus(200000000, SDBusWidth8, SDBusTimingMmcHs400Es, SDBusPowerOn);
    __CheckEvents();
    __ExpectReadyAtHs400Es(&model, 200000000U);
    printf("MMC HS400 with enhanced strobe passed\n");
}

// HS400 with enhanced strobe is left out, and HS200 runs exactly as on a
// host without it.
static void
__ExpectHs200Instead(
    _In_ enum SDBusWidth width)
{
    __ExpectHs200Setup(width);
    __CheckEvents();
    __ExpectReadyAtHs200(width, 200000000U);
}

static void
TestHs400EsNotChosen(void)
{
    struct DeviceModel model;

    // The device does not list HS400 at 1.8 V (0x57 without bit 6). HS400
    // at 1.2 V is no help.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    model.ExtCsd[EXT_CARD_TYPE] = 0x17 | 0x80;
    __Setup(&model);
    __ExpectHs200Instead(SDBusWidth8);
    assert(model.ExtCsd[EXT_BUS_WIDTH] == 2 && model.ExtCsd[EXT_HS_TIMING] == 0x02);

    // STROBE_SUPPORT is zero: the device has plain HS400 only.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    model.ExtCsd[EXT_STROBE_SUPPORT] = 0;
    __Setup(&model);
    __ExpectHs200Instead(SDBusWidth8);

    // STROBE_SUPPORT holds 1, but at EXT_CSD revision 7 the byte is reserved.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    model.ExtCsd[EXT_REV] = 7;
    __Setup(&model);
    __ExpectHs200Instead(SDBusWidth8);

    // The host does not list the timing.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_host.Limits.Timings &= ~SD_HOST_TIMING_MMC_HS400_ES;
    __Setup(&model);
    __ExpectHs200Instead(SDBusWidth8);

    // The setup options block it, as a slot does after a failure.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .BlockedTimings = SD_HOST_TIMING_MMC_HS400_ES });
    __ExpectHs200Instead(SDBusWidth8);

    // The width part ended at four lines: a host wired for four, and the
    // limit of four lines. HS200 runs on four lines.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1 | SD_HOST_BUS_WIDTH_4;
    __Setup(&model);
    __ExpectHs200Instead(SDBusWidth4);
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .WidthLimit = SDCardWidthLimitFourLines });
    __ExpectHs200Instead(SDBusWidth4);

    // The bus stayed at one line: a host wired for one line, and the limit
    // of one line. HS200 is out too, so high speed runs.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_host.Limits.BusWidths = SD_HOST_BUS_WIDTH_1;
    __Setup(&model);
    __ExpectHighSpeedInstead(SDBusWidth1);
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .WidthLimit = SDCardWidthLimitOneLine });
    __ExpectHighSpeedInstead(SDBusWidth1);

    // The bus signals at 3.3 V: a host that lists both voltages starts at
    // 3.3 V, and setup has no voltage switch. HS200 is out too.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_host.Limits.SignalVoltages = SD_HOST_SIGNAL_330 | SD_HOST_SIGNAL_180;
    g_expectedSignal = SDBusSignal330;
    __Setup(&model);
    __ExpectHighSpeedInstead(SDBusWidth8);
    assert(g_card.Signal == SDBusSignal330);

    // HS400 with enhanced strobe and HS200 both blocked: high speed.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){
        .BlockedTimings = SD_HOST_TIMING_MMC_HS400_ES | SD_HOST_TIMING_MMC_HS200 });
    __ExpectHighSpeedInstead(SDBusWidth8);
    printf("MMC HS400 with enhanced strobe left out passed\n");
}

// Runs a setup at HS400 with enhanced strobe whose command number
// commandNumber fails with status and transportErrors. Commands 11 to 16
// are the HS400 part: CMD6 of HS_TIMING, CMD13, CMD6 of BUS_WIDTH, CMD13,
// CMD6 of HS_TIMING, CMD13.
static void
__SetupHs400EsWithFault(
    _In_ int      commandNumber,
    _In_ oserr_t  status,
    _In_ uint32_t transportErrors)
{
    struct DeviceModel model;

    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    model.FaultAt = commandNumber;
    model.FaultStatus = status;
    model.FaultTransport = transportErrors;
    __Setup(&model);
}

// A setup at HS400 with enhanced strobe that ended with
// SDCardSetupTimingFailed, then the next setup with that timing blocked, as
// the slot runs it: HS200.
static void
__ExpectHs400EsFailureThenHs200(
    _In_ oserr_t     status,
    _In_ const char* stepName)
{
    struct DeviceModel   next;
    SDCardSetupOptions_t options = { 0 };

    __ExpectFailure(SDCardSetupTimingFailed, status, stepName, SDBusTimingMmcHs400Es);
    assert(__CountCommands(21) == 0);
    options.BlockedTimings = SDBusTimingBit(SDCardSetupFailedTiming(&g_card));

    __ResetHs400EsHost();
    __ModelHs400EsDevice(&next);
    __SetupWithOptions(&next, &options);
    __ExpectHs200Instead(SDBusWidth8);
}

static void
TestHs400EsFailures(void)
{
    static const struct {
        int         CommandNumber;
        const char* StepName;
        int         SetBusCount;
    } switches[] = {
        { 11, "CMD6 SWITCH HS_TIMING to HS for HS400", 2 },
        { 13, "CMD6 SWITCH BUS_WIDTH for HS400",       3 },
        { 15, "CMD6 SWITCH HS_TIMING to HS400",        3 },
    }, statuses[] = {
        { 12, "CMD13 after HS_TIMING to HS for HS400", 3 },
        { 14, "CMD13 after BUS_WIDTH for HS400",       3 },
        { 16, "CMD13 after HS_TIMING to HS400",        4 },
    };
    struct DeviceModel model;
    size_t             i;

    // Each CMD6 times out in its busy wait.
    for (i = 0; i < sizeof(switches) / sizeof(switches[0]); i++) {
        __SetupHs400EsWithFault(switches[i].CommandNumber, OS_ETIMEOUT, SD_TRANSPORT_BUSY_TIMEOUT);
        assert(g_setBusCount == switches[i].SetBusCount);
        __ExpectHs400EsFailureThenHs200(OS_ETIMEOUT, switches[i].StepName);
    }

    // Each CMD13 gets no answer, has a CRC error alone, or reports
    // SWITCH_ERROR. Unlike the CMD13 at HS200, a CRC error alone fails.
    for (i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
        __SetupHs400EsWithFault(statuses[i].CommandNumber, OS_ETIMEOUT, SD_TRANSPORT_COMMAND_TIMEOUT);
        assert(g_setBusCount == statuses[i].SetBusCount);
        __ExpectHs400EsFailureThenHs200(OS_ETIMEOUT, statuses[i].StepName);

        __SetupHs400EsWithFault(statuses[i].CommandNumber, OS_EDEVFAULT, SD_TRANSPORT_COMMAND_CRC);
        assert(g_warningLogs == 0);
        __ExpectHs400EsFailureThenHs200(OS_EDEVFAULT, statuses[i].StepName);

        __ResetHs400EsHost();
        __ModelHs400EsDevice(&model);
        model.CardErrorAt = statuses[i].CommandNumber;
        model.CardErrorBits = MMC_R1_SWITCH_ERROR;
        __Setup(&model);
        __ExpectHs400EsFailureThenHs200(OS_EDEVFAULT, statuses[i].StepName);
    }

    // The host fails to follow the device to high speed or to HS400, or to
    // raise the clock to 200 MHz: host failures, as on every SetBus call.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_setBusFailAt = 3;
    g_setBusFailStatus = OS_ETIMEOUT;
    __Setup(&model);
    __ExpectFailure(SDCardSetupHostFailed, OS_ETIMEOUT, "host high speed timing for HS400", SDBusTimingMmcHs400Es);
    assert(__CountCommands(6) == 2);
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_setBusFailAt = 4;
    g_setBusFailStatus = OS_EDEVFAULT;
    __Setup(&model);
    __ExpectFailure(SDCardSetupHostFailed, OS_EDEVFAULT, "host HS400 timing with strobe", SDBusTimingMmcHs400Es);
    assert(__CountCommands(13) == 3);
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_setBusFailAt = 5;
    g_setBusFailStatus = OS_ETIMEOUT;
    __Setup(&model);
    __ExpectFailure(SDCardSetupHostFailed, OS_ETIMEOUT, "data clock", SDBusTimingMmcHs400Es);
    assert(__CountCommands(13) == 4 && __CountCommands(21) == 0);
    printf("MMC HS400 with enhanced strobe failures passed\n");
}

static void
TestHs400EsClockLimits(void)
{
    struct DeviceModel model;

    // A data clock limit of 100 MHz: 50 MHz while the host follows, then
    // 100 MHz.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .DataClockLimitHz = 100000000U });
    __ExpectHs400EsSetup(100000000);
    __CheckEvents();
    __ExpectReadyAtHs400Es(&model, 100000000U);

    // A limit below the high speed clock caps the clock the host follows
    // at too. The host gives exactly 40 MHz (divider 5).
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    __SetupWithOptions(&model, &(SDCardSetupOptions_t){ .DataClockLimitHz = 40000000U });
    __ExpectBusSetup();
    __ExpectIdentification(false);
    __ExpectWidth(SDBusWidth8);
    __ExpectHs400Es(40000000, 40000000);
    __ExpectBus(40000000, SDBusWidth8, SDBusTimingMmcHs400Es, SDBusPowerOn);
    __CheckEvents();
    __ExpectReadyAtHs400Es(&model, 40000000U);

    // The host maximum caps the clock: 150 MHz asked, 100 MHz given.
    __ResetHs400EsHost();
    __ModelHs400EsDevice(&model);
    g_host.Limits.MaximumClockHz = 150000000U;
    __Setup(&model);
    __ExpectHs400EsSetup(150000000);
    __CheckEvents();
    __ExpectReadyAtHs400Es(&model, 100000000U);
    printf("MMC HS400 with enhanced strobe clock limits passed\n");
}

int
main(void)
{
    TestRegisters();
    TestCommandHelpers();
    TestNoDevice();
    TestSectorDevice();
    TestByteDevice();
    TestPowerUp();
    TestUnsupportedDevices();
    TestWidths();
    TestWidthFailures();
    TestHighSpeed();
    TestClockLimits();
    TestPartitionAndCache();
    TestSwitchTimeouts();
    TestErrorMask();
    TestWriteProtectSwitch();
    TestCancel();
    TestControlBuffer();
    TestSetupPrecondition();
    TestBusSetup();
    TestSignal();
    TestZeroClock();
    TestHs200();
    TestHs200NotChosen();
    TestHs200Failures();
    TestHs200StatusCrc();
    TestHs200TuningResponse();
    TestHs200ClockLimits();
    TestHs400Es();
    TestHs400EsNotChosen();
    TestHs400EsFailures();
    TestHs400EsClockLimits();
    printf("MMC setup tests passed\n");
    return 0;
}
