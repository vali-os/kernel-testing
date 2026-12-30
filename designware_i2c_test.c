/**
 * Copyright 2026, Philip Meulengracht
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Host test of the DesignWare I2C driver (modules/serial/i2c/designware) with the shared I2C
 * library. Every call goes through the generated client and server of the I2C contract.
 *
 * The model is a PCI function of an Intel chipset: the LPSS block, the core with its two
 * FIFOs, and one I2C device on the bus. It checks every access. Time is virtual. It only
 * moves while every job waits, so a run is always the same and a time limit costs nothing.
 * Jobs are threads of which one runs at a time, as the jobs of a module do.
 */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ddk/devices/acpi_evaluate.h>
#include <ddk/devices/controller.h>
#include <ddk/devices/resources.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/interrupts/pci.h>
#include <os/syslog.h>
#include <event.h>
#include <gracht/server.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/convert/grants.h>
#include <os/device.h>
#include <os/shm.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>

#include <ctt_driver_service_server.h>
#include <ctt_i2c_service_client.h>
#include <ctt_i2c_service_server.h>

#include "designware-i2c.h"
#include "registers.h"

#define DEVICE_ID     41U
#define RANGE_ID      7U
// Above 4 GiB, so both halves of the address matter.
#define RANGE_BASE    0x4010101000ULL
#define RANGE_LENGTH  0x1000U
#define EVENT_FD      77
#define OTHER_FD      99
#define AIO_HANDLE    5
#define EVENT_HANDLE  0x4242U
#define TARGET        0x2CU
#define TARGET_MEMORY 8192U
#define CLIENT_BUFFER 8192U
#define FIFO_DEPTH    64U
// What the driver logs for the function.
#define NAME          "0:0:21.1"

static int g_serverMarker;

extern oserr_t OnEvent(struct ioset_event* event);

// ---------------------------------------------------------------------------
// The log
// ---------------------------------------------------------------------------

#define MAX_LINES 128

static char g_lines[MAX_LINES][512];
static int  g_lineLevels[MAX_LINES];
static int  g_lineCount;
static int  g_announced;

void
OSSysLogWrite(enum OSSysLogLevel level, const char* format, ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_TRACE) {
        return;
    }
    assert(g_lineCount < MAX_LINES);
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount], sizeof(g_lines[0]), format, arguments);
    va_end(arguments);
    g_lineLevels[g_lineCount] = (int)level;
    g_announced |= level == OSSYSLOGLEVEL_DEBUG && strstr(g_lines[g_lineCount], "first access now") != NULL;
    printf("  log %d: %s\n", (int)level, g_lines[g_lineCount]);
    g_lineCount++;
}

// Counts the lines of a level (-1 is any) with a text in them.
static int
__CountLines(int level, const char* text)
{
    int count = 0;

    for (int i = 0; i < g_lineCount; i++) {
        count += (level < 0 || g_lineLevels[i] == level) && strstr(g_lines[i], text) != NULL;
    }
    return count;
}

static int
__CountProblems(void)
{
    return __CountLines(OSSYSLOGLEVEL_WARNING, "") + __CountLines(OSSYSLOGLEVEL_ERROR, "");
}

// ---------------------------------------------------------------------------
// The function: LPSS block, core and bus
// ---------------------------------------------------------------------------

// The core and the DMA engine are out of reset.
#define RESETS_RELEASED 7U

// 9 bits at 400 kHz, rounded up.
#define BYTE_US 23U

enum BusPhase {
    BusFree,
    // A byte or an address is on the bus until NextUs.
    BusBusy,
    // The FIFO ran empty inside a transfer. The core holds the clock line, or sends a STOP at
    // NextUs.
    BusStarved,
    // The device holds the clock line and never lets go.
    BusStretched
};

static struct {
    uint64_t Now;

    // The LPSS block.
    uint32_t Capabilities;
    uint32_t Resets;
    uint32_t RemapLow;
    uint32_t RemapHigh;
    unsigned ResetCount;

    // The core.
    uint32_t Type;
    uint32_t Version;
    uint32_t Parameters;
    uint32_t Con;
    uint32_t Target;
    uint32_t Mask;
    uint32_t Raw;
    uint32_t AbortSource;
    uint32_t Enable;
    uint32_t Hold;
    uint32_t Counts[4];
    uint32_t TransmitThreshold;
    uint32_t ReceiveThreshold;
    uint32_t Transmit[FIFO_DEPTH];
    uint32_t TransmitCount;
    uint8_t  Receive[FIFO_DEPTH];
    uint32_t ReceiveCount;
    // IC_EMPTYFIFO_HOLD_MASTER_EN.
    int      HoldsWhenEmpty;
    // Every register reads all ones.
    int      Dead;
    int      CountIdentity;

    // The bus.
    enum BusPhase Phase;
    uint64_t      NextUs;
    // The command that is on the bus, and whether its address goes first.
    uint32_t      Command;
    int           SendsAddress;
    int           IsReading;
    int           IsBusy;
    char          Bus[2048];

    // The device.
    uint32_t Pointer;
    uint32_t WriteIndex;
    uint32_t Written;
    int      Absent;
    int      AbsentForReads;
    int      NackAt;
    int      StretchAt;
    uint32_t Moved;
    int      LoseArbitrationAt;
    int      OtherAbortAt;
    // Only a reset of the block frees the core from a stretched clock.
    int      IgnoresDisable;
    // The core stays enabled for this many looks after a disable.
    unsigned DisableLooks;
    // The core sends a STOP on its own while the module works, once this many bytes are
    // through. 0 is off.
    uint32_t StopsInWorkAt;
    // A register that the bus of the CPU refuses to write.
    uint32_t RefusedWrite;

    unsigned Reads;
    unsigned Writes;
    unsigned Transfers;
    unsigned Aborts;
} g_core;

static void
__BusAdd(const char* format, ...)
{
    va_list arguments;
    size_t  used = strlen(g_core.Bus);

    if (used + 32 > sizeof(g_core.Bus)) {
        return;
    }
    va_start(arguments, format);
    vsnprintf(&g_core.Bus[used], sizeof(g_core.Bus) - used, format, arguments);
    va_end(arguments);
}

static uint8_t
__MemoryByte(uint32_t pointer)
{
    return (uint8_t)((pointer % TARGET_MEMORY) * 13U + 7U);
}

// The events of the core. The transmit event follows the fill level.
static uint32_t
__RawEvents(void)
{
    uint32_t raw = g_core.Raw;

    if (g_core.Enable & 1U) {
        raw |= g_core.TransmitCount <= g_core.TransmitThreshold ? DW_EVENT_TRANSMIT_EMPTY : 0;
        raw |= g_core.ReceiveCount > g_core.ReceiveThreshold ? DW_EVENT_RECEIVE_FULL : 0;
        raw |= g_core.Phase == BusStarved && g_core.HoldsWhenEmpty ? DW_EVENT_ON_HOLD : 0;
        // The core has been active. The driver must not take this for work.
        raw |= g_core.IsBusy ? 0x100U : 0;
    }
    return raw;
}

static int
__LineIsActive(void)
{
    return !g_core.Dead && (g_core.Enable & 1U) && (__RawEvents() & g_core.Mask) != 0;
}

static void
__ResetCore(void)
{
    g_core.Con = 0x7FU;
    g_core.Target = 0x55U;
    // Events are on after a reset.
    g_core.Mask = 0x8FFU;
    g_core.Raw = 0;
    g_core.Enable = 0;
    g_core.TransmitCount = 0;
    g_core.ReceiveCount = 0;
    g_core.Phase = BusFree;
    g_core.IsBusy = 0;
}

static void
__StopBus(void)
{
    __BusAdd("P");
    g_core.Phase = BusFree;
    g_core.IsBusy = 0;
    g_core.Raw |= DW_EVENT_STOP;
}

// The core ends the transfer by itself: the FIFOs are emptied and a STOP follows.
static void
__AbortBus(uint32_t source)
{
    g_core.AbortSource = source;
    g_core.Raw |= DW_EVENT_ABORT;
    g_core.TransmitCount = 0;
    __StopBus();
}

// Takes the next command from the transmit FIFO.
static void
__NextCommand(void)
{
    uint32_t command;
    int      isRead;

    if (g_core.TransmitCount == 0) {
        g_core.Phase = BusStarved;
        g_core.NextUs = g_core.Now + 2;
        return;
    }

    command = g_core.Transmit[0];
    g_core.TransmitCount--;
    memmove(&g_core.Transmit[0], &g_core.Transmit[1], g_core.TransmitCount * sizeof(uint32_t));
    isRead = (command & DW_COMMAND_READ) != 0;
    g_core.SendsAddress = !g_core.IsBusy || (command & DW_COMMAND_RESTART) != 0;
    // The direction only changes with a repeated START.
    assert(g_core.SendsAddress || isRead == g_core.IsReading);
    if (g_core.SendsAddress) {
        assert(!(g_core.IsBusy == 0 && (command & DW_COMMAND_RESTART)) && "a repeated START begins a transfer");
        __BusAdd(g_core.IsBusy ? "Sr%02x%c" : "S%02x%c", g_core.Target, isRead ? 'R' : 'W');
        g_core.Transfers += !g_core.IsBusy;
        g_core.WriteIndex = 0;
    }
    g_core.IsBusy = 1;
    g_core.IsReading = isRead;
    g_core.Command = command;
    g_core.Phase = BusBusy;
    g_core.NextUs = g_core.Now + BYTE_US * (g_core.SendsAddress ? 2U : 1U);
}

// The device takes a written byte. The first two set the register that a read begins at.
static void
__DeviceTakes(uint8_t value)
{
    if (g_core.WriteIndex < 2) {
        g_core.Pointer = g_core.WriteIndex == 0 ? value : g_core.Pointer | ((uint32_t)value << 8);
    }
    g_core.WriteIndex++;
    g_core.Written++;
    __BusAdd(" %02x", value);
}

// The byte on the bus is through.
static void
__FinishCommand(void)
{
    int isLast = (g_core.Command & DW_COMMAND_STOP) != 0;

    if (g_core.SendsAddress && (g_core.Absent || (g_core.AbsentForReads && g_core.IsReading) ||
                                g_core.Target != TARGET)) {
        __BusAdd("N");
        __AbortBus(DW_ABORT_ADDRESS_NACK);
        return;
    }
    if (g_core.StretchAt >= 0 && g_core.Moved == (uint32_t)g_core.StretchAt) {
        g_core.Phase = BusStretched;
        return;
    }
    if (g_core.LoseArbitrationAt >= 0 && g_core.Moved == (uint32_t)g_core.LoseArbitrationAt) {
        __AbortBus(DW_ABORT_ARBITRATION_LOST);
        return;
    }
    if (g_core.OtherAbortAt >= 0 && g_core.Moved == (uint32_t)g_core.OtherAbortAt) {
        __AbortBus(0x200U);
        return;
    }

    if (g_core.IsReading) {
        assert(g_core.ReceiveCount < ((g_core.Parameters >> 8) & 0xFFU) + 1U && "the receive FIFO ran over");
        g_core.Receive[g_core.ReceiveCount++] = __MemoryByte(g_core.Pointer++);
        __BusAdd(".");
    } else {
        if (g_core.NackAt >= 0 && g_core.Moved == (uint32_t)g_core.NackAt) {
            __BusAdd("N");
            __AbortBus(DW_ABORT_DATA_NACK);
            return;
        }
        __DeviceTakes((uint8_t)g_core.Command);
    }
    g_core.Moved++;

    if (isLast) {
        assert(g_core.TransmitCount == 0 && "a command follows the STOP");
        __StopBus();
        return;
    }
    __NextCommand();
}

// Lets the core do what is due at the current time.
static void
__StepCore(void)
{
    if (!(g_core.Enable & 1U) || g_core.Resets != RESETS_RELEASED) {
        return;
    }
    if (g_core.Phase == BusFree && g_core.TransmitCount != 0) {
        __NextCommand();
    } else if (g_core.Phase == BusStarved && g_core.TransmitCount != 0) {
        __NextCommand();
    } else if (g_core.Phase == BusStarved && !g_core.HoldsWhenEmpty && g_core.Now >= g_core.NextUs) {
        __StopBus();
    } else if (g_core.Phase == BusBusy && g_core.Now >= g_core.NextUs) {
        __FinishCommand();
    }
}

static uint32_t
__ReadCore(uint32_t offset)
{
    uint32_t value;

    assert(g_core.Resets == RESETS_RELEASED && "the core was read in reset");
    assert(g_core.RemapLow == (uint32_t)RANGE_BASE && g_core.RemapHigh == (uint32_t)(RANGE_BASE >> 32));
    switch (offset) {
        case DW_CON: return g_core.Con;
        case DW_COMMAND:
            assert(g_core.ReceiveCount != 0 && "the empty receive FIFO was read");
            value = g_core.Receive[0];
            g_core.ReceiveCount--;
            memmove(&g_core.Receive[0], &g_core.Receive[1], g_core.ReceiveCount);
            // Bits above the byte have a meaning in newer cores.
            return value | 0x800U;
        case DW_EVENTS: return __RawEvents() & g_core.Mask;
        case DW_EVENT_MASK: return g_core.Mask;
        case DW_RAW_EVENTS: return __RawEvents();
        case DW_CLEAR_ALL: g_core.Raw = 0; g_core.AbortSource = 0; return 0;
        case DW_CLEAR_RECEIVE_UNDER: g_core.Raw &= ~DW_EVENT_RECEIVE_UNDER; return 0;
        case DW_CLEAR_RECEIVE_OVER: g_core.Raw &= ~DW_EVENT_RECEIVE_OVER; return 0;
        case DW_CLEAR_TRANSMIT_OVER: g_core.Raw &= ~DW_EVENT_TRANSMIT_OVER; return 0;
        case DW_CLEAR_ABORT: g_core.Raw &= ~DW_EVENT_ABORT; g_core.AbortSource = 0; return 0;
        case DW_CLEAR_STOP: g_core.Raw &= ~DW_EVENT_STOP; return 0;
        case DW_ENABLE: return g_core.Enable;
        case DW_ENABLE_STATUS:
            if (g_core.IgnoresDisable && g_core.Phase == BusStretched) {
                return 1;
            }
            if (!(g_core.Enable & 1U) && g_core.DisableLooks != 0) {
                g_core.DisableLooks--;
                return 1;
            }
            return g_core.Enable & 1U;
        case DW_STATUS:
            return (g_core.IsBusy ? DW_STATUS_ACTIVE | DW_STATUS_MASTER_ACTIVE : 0) |
                (g_core.Phase == BusStarved && g_core.HoldsWhenEmpty ? DW_STATUS_HOLDS_CLOCK : 0);
        case DW_TRANSMIT_LEVEL: return g_core.TransmitCount;
        case DW_RECEIVE_LEVEL:
            value = g_core.ReceiveCount;
            if (g_core.StopsInWorkAt != 0 && g_core.IsBusy && g_core.Moved >= g_core.StopsInWorkAt) {
                g_core.StopsInWorkAt = 0;
                g_core.TransmitCount = 0;
                __StopBus();
            }
            return value;
        case DW_HOLD: return g_core.Hold;
        case DW_ABORT_SOURCE: return g_core.AbortSource;
        case DW_PARAMETERS: g_core.CountIdentity = 1; return g_core.Parameters;
        case DW_VERSION: return g_core.Version;
        case DW_TYPE: g_core.CountIdentity = 1; return g_core.Type;
        default: break;
    }
    printf("register 0x%x\n", offset);
    assert(!"a register that the driver has no use for was read");
    return 0;
}

static void
__WriteEnable(uint32_t value)
{
    uint32_t old = g_core.Enable;

    if (value & DW_ENABLE_ABORT) {
        // A core that is off ignores the abort.
        assert((old & 1U) && "an abort of a core that is off");
        g_core.Aborts++;
        if (g_core.IgnoresDisable && g_core.Phase == BusStretched) {
            g_core.Enable = value;
            return;
        }
        g_core.Enable = value & 1U;
        g_core.TransmitCount = 0;
        if (g_core.IsBusy) {
            __StopBus();
        }
        return;
    }

    g_core.Enable = value;
    if (!(value & 1U)) {
        // A core that is disabled while it holds the clock line keeps holding it.
        assert(!(g_core.Phase == BusStarved && g_core.HoldsWhenEmpty) && "disabled while the core holds the clock");
        if (!(g_core.IgnoresDisable && g_core.Phase == BusStretched)) {
            g_core.TransmitCount = 0;
            g_core.ReceiveCount = 0;
            if (g_core.IsBusy) {
                __BusAdd("!");
            }
            g_core.IsBusy = 0;
            g_core.Phase = BusFree;
        }
    }
}

static void
__WriteCore(uint32_t offset, uint32_t value)
{
    int isOff = !(g_core.Enable & 1U);

    assert(g_core.Resets == RESETS_RELEASED && g_core.CountIdentity && "written before the core was identified");
    assert(g_core.Type == DW_TYPE_DESIGNWARE);
    switch (offset) {
        case DW_CON: assert(isOff); g_core.Con = value; return;
        case DW_TARGET:
            assert(isOff && "the target was written while the core is enabled");
            g_core.Target = value;
            return;
        case DW_COMMAND:
            assert(g_core.TransmitCount < ((g_core.Parameters >> 16) & 0xFFU) + 1U && "the transmit FIFO ran over");
            g_core.Transmit[g_core.TransmitCount++] = value;
            return;
        case DW_STANDARD_HIGH: assert(isOff); g_core.Counts[0] = value; return;
        case DW_STANDARD_LOW: assert(isOff); g_core.Counts[1] = value; return;
        case DW_FAST_HIGH: assert(isOff); g_core.Counts[2] = value; return;
        case DW_FAST_LOW: assert(isOff); g_core.Counts[3] = value; return;
        case DW_EVENT_MASK: g_core.Mask = value; return;
        case DW_RECEIVE_THRESHOLD: g_core.ReceiveThreshold = value; return;
        case DW_TRANSMIT_THRESHOLD: g_core.TransmitThreshold = value; return;
        case DW_ENABLE: __WriteEnable(value); return;
        case DW_HOLD:
            assert(isOff && g_core.Version >= DW_HOLD_VERSION && "an old core has no hold register");
            g_core.Hold = value;
            return;
        default: break;
    }
    printf("register 0x%x\n", offset);
    assert(!"a register that the driver has no use for was written");
}

static uint32_t
__ReadRegister(uint32_t offset)
{
    if (g_core.Dead) {
        return 0xFFFFFFFFU;
    }
    if (offset < 0x200U) {
        return __ReadCore(offset);
    }
    assert(offset == LPSS_CAPABILITIES);
    return g_core.Capabilities;
}

static void
__WriteRegister(uint32_t offset, uint32_t value)
{
    if (g_core.Dead) {
        return;
    }
    if (offset < 0x200U) {
        __WriteCore(offset, value);
        return;
    }
    assert(LPSS_CAPABILITIES_TYPE(g_core.Capabilities) == 0 && "a block of another type was written");
    switch (offset) {
        case LPSS_RESETS:
            assert(value == 0 || value == RESETS_RELEASED);
            // The release follows the reset.
            assert(value == 0 || g_core.Resets == 0);
            if (value == 0) {
                g_core.ResetCount++;
                g_core.RemapLow = 0;
                g_core.RemapHigh = 0;
                __ResetCore();
            }
            g_core.Resets = value;
            return;
        case LPSS_REMAP_LOW: g_core.RemapLow = value; return;
        case LPSS_REMAP_HIGH: g_core.RemapHigh = value; return;
        default: assert(!"a register of the LPSS block that the driver has no use for was written");
    }
}

// ---------------------------------------------------------------------------
// Jobs, and the time that moves while all of them wait
// ---------------------------------------------------------------------------

enum WaitKind {
    WaitNothing,
    WaitMutex,
    WaitCondition,
    WaitTime,
    WaitSignal,
    WaitJob,
    JobIsFree
};

#define MAX_JOBS    16
#define MAX_MUTEXES 8

struct Job {
    enum WaitKind Wait;
    const void*   Object;
    uint64_t      Until;
    int           IsWoken;
    int           IsDone;
    void        (*Entry)(void*);
    void*         Argument;
    pthread_t     Thread;
};

static pthread_mutex_t g_world = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_turn = PTHREAD_COND_INITIALIZER;
static struct Job      g_jobs[MAX_JOBS];
static int             g_current;
static __thread int    t_job;

static struct {
    const void* Mutex;
    int         Owner;
} g_mutexes[MAX_MUTEXES];

// The interrupt.
static DeviceIo_t*        g_range;
static int                g_isMapped;
static InterruptHandler_t g_handler;
static DeviceIo_t*        g_handlerIo;
static uintptr_t          g_handlerMemory;
static int                g_isReserved;
static int                g_isEnabled;
static int                g_isLost;
static unsigned           g_handled;
static unsigned           g_handledTotal;
static int                g_eventCounter;
static int                g_isSignaled;
static uint64_t           g_signalUs;
static uint64_t           g_loopLatencyUs;
static int                g_isRunning = 1;
static int                g_isDescriptorOpen;
// The job that runs the start of the controller, and whether a stop has begun.
static int                g_startJob = -1;
static int                g_isStopping;

static int*
__MutexOwner(const void* mutex)
{
    for (int i = 0; i < MAX_MUTEXES; i++) {
        if (g_mutexes[i].Mutex == mutex) {
            return &g_mutexes[i].Owner;
        }
    }
    assert(!"a mutex that was not set up");
    return NULL;
}

static int
__IsReady(const struct Job* job)
{
    switch (job->Wait) {
        case WaitNothing: return 1;
        case WaitMutex: return *__MutexOwner(job->Object) < 0;
        case WaitCondition: return job->IsWoken || g_core.Now >= job->Until;
        case WaitTime: return g_core.Now >= job->Until;
        case WaitSignal: return !g_isRunning || (g_isSignaled && g_core.Now >= g_signalUs + g_loopLatencyUs);
        case WaitJob: return ((const struct Job*)job->Object)->IsDone;
        default: return 0;
    }
}

static size_t
__HandlerRead(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    assert(ioSpace == g_handlerIo && length == 4 && offset < DESIGNWARE_REGISTERS_END);
    // Reading any other register of the core could clear what the module still needs.
    assert(offset == DW_ENABLE || offset == DW_EVENTS || offset == DW_EVENT_MASK);
    return __ReadRegister((uint32_t)offset);
}

static unsigned g_handlerWrites;

static oserr_t
__HandlerWrite(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    assert(ioSpace == g_handlerIo && length == 4 && offset == DW_EVENT_MASK && value == 0);
    g_handlerWrites++;
    __WriteRegister((uint32_t)offset, (uint32_t)value);
    return OS_EOK;
}

static oserr_t
__HandlerSignal(uuid_t handle)
{
    assert(handle == EVENT_HANDLE);
    g_eventCounter = 1;
    if (!g_isSignaled) {
        g_isSignaled = 1;
        g_signalUs = g_core.Now;
    }
    return OS_EINCOMPLETE;
}

static irqstatus_t
__CallHandler(void)
{
    InterruptFunctionTable_t functions = {
        .ReadIoSpace = __HandlerRead, .WriteIoSpace = __HandlerWrite, .EventSignal = __HandlerSignal
    };
    InterruptResourceTable_t resources = { 0 };

    resources.HandleResource = EVENT_HANDLE;
    resources.IoResources[0] = g_handlerIo;
    resources.MemoryResources[0].Address = g_handlerMemory;
    return g_handler(&functions, &resources);
}

// The interrupt controller. The line is shared: after every step the handler is also called
// for an interrupt of another function, which it must leave alone.
static void
__DeliverInterrupts(void)
{
    unsigned writes;

    if (!g_isEnabled) {
        return;
    }
    if (__LineIsActive()) {
        if (g_isLost) {
            return;
        }
        assert(__CallHandler() == IRQSTATUS_HANDLED);
        g_handled++;
        // A level line that stays active would interrupt without end.
        assert(!__LineIsActive());
    }
    writes = g_handlerWrites;
    assert(__CallHandler() == IRQSTATUS_NOT_HANDLED && "the interrupt of another function was taken");
    assert(g_handlerWrites == writes);
}

// Moves the time to the next thing that happens.
static void
__PassTime(void)
{
    uint64_t next = g_core.Now + 1000000U;

    for (int i = 0; i < MAX_JOBS; i++) {
        if ((g_jobs[i].Wait == WaitCondition || g_jobs[i].Wait == WaitTime) && g_jobs[i].Until < next) {
            next = g_jobs[i].Until;
        }
        if (g_jobs[i].Wait == WaitSignal && g_isSignaled && g_signalUs + g_loopLatencyUs < next) {
            next = g_signalUs + g_loopLatencyUs;
        }
    }
    if ((g_core.Phase == BusBusy || g_core.Phase == BusStarved) && g_core.NextUs < next) {
        next = g_core.NextUs;
    }
    if (next <= g_core.Now) {
        next = g_core.Now + 1;
    }
    g_core.Now = next;
    assert(g_core.Now < 3600000000ULL && "nothing happens any more");
}

// Lets the other jobs run until this one can go on.
static void
__Block(enum WaitKind kind, const void* object, uint64_t until)
{
    struct Job* self = &g_jobs[t_job];

    self->Wait = kind;
    self->Object = object;
    self->Until = until;
    self->IsWoken = 0;
    for (;;) {
        int next = -1;

        __StepCore();
        __DeliverInterrupts();
        for (int i = 1; i <= MAX_JOBS && next < 0; i++) {
            int candidate = (t_job + i) % MAX_JOBS;

            next = !g_jobs[candidate].IsDone && __IsReady(&g_jobs[candidate]) ? candidate : -1;
        }
        if (next < 0) {
            __PassTime();
            continue;
        }
        if (next != t_job) {
            g_current = next;
            pthread_cond_broadcast(&g_turn);
            while (g_current != t_job) {
                pthread_cond_wait(&g_turn, &g_world);
            }
        }
        if (__IsReady(self)) {
            self->Wait = WaitNothing;
            return;
        }
    }
}

static void*
__JobMain(void* argument)
{
    struct Job* self = argument;

    t_job = (int)(self - &g_jobs[0]);
    pthread_mutex_lock(&g_world);
    while (g_current != t_job) {
        pthread_cond_wait(&g_turn, &g_world);
    }
    self->Wait = WaitNothing;
    self->Entry(self->Argument);
    self->IsDone = 1;

    // The turn goes to a job that can run. The first job waits for this one, or later will.
    for (;;) {
        for (int i = 0; i < MAX_JOBS; i++) {
            if (!g_jobs[i].IsDone && __IsReady(&g_jobs[i])) {
                g_current = i;
                pthread_cond_broadcast(&g_turn);
                pthread_mutex_unlock(&g_world);
                return NULL;
            }
        }
        __PassTime();
        __StepCore();
        __DeliverInterrupts();
    }
}

static struct Job*
__StartJob(void (*entry)(void*), void* argument)
{
    for (int i = 1; i < MAX_JOBS; i++) {
        if (g_jobs[i].IsDone || g_jobs[i].Wait == JobIsFree) {
            g_jobs[i] = (struct Job) { .Wait = WaitNothing, .Entry = entry, .Argument = argument };
            assert(pthread_create(&g_jobs[i].Thread, NULL, __JobMain, &g_jobs[i]) == 0);
            assert(pthread_detach(g_jobs[i].Thread) == 0);
            return &g_jobs[i];
        }
    }
    assert(!"too many jobs");
    return NULL;
}

static void
__SleepUs(uint64_t microseconds)
{
    __Block(WaitTime, NULL, g_core.Now + microseconds);
}

// The event loop of the module.
static void
__EventLoop(void* argument)
{
    struct ioset_event event = { .events = IOSETSYN };

    (void)argument;
    while (1) {
        __Block(WaitSignal, NULL, 0);
        if (!g_isRunning) {
            return;
        }
        g_isSignaled = 0;
        event.data.iod = EVENT_FD;
        // An event that is not taken goes to gracht.
        assert(OnEvent(&event) == OS_EOK && "an interrupt event was handed to gracht");
        event.data.iod = OTHER_FD;
        assert(OnEvent(&event) == OS_ENOENT);
    }
}

void
usched_mtx_init(struct usched_mtx* mutex, int type)
{
    assert(type == USCHED_MUTEX_PLAIN);
    for (int i = 0; i < MAX_MUTEXES; i++) {
        if (g_mutexes[i].Mutex == NULL) {
            g_mutexes[i].Mutex = mutex;
            g_mutexes[i].Owner = -1;
            return;
        }
    }
    assert(!"too many mutexes");
}

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    int* owner = __MutexOwner(mutex);

    assert(*owner != t_job && "a job took a mutex twice");
    if (*owner >= 0) {
        __Block(WaitMutex, mutex, 0);
    }
    assert(*owner < 0);
    *owner = t_job;
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    int* owner = __MutexOwner(mutex);

    assert(*owner == t_job);
    *owner = -1;
}

void usched_cnd_init(struct usched_cnd* condition) { (void)condition; }

int
usched_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* until)
{
    int isWoken;

    usched_mtx_unlock(mutex);
    __Block(WaitCondition, condition, (uint64_t)until->tv_sec * 1000000U + (uint64_t)until->tv_nsec / 1000U);
    isWoken = g_jobs[t_job].IsWoken;
    usched_mtx_lock(mutex);
    if (!isWoken) {
        errno = ETIME;
        return -1;
    }
    return 0;
}

void
usched_cnd_notify_all(struct usched_cnd* condition)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        if (g_jobs[i].Wait == WaitCondition && g_jobs[i].Object == condition) {
            g_jobs[i].IsWoken = 1;
        }
    }
}

int
usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    uint64_t end = g_core.Now + microseconds;

    until->tv_sec = (time_t)(end / 1000000U);
    until->tv_nsec = (long)(end % 1000000U) * 1000L;
    return 0;
}

int
usched_job_sleep_us(uint64_t duration)
{
    __SleepUs(duration);
    return 0;
}

// ---------------------------------------------------------------------------
// deviced and libddk
// ---------------------------------------------------------------------------

static struct {
    int      IsPrepared;
    unsigned Prepares;
    unsigned Stops;
    unsigned Enables;
    unsigned Disables;
    oserr_t  EnableStatus;
    oserr_t  InterruptStatus;
    size_t   Length;
    // The timing method: its status, and the integers of its package.
    const char* Method;
    oserr_t     MethodStatus;
    uint32_t    MethodCount;
    uint64_t    MethodValues[4];
    unsigned    Evaluations;
    // Calls to deviced take this long.
    uint64_t    AnswerUs;
    // The answer to a stop of the device.
    oserr_t     StopStatus;
    void      (*OnEnable)(void);
} g_deviced;

// The answer of deviced comes through the event loop of the module, which takes the lock of
// the driver for every interrupt. A job that waits for it with a lock held would hang.
static void
__AskDeviced(void)
{
    for (int i = 0; i < MAX_MUTEXES; i++) {
        assert((g_mutexes[i].Mutex == NULL || g_mutexes[i].Owner != t_job) && "deviced was asked with a lock held");
    }
    __SleepUs(g_deviced.AnswerUs);
}

size_t
DeviceIoRead(DeviceIo_t* ioSpace, size_t offset, size_t length)
{
    assert(ioSpace == g_range && g_isMapped && length == 4 && offset % 4 == 0 && offset < DESIGNWARE_REGISTERS_END);
    assert(g_announced && "a register was read before the line that names the device");
    g_core.Reads++;
    return __ReadRegister((uint32_t)offset);
}

oserr_t
DeviceIoWrite(DeviceIo_t* ioSpace, size_t offset, size_t value, size_t length)
{
    assert(ioSpace == g_range && g_isMapped && length == 4 && offset % 4 == 0 && offset < DESIGNWARE_REGISTERS_END);
    if (offset == g_core.RefusedWrite) {
        return OS_EINVALPARAMS;
    }
    g_core.Writes++;
    __WriteRegister((uint32_t)offset, (uint32_t)value);
    __StepCore();
    return OS_EOK;
}

oserr_t
DeviceIoAcquire(DeviceIo_t* ioSpace)
{
    assert(ioSpace->Id == RANGE_ID && !g_isMapped && g_deviced.IsPrepared);
    g_range = ioSpace;
    g_isMapped = 1;
    return OS_EOK;
}

oserr_t
DeviceIoRelease(DeviceIo_t* ioSpace)
{
    assert(ioSpace == g_range && g_isMapped && !g_isReserved && "BAR0 went before the interrupt");
    g_isMapped = 0;
    return OS_EOK;
}

oserr_t
DeviceSetStage(uuid_t device, enum DeviceStage stage)
{
    assert(device == DEVICE_ID);
    __AskDeviced();
    assert(stage != DeviceStart && "the driver has no DMA");
    if (stage == DevicePrepare) {
        g_deviced.IsPrepared = 1;
        g_deviced.Prepares++;
        return OS_EOK;
    }
    assert(!g_isReserved && !g_isMapped);
    assert((g_startJob < 0 || g_startJob == t_job) && "the device was stopped while its start ran");
    // deviced refuses to stop a device that still works as a controller.
    assert(g_deviced.Enables == g_deviced.Disables);
    if (g_deviced.StopStatus != OS_EOK) {
        return g_deviced.StopStatus;
    }
    g_deviced.IsPrepared = 0;
    g_deviced.Stops++;
    return OS_EOK;
}

oserr_t
DeviceGetResources(uuid_t device, struct DeviceResources* resources)
{
    assert(device == DEVICE_ID);
    __AskDeviced();
    memset(resources, 0, sizeof(*resources));
    // BAR0 is not the first resource.
    resources->Count = 2;
    resources->Registers[0].Id = RANGE_ID + 1U;
    resources->Registers[0].Type = DeviceIoMemoryBased;
    resources->Registers[0].Access.Memory.Length = 0x100000U;
    resources->Registers[1].Id = RANGE_ID;
    resources->Registers[1].Type = DeviceIoMemoryBased;
    resources->Registers[1].Access.Memory.PhysicalBase = RANGE_BASE;
    resources->Registers[1].Access.Memory.Length = g_deviced.Length;
    return OS_EOK;
}

oserr_t
OSDeviceIOCtl(uuid_t device, enum OSIOCtlRequest type, void* buffer, size_t length)
{
    struct DeviceAcpiEvaluateRequest* request = buffer;
    DeviceAcpiCall_t                  answer;

    assert(device == DEVICE_ID && type == OSIOCTLREQUEST_ACPI_EVALUATE && length == sizeof(*request));
    assert(!memcmp(request->Name, g_deviced.Method, 4) && request->Count == 0);
    g_deviced.Evaluations++;
    __AskDeviced();
    if (g_deviced.MethodStatus != OS_EOK) {
        return g_deviced.MethodStatus;
    }

    assert(DeviceAcpiCallInitialize(&answer, g_deviced.Method) == OS_EOK);
    assert(DeviceAcpiCallAddPackage(&answer, g_deviced.MethodCount) == OS_EOK);
    for (uint32_t i = 0; i < g_deviced.MethodCount; i++) {
        assert(DeviceAcpiCallAddInteger(&answer, g_deviced.MethodValues[i]) == OS_EOK);
    }
    request->Count = answer.Request.Count;
    request->Length = answer.Request.Length;
    memcpy(request->Data, answer.Request.Data, answer.Request.Length);
    return OS_EOK;
}

oserr_t
DeviceControllerEnable(uuid_t device, uint32_t kinds)
{
    assert(device == DEVICE_ID && kinds == DEVICE_CONTROLLER_I2C && g_deviced.IsPrepared);
    // The core is ready, its events are off and its interrupt is delivered.
    assert(g_isEnabled && (g_core.Enable & 1U) == 0 && g_core.Mask == 0);
    assert(!g_isStopping && "deviced was told of a controller that stops");
    __AskDeviced();
    if (g_deviced.EnableStatus != OS_EOK) {
        return g_deviced.EnableStatus;
    }
    g_deviced.Enables++;
    if (g_deviced.OnEnable != NULL) {
        g_deviced.OnEnable();
    }
    return OS_EOK;
}

oserr_t
DeviceControllerDisable(uuid_t device, uint32_t kinds)
{
    assert(device == DEVICE_ID && kinds == DEVICE_CONTROLLER_I2C && g_deviced.Disables < g_deviced.Enables);
    __AskDeviced();
    g_deviced.Disables++;
    return OS_EOK;
}

void
DeviceInterruptInitialize(DeviceInterrupt_t* interrupt, Device_t* device)
{
    assert(device->Id == DEVICE_ID && device->Length == sizeof(BusDevice_t));
    memset(interrupt, 0, sizeof(*interrupt));
}

oserr_t
DeviceInterruptAllocatePci(DeviceInterrupt_t* interrupt, uint32_t min, uint32_t optimal, unsigned int modes,
                           uint32_t* count)
{
    (void)interrupt;
    assert(min == 1 && optimal == 1 && modes == INTERRUPT_STRATEGY_INTx && !g_isReserved);
    __AskDeviced();
    g_isReserved = 1;
    *count = 1;
    return OS_EOK;
}

oserr_t
DeviceInterruptSetDescriptor(DeviceInterrupt_t* interrupt, uint32_t index, int descriptor)
{
    (void)interrupt;
    assert(g_isReserved && index == 0 && descriptor == EVENT_FD);
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(DeviceInterrupt_t* interrupt, uint32_t index, InterruptHandler_t handler)
{
    (void)interrupt;
    assert(g_isReserved && index == 0);
    g_handler = handler;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddIoResource(DeviceInterrupt_t* interrupt, uint32_t index, DeviceIo_t* ioSpace)
{
    (void)interrupt;
    assert(index == 0 && ioSpace == g_range);
    g_handlerIo = ioSpace;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddMemoryResource(DeviceInterrupt_t* interrupt, uint32_t index, uintptr_t address, size_t length,
                                 unsigned int flags)
{
    (void)interrupt;
    assert(index == 0 && address != 0 && length == sizeof(DesignwareInterruptShared_t) && flags == 0);
    g_handlerMemory = address;
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    assert(g_isReserved && g_handler != NULL && g_handlerIo != NULL && g_handlerMemory != 0);
    __AskDeviced();
    if (g_deviced.InterruptStatus != OS_EOK) {
        return g_deviced.InterruptStatus;
    }
    assert(!__LineIsActive());
    g_isEnabled = 1;
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    // The controller kind goes first, and the events are off.
    assert(g_deviced.Enables == g_deviced.Disables && !__LineIsActive());
    // An event that was signaled before is handled while the line is given back.
    if (g_isEnabled) {
        (void)__HandlerSignal(EVENT_HANDLE);
    }
    __AskDeviced();
    g_isEnabled = 0;
    g_isReserved = 0;
    g_handler = NULL;
    g_isSignaled = 0;
    return OS_EOK;
}

int
eventd(unsigned int initialValue, unsigned int flags)
{
    assert(initialValue == 0 && flags == EVT_RESET_EVENT && !g_isDescriptorOpen);
    g_isDescriptorOpen = 1;
    return EVENT_FD;
}

int
DesignwareTestIoctl(int iod, unsigned long request, ...)
{
    va_list arguments;
    int*    value;

    assert(iod == EVENT_FD && g_isDescriptorOpen);
    va_start(arguments, request);
    value = va_arg(arguments, int*);
    va_end(arguments);
    if (request == FIONREAD) {
        *value = g_eventCounter;
    } else {
        assert(request == FIONBIO && *value == 1);
    }
    return 0;
}

int
DesignwareTestRead(int iod, void* buffer, unsigned int length)
{
    assert(iod == EVENT_FD && g_isDescriptorOpen && length == sizeof(unsigned int) && g_eventCounter != 0);
    *(unsigned int*)buffer = (unsigned int)g_eventCounter;
    g_eventCounter = 0;
    return (int)length;
}

int
DesignwareTestClose(int iod)
{
    assert(iod == EVENT_FD && g_isDescriptorOpen && !g_isReserved);
    g_isDescriptorOpen = 0;
    return 0;
}

int
ioset_ctrl(int setIod, int op, int iod, struct ioset_event* event)
{
    assert(setIod == AIO_HANDLE && iod == EVENT_FD && event->data.iod == iod && event->events == IOSETSYN);
    (void)op;
    return 0;
}

gracht_server_t*
__crt_get_module_server(void)
{
    return (gracht_server_t*)&g_serverMarker;
}

gracht_handle_t
gracht_server_get_aio_handle(gracht_server_t* server)
{
    assert(server == (gracht_server_t*)&g_serverMarker);
    return AIO_HANDLE;
}

int
gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol)
{
    assert(server == (gracht_server_t*)&g_serverMarker);
    assert(protocol == &ctt_i2c_server_protocol || protocol == &ctt_driver_server_protocol);
    return 0;
}

void spinlock_init(spinlock_t* lock) { (void)lock; }
void spinlock_acquire(spinlock_t* lock) { (void)lock; }
void spinlock_release(spinlock_t* lock) { (void)lock; }

// ---------------------------------------------------------------------------
// Shared memory fakes: the client's buffer is per thread
// ---------------------------------------------------------------------------

static __thread uint8_t t_client[CLIENT_BUFFER];
static __thread int     t_mappings;

oserr_t
SHMAttachToken(
    _In_  const GrantToken_t* token,
    _Out_ OSHandle_t*         handleOut)
{
    assert(token->Options.ResourceType == GrantTokenResourceTypeSHM);
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = 0x5150;
    return OS_EOK;
}

oserr_t
SHMMap(
    _In_ OSHandle_t*  handle,
    _In_ size_t       offset,
    _In_ size_t       length,
    _In_ unsigned int flags)
{
    assert(handle->ID == 0x5150 && offset + length <= CLIENT_BUFFER);
    assert(flags == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    handle->Payload = &t_client[offset];
    t_mappings++;
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    assert(handle->Payload != NULL);
    return handle->Payload;
}

void
OSHandleDestroy(
    _In_ struct OSHandle* handle)
{
    assert(handle->ID == 0x5150 && handle->Payload != NULL);
    t_mappings--;
    memset(handle, 0, sizeof(*handle));
}

// ---------------------------------------------------------------------------
// The gracht client and server, per thread
// ---------------------------------------------------------------------------

static __thread char     t_request[GRACHT_DEFAULT_MESSAGE_SIZE];
static __thread uint32_t t_requestLength;
static __thread char     t_response[GRACHT_DEFAULT_MESSAGE_SIZE];
static __thread uint32_t t_responseLength;
// The credentials the kernel puts on the calls of this thread. All zero is a
// message without credentials.
static __thread struct gracht_security_context t_security;

// As Vali's gracht runtime: no context for a message without credentials.
const struct gracht_security_context*
gracht_server_get_security_context(
    _In_ const struct gracht_message* request)
{
    if (request == NULL || request->security.source == GRACHT_SECURITY_NONE ||
        request->security.principal == 0) {
        return NULL;
    }
    return &request->security;
}

int
gracht_client_get_buffer(
    _In_  gracht_client_t* client,
    _Out_ gracht_buffer_t* buffer)
{
    (void)client;
    memset(t_request, 0, sizeof(t_request));
    // A client's message, header included, is at most this long.
    *buffer = (gracht_buffer_t) { .data = t_request, .limit = sizeof(t_request) };
    return 0;
}

int
gracht_client_invoke(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ gracht_buffer_t*               buffer)
{
    (void)client;
    (void)context;
    if (buffer->error) {
        return -1;
    }
    t_requestLength = buffer->index;
    return 0;
}

int
gracht_client_get_status_buffer(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ gracht_buffer_t*               buffer)
{
    (void)client;
    (void)context;
    (void)buffer;
    assert(!"not used");
    return -1;
}

int
gracht_client_status_finalize(
    _In_ gracht_client_t*      client,
    _In_ struct gracht_buffer* buffer)
{
    (void)client;
    (void)buffer;
    assert(!"not used");
    return -1;
}

int
gracht_server_get_buffer(
    _In_  gracht_server_t* server,
    _Out_ gracht_buffer_t* buffer)
{
    (void)server;
    memset(t_response, 0, sizeof(t_response));
    *buffer = (gracht_buffer_t) { .data = t_response, .limit = sizeof(t_response) };
    return 0;
}

int
gracht_server_respond(
    _In_ struct gracht_message* message,
    _In_ gracht_buffer_t*       buffer)
{
    (void)message;
    assert(buffer->error == 0);
    t_responseLength = buffer->index;
    return 0;
}

// The answers to deviced's protocol request (main.c) go out as events.
static atomic_int g_protocolEvents;

int
gracht_server_send_event(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t    client,
    _In_ gracht_buffer_t* buffer,
    _In_ unsigned int     flags)
{
    (void)client;
    (void)flags;
    assert(server == (gracht_server_t*)&g_serverMarker && buffer->error == 0);
    assert(memmem(buffer->data, buffer->index, "i2c", 3) != NULL);
    atomic_fetch_add(&g_protocolEvents, 1);
    return 0;
}

int
gracht_server_broadcast_event(
    _In_ gracht_server_t* server,
    _In_ gracht_buffer_t* buffer,
    _In_ unsigned int     flags)
{
    (void)server;
    (void)buffer;
    (void)flags;
    assert(!"the driver answers the protocol request of one client");
    return -1;
}

// The module runtime answers the stop and remove_device requests of the driver
// contract.
void
ctt_driver_stop_invocation(
    _In_ struct gracht_message* message)
{
    (void)message;
    assert(!"not used");
}

void
ctt_driver_remove_device_invocation(
    _In_ struct gracht_message* message,
    _In_ const uuid_t           deviceId,
    _In_ const unsigned int     reason)
{
    (void)message;
    (void)deviceId;
    (void)reason;
    assert(!"not used");
}

// ---------------------------------------------------------------------------
// Calls
// ---------------------------------------------------------------------------

struct Answer {
    oserr_t             Result;
    enum ctt_i2c_status Status;
    uint32_t            Completed;
    uint32_t            Written;
    uint32_t            Read;
};

// Describes the first bytes of this thread's client buffer for a call.
static void
__DescribeBuffer(
    _In_  uint32_t                 length,
    _Out_ struct sys_shm_transfer* wire)
{
    SHMTransfer_t transfer = {
        .Token = {
            .Version = GRANT_TOKEN_VERSION,
            .ControlHandleID = 0x1234,
            .ExportGlobalHandleID = 0x1234,
            .Options = {
                .ResourceType = GrantTokenResourceTypeSHM,
                .Data.SHM.Length = CLIENT_BUFFER,
                .TargetGlobalHandleID = UUID_INVALID,
                .Scope = GrantTokenScopeRead | GrantTokenScopeWrite,
                .TargetType = GrantTokenTargetTypeAny
            }
        },
        .RangeMode = SHMTransferRangeSubrange,
        .RelativeOffset = 0,
        .RequestedLength = length
    };

    memset(wire, 0, sizeof(*wire));
    if (length != 0) {
        assert(__ToSysSHMTransfer(&transfer, wire) == OS_EOK);
    }
}

// Sends the encoded request of this thread through the generated server to
// the driver, and decodes the answer. function is the number of the call.
static struct Answer
__Dispatch(
    _In_ uint8_t function)
{
    struct gracht_message message = { .server = (gracht_server_t*)&g_serverMarker, .security = t_security };
    gracht_buffer_t       buffer;
    struct Answer         answer = { 0 };
    uint32_t              i;
    void (*dispatch)(struct gracht_message*, gracht_buffer_t*) = NULL;

    assert(t_requestLength <= GRACHT_DEFAULT_MESSAGE_SIZE);
    for (i = 0; i < ctt_i2c_server_protocol.num_functions; i++) {
        if (ctt_i2c_server_protocol.functions[i].id == function) {
            dispatch = ctt_i2c_server_protocol.functions[i].address;
        }
    }
    assert(dispatch != NULL);

    t_responseLength = 0;
    buffer = (gracht_buffer_t) { .data = t_request, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = t_requestLength };
    dispatch(&message, &buffer);

    // The answer: the header, then result, status, completed (only for a
    // list), written and read.
    assert(t_responseLength == GRACHT_MESSAGE_HEADER_SIZE + (function == SERVICE_CTT_I2C_TRANSFER_LIST_ID ? 20U : 16U));
    buffer = (gracht_buffer_t) { .data = t_response, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = t_responseLength };
    answer.Result = deserialize_oserr_t(&buffer);
    answer.Status = (enum ctt_i2c_status)deserialize_int(&buffer);
    if (function == SERVICE_CTT_I2C_TRANSFER_LIST_ID) {
        answer.Completed = deserialize_uint32(&buffer);
    }
    answer.Written = deserialize_uint32(&buffer);
    answer.Read = deserialize_uint32(&buffer);
    assert(buffer.error == 0);
    // Every mapping of the read buffer is gone when the answer is sent.
    assert(t_mappings == 0);
    return answer;
}

// One transfer call, through the generated client and server.
static struct Answer
__Call(
    _In_ uint16_t       address,
    _In_ const uint8_t* writeData,
    _In_ uint32_t       writeLength,
    _In_ uint32_t       readLength,
    _In_ uint32_t       bufferLength)
{
    struct gracht_message_context context;
    struct sys_shm_transfer       wire;

    __DescribeBuffer(bufferLength, &wire);
    memset(t_client, 0xEE, sizeof(t_client));
    assert(ctt_i2c_transfer(NULL, &context, DEVICE_ID, address, writeData, writeLength,
                            readLength, &wire) == 0);
    return __Dispatch(SERVICE_CTT_I2C_TRANSFER_ID);
}

#define WRITE_TO(a, n)  { .address = (a), .direction = CTT_I2C_DIRECTION_WRITE, .length = (n) }
#define READ_FROM(a, n) { .address = (a), .direction = CTT_I2C_DIRECTION_READ, .length = (n) }

// One transfer_list call to a device.
static struct Answer
__CallListOn(
    _In_ uuid_t                        device,
    _In_ const struct ctt_i2c_message* messages,
    _In_ uint32_t                      count,
    _In_ const uint8_t*                writeData,
    _In_ uint32_t                      writeLength,
    _In_ uint32_t                      bufferLength)
{
    struct gracht_message_context context;
    struct sys_shm_transfer       wire;

    __DescribeBuffer(bufferLength, &wire);
    memset(t_client, 0xEE, sizeof(t_client));
    assert(ctt_i2c_transfer_list(NULL, &context, device, messages, count, writeData, writeLength, &wire) == 0);
    return __Dispatch(SERVICE_CTT_I2C_TRANSFER_LIST_ID);
}

static struct Answer
__CallList(
    _In_ const struct ctt_i2c_message* messages,
    _In_ uint32_t                      count,
    _In_ const uint8_t*                writeData,
    _In_ uint32_t                      writeLength,
    _In_ uint32_t                      bufferLength)
{
    return __CallListOn(DEVICE_ID, messages, count, writeData, writeLength, bufferLength);
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

#define FAST_HIGH 191U
#define FAST_LOW  345U
#define FAST_HOLD 0x10032U

static void
__ResetWorld(void)
{
    uint64_t now = g_core.Now;

    memset(&g_core, 0, sizeof(g_core));
    g_core.Now = now;
    // The function as firmware left it: another reset state, no DMA engine.
    g_core.Capabilities = 0x100U;
    g_core.Type = DW_TYPE_DESIGNWARE;
    g_core.Version = 0x3132312AU;
    g_core.Parameters = ((FIFO_DEPTH - 1U) << 16) | ((FIFO_DEPTH - 1U) << 8) | 0xEEU;
    g_core.NackAt = -1;
    g_core.StretchAt = -1;
    g_core.LoseArbitrationAt = -1;
    g_core.OtherAbortAt = -1;
    g_core.RefusedWrite = 0xFFFFFFFFU;
    g_core.HoldsWhenEmpty = 1;

    memset(&g_deviced, 0, sizeof(g_deviced));
    g_deviced.Length = RANGE_LENGTH;
    g_deviced.Method = "FMCN";
    g_deviced.MethodStatus = OS_ENOENT;
    g_deviced.AnswerUs = 50;

    g_lineCount = 0;
    g_announced = 0;
    g_isLost = 0;
    g_loopLatencyUs = 5;
    g_handledTotal += g_handled;
    g_handled = 0;
}

static void
__RegisterDevice(void* argument)
{
    BusDevice_t* device = calloc(1, sizeof(BusDevice_t));

    (void)argument;
    device->Base.Id = DEVICE_ID;
    device->Base.Kind = DeviceDescriptionBus;
    device->Base.Length = sizeof(BusDevice_t);
    device->IoSpaces[0].Id = RANGE_ID;
    device->Type = BusTypePci;
    device->Slot = 21;
    device->Function = 1;
    g_startJob = t_job;
    DesignwareControllerRegister(device);
    g_startJob = -1;
}

static void
__Start(void)
{
    __RegisterDevice(NULL);
    assert(DesignwareControllerWaitReady(DEVICE_ID));
}

// Nothing is held after a stop or a failed start.
static void
__CheckReleased(void)
{
    assert(!DesignwareControllerWaitReady(DEVICE_ID));
    assert(!g_isMapped && !g_isReserved && !g_isDescriptorOpen && !g_deviced.IsPrepared);
    assert(g_deviced.Prepares == 1 && g_deviced.Stops == 1 && g_deviced.Enables == g_deviced.Disables);
}

static void
__Stop(void)
{
    DesignwareControllersReleaseAll();
    __CheckReleased();
    assert((g_core.Enable & 1U) == 0 && g_core.Mask == 0);
}

static void
__ExpectBus(const char* expected)
{
    if (strcmp(g_core.Bus, expected) != 0) {
        printf("  bus:      %s\n  expected: %s\n", g_core.Bus, expected);
        assert(!"the bus differs");
    }
    g_core.Bus[0] = '\0';
}

static void
__CheckRead(uint32_t offset, uint32_t pointer, uint32_t length)
{
    for (uint32_t i = 0; i < length; i++) {
        assert(t_client[offset + i] == __MemoryByte(pointer + i));
    }
}

// Writes a register number and reads bytes behind it.
static struct Answer
__ReadTarget(uint32_t pointer, uint32_t length)
{
    const uint8_t data[2] = { (uint8_t)pointer, (uint8_t)(pointer >> 8) };

    return __Call(TARGET, data, 2, length, length);
}

// The core is off and quiet between transfers.
static void
__CheckIdle(void)
{
    assert((g_core.Enable & 1U) == 0 && g_core.Mask == 0 && g_core.Phase == BusFree);
}

static void
__ExpectAnswer(struct Answer answer, enum ctt_i2c_status status, uint32_t written, uint32_t read)
{
    if (answer.Result != OS_EOK || answer.Status != status || answer.Written != written || answer.Read != read) {
        printf("  answer: result %u status %u written %u read %u completed %u\n", answer.Result, answer.Status,
               answer.Written, answer.Read, answer.Completed);
        assert(!"the answer differs");
    }
}

// The numbers of the registers and their bits, taken from drivers/i2c/busses/
// i2c-designware-core.h and drivers/mfd/intel-lpss.c of Linux v6.12. The model uses the names
// of registers.h, so a wrong number there would not show in it.
static const struct {
    uint32_t Value;
    uint32_t Linux;
} g_numbers[] = {
    { DW_CON, 0x0U }, // DW_IC_CON
    { DW_TARGET, 0x4U }, // DW_IC_TAR
    { DW_COMMAND, 0x10U }, // DW_IC_DATA_CMD
    { DW_STANDARD_HIGH, 0x14U }, // DW_IC_SS_SCL_HCNT
    { DW_STANDARD_LOW, 0x18U }, // DW_IC_SS_SCL_LCNT
    { DW_FAST_HIGH, 0x1CU }, // DW_IC_FS_SCL_HCNT
    { DW_FAST_LOW, 0x20U }, // DW_IC_FS_SCL_LCNT
    { DW_EVENTS, 0x2CU }, // DW_IC_INTR_STAT
    { DW_EVENT_MASK, 0x30U }, // DW_IC_INTR_MASK
    { DW_RAW_EVENTS, 0x34U }, // DW_IC_RAW_INTR_STAT
    { DW_RECEIVE_THRESHOLD, 0x38U }, // DW_IC_RX_TL
    { DW_TRANSMIT_THRESHOLD, 0x3CU }, // DW_IC_TX_TL
    { DW_CLEAR_ALL, 0x40U }, // DW_IC_CLR_INTR
    { DW_CLEAR_RECEIVE_UNDER, 0x44U }, // DW_IC_CLR_RX_UNDER
    { DW_CLEAR_RECEIVE_OVER, 0x48U }, // DW_IC_CLR_RX_OVER
    { DW_CLEAR_TRANSMIT_OVER, 0x4CU }, // DW_IC_CLR_TX_OVER
    { DW_CLEAR_ABORT, 0x54U }, // DW_IC_CLR_TX_ABRT
    { DW_CLEAR_STOP, 0x60U }, // DW_IC_CLR_STOP_DET
    { DW_ENABLE, 0x6CU }, // DW_IC_ENABLE
    { DW_STATUS, 0x70U }, // DW_IC_STATUS
    { DW_TRANSMIT_LEVEL, 0x74U }, // DW_IC_TXFLR
    { DW_RECEIVE_LEVEL, 0x78U }, // DW_IC_RXFLR
    { DW_HOLD, 0x7CU }, // DW_IC_SDA_HOLD
    { DW_ABORT_SOURCE, 0x80U }, // DW_IC_TX_ABRT_SOURCE
    { DW_ENABLE_STATUS, 0x9CU }, // DW_IC_ENABLE_STATUS
    { DW_PARAMETERS, 0xF4U }, // DW_IC_COMP_PARAM_1
    { DW_VERSION, 0xF8U }, // DW_IC_COMP_VERSION
    { DW_TYPE, 0xFCU }, // DW_IC_COMP_TYPE
    { DW_CON_MASTER, 0x1U }, // DW_IC_CON_MASTER
    { DW_CON_SPEED_STANDARD, 0x2U }, // DW_IC_CON_SPEED_STD
    { DW_CON_SPEED_FAST, 0x4U }, // DW_IC_CON_SPEED_FAST
    { DW_CON_RESTART, 0x20U }, // DW_IC_CON_RESTART_EN
    { DW_CON_SLAVE_OFF, 0x40U }, // DW_IC_CON_SLAVE_DISABLE
    { DW_CON_BUS_CLEAR, 0x800U }, // DW_IC_CON_BUS_CLEAR_CTRL
    { DW_EVENT_RECEIVE_UNDER, 0x1U }, // DW_IC_INTR_RX_UNDER
    { DW_EVENT_RECEIVE_OVER, 0x2U }, // DW_IC_INTR_RX_OVER
    { DW_EVENT_RECEIVE_FULL, 0x4U }, // DW_IC_INTR_RX_FULL
    { DW_EVENT_TRANSMIT_OVER, 0x8U }, // DW_IC_INTR_TX_OVER
    { DW_EVENT_TRANSMIT_EMPTY, 0x10U }, // DW_IC_INTR_TX_EMPTY
    { DW_EVENT_ABORT, 0x40U }, // DW_IC_INTR_TX_ABRT
    { DW_EVENT_STOP, 0x200U }, // DW_IC_INTR_STOP_DET
    { DW_EVENT_ON_HOLD, 0x2000U }, // DW_IC_INTR_MST_ON_HOLD
    { DW_STATUS_ACTIVE, 0x1U }, // DW_IC_STATUS_ACTIVITY
    { DW_STATUS_MASTER_ACTIVE, 0x20U }, // DW_IC_STATUS_MASTER_ACTIVITY
    { DW_STATUS_HOLDS_CLOCK, 0x80U }, // DW_IC_STATUS_MASTER_HOLD_TX_FIFO_EMPTY
    { DW_ENABLE_ON, 0x1U }, // DW_IC_ENABLE_ENABLE
    { DW_ENABLE_ABORT, 0x2U }, // DW_IC_ENABLE_ABORT
    { DW_HOLD_RECEIVE_MASK, 0xFF0000U }, // DW_IC_SDA_HOLD_RX_MASK
    { DW_HOLD_VERSION, 0x3131312AU }, // DW_IC_SDA_HOLD_MIN_VERS
    { DW_TYPE_DESIGNWARE, 0x44570140U }, // DW_IC_COMP_TYPE_VALUE
    { DW_ABORT_ADDRESS_NACK, 0x1U }, // ABRT_7B_ADDR_NOACK
    { DW_ABORT_DATA_NACK, 0x8U }, // ABRT_TXDATA_NOACK
    { DW_ABORT_ARBITRATION_LOST, 0x1000U }, // DW_IC_TX_ARB_LOST
    { DW_COMMAND_READ, 0x100U }, { DW_COMMAND_STOP, 0x200U }, { DW_COMMAND_RESTART, 0x400U },
    { LPSS_RESETS, 0x204U }, { LPSS_RESETS_RELEASE, 0x7U }, { LPSS_REMAP_LOW, 0x240U }, { LPSS_REMAP_HIGH, 0x244U },
    { LPSS_CAPABILITIES, 0x2FCU }
};

static void
__TestNumbers(void)
{
    for (size_t i = 0; i < sizeof(g_numbers) / sizeof(g_numbers[0]); i++) {
        if (g_numbers[i].Value != g_numbers[i].Linux) {
            printf("number %zu is 0x%x and not 0x%x\n", i, g_numbers[i].Value, g_numbers[i].Linux);
            assert(!"a number of registers.h differs from Linux");
        }
    }
}

static void
__TestStart(void)
{
    const char* line = "designware-i2c: " NAME " LPSS 0x100, core 0x44570140 version 0x3132312a, FIFO 64/64, 400 kHz, "
        "computed: high 191, low 345, hold 0x32";

    __ResetWorld();
    __Start();
    assert(g_core.ResetCount == 1 && g_core.RemapLow == (uint32_t)RANGE_BASE && g_core.RemapHigh == 0x40U);
    // Controller mode, fast, repeated START, the target side off.
    assert(g_core.Con == 0x65U && g_core.TransmitThreshold == 32 && g_core.ReceiveThreshold == 0);
    assert(g_core.Counts[2] == FAST_HIGH && g_core.Counts[3] == FAST_LOW && g_core.Hold == FAST_HOLD);
    assert(g_core.Counts[0] == 0 && g_core.Counts[1] == 0);
    __CheckIdle();
    // One line before the first access and one after the setup.
    assert(g_lineCount == 2 && !strcmp(g_lines[0], "designware-i2c: " NAME " registers at 0x4010101000, first access now"));
    assert(!strcmp(g_lines[1], line) && g_lineLevels[1] == OSSYSLOGLEVEL_DEBUG);
    assert(g_deviced.Enables == 1 && g_core.Transfers == 0);
    __Stop();

    // An old core has no hold register.
    __ResetWorld();
    g_core.Version = DW_HOLD_VERSION - 1U;
    __Start();
    assert(g_core.Hold == 0);
    __Stop();
}

// Functions that the driver gives up. None of them is a controller for deviced.
static void
__TestRefusedFunctions(void)
{
    static const char* noAnswer = "does not answer, register 0x2fc reads 0xffffffff";

    // Nothing is written to a function that does not answer or that is no I2C controller.
    __ResetWorld();
    g_core.Dead = 1;
    __RegisterDevice(NULL);
    __CheckReleased();
    assert(g_core.Writes == 0 && __CountProblems() == 1 && __CountLines(OSSYSLOGLEVEL_ERROR, noAnswer) == 1);

    __ResetWorld();
    g_core.Capabilities = 0x120U;
    __RegisterDevice(NULL);
    __CheckReleased();
    assert(g_core.Writes == 0 && __CountProblems() == 1);

    // A core of another type, one that reads all ones, and a FIFO of one entry. The model
    // checks that no register of the core is written.
    for (int i = 0; i < 3; i++) {
        __ResetWorld();
        if (i == 0) {
            g_core.Type = 0x44570141U;
        } else if (i == 1) {
            g_core.Type = 0xFFFFFFFFU;
        } else {
            g_core.Parameters = 0x3F00U;
        }
        __RegisterDevice(NULL);
        __CheckReleased();
        assert(g_core.Writes == 4 && __CountProblems() == 1 && g_deviced.Enables == 0);
        assert(__CountLines(OSSYSLOGLEVEL_ERROR, "register 0xfc reads 0xffffffff") == (i == 1));
    }

    // BAR0 is too short.
    __ResetWorld();
    g_deviced.Length = 0x200U;
    __RegisterDevice(NULL);
    __CheckReleased();
    assert(g_core.Reads == 0 && __CountProblems() == 1);
}

// Steps of the start that deviced refuses.
static void
__TestRefusedStart(void)
{
    __ResetWorld();
    g_deviced.EnableStatus = OS_EEXISTS;
    __RegisterDevice(NULL);
    __CheckReleased();
    assert(__CountProblems() == 1);

    __ResetWorld();
    g_deviced.InterruptStatus = OS_EBUSY;
    __RegisterDevice(NULL);
    __CheckReleased();
    assert(__CountProblems() == 1 && g_deviced.Enables == 0);

    // A write that the bus of the CPU refuses.
    __ResetWorld();
    g_core.RefusedWrite = DW_FAST_LOW;
    __RegisterDevice(NULL);
    __CheckReleased();
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "writing register 0x20 failed") == 1);
}

static struct Answer g_enableAnswer;

static void
__CallWhileEnabling(void)
{
    g_enableAnswer = __ReadTarget(0x20, 4);
}

// A client that hears of the controller from deviced finds it served at once.
static void
__TestServedAtEnable(void)
{
    __ResetWorld();
    g_deviced.OnEnable = __CallWhileEnabling;
    __Start();
    __ExpectAnswer(g_enableAnswer, CTT_I2C_STATUS_SUCCESS, 2, 4);
    __Stop();
}

static void
__ExpectTiming(uint32_t high, uint32_t low, uint32_t hold, int lines, const char* source)
{
    __Start();
    assert(g_core.Counts[2] == high && g_core.Counts[3] == low && g_core.Hold == hold);
    // One line before the first access, one after the setup, and one for an unusable method.
    assert(g_lineCount == lines && g_deviced.Evaluations == 1);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, source) == 1);
    __Stop();
}

static void
__TestTiming(void)
{
    static const oserr_t failures[] = { OS_ENOTSUPPORTED, OS_EDEVFAULT, OS_ETIMEOUT, OS_EBUSY };
    DesignwareTiming_t   timing;

    DesignwareTimingCompute(DESIGNWARE_SPEED_STANDARD, &timing);
    assert(timing.High == 926 && timing.Low == 1079 && timing.Hold == 50 && DesignwareSpeedHz(timing.Speed) == 100000);
    DesignwareTimingCompute(DESIGNWARE_SPEED_FAST, &timing);
    assert(timing.High == FAST_HIGH && timing.Low == FAST_LOW && timing.Hold == 50);

    // Firmware gives all three.
    __ResetWorld();
    g_deviced.MethodStatus = OS_EOK;
    g_deviced.MethodCount = 3;
    memcpy(g_deviced.MethodValues, (uint64_t[]) { 0x88, 0x10A, 0x1E }, 3 * sizeof(uint64_t));
    __ExpectTiming(0x88, 0x10A, 0x1001E, 2, "FMCN: high 136, low 266, hold 0x1e");

    // A count of 0: both are computed. The hold time is used on its own, also with its
    // receive part.
    __ResetWorld();
    g_deviced.MethodStatus = OS_EOK;
    g_deviced.MethodCount = 3;
    memcpy(g_deviced.MethodValues, (uint64_t[]) { 0, 0x10A, 0x2001E }, 3 * sizeof(uint64_t));
    __ExpectTiming(FAST_HIGH, FAST_LOW, 0x2001E, 2, "computed: high 191");
    __ResetWorld();
    g_deviced.MethodStatus = OS_EOK;
    g_deviced.MethodCount = 3;
    memcpy(g_deviced.MethodValues, (uint64_t[]) { 0x88, 0x10A, 0 }, 3 * sizeof(uint64_t));
    __ExpectTiming(0x88, 0x10A, FAST_HOLD, 2, "FMCN: high 136");

    // Packages of another form: two and four integers, and values that don't fit.
    for (int i = 0; i < 6; i++) {
        __ResetWorld();
        g_deviced.MethodStatus = OS_EOK;
        g_deviced.MethodCount = i == 0 ? 2 : i == 1 ? 4 : 3;
        memcpy(g_deviced.MethodValues, (uint64_t[]) { 0x88, 0x10A, 0x1E, 1 }, 4 * sizeof(uint64_t));
        if (i == 2) {
            g_deviced.MethodValues[0] = 0x10088;
        } else if (i == 3) {
            g_deviced.MethodValues[1] = 0x1010A;
        } else if (i == 4) {
            g_deviced.MethodValues[2] = 0x100001E;
        } else if (i == 5) {
            g_deviced.MethodValues[1] = 0x10000010AULL;
        }
        __ExpectTiming(FAST_HIGH, FAST_LOW, FAST_HOLD, 3, "FMCN gave no usable timing");
    }
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        __ResetWorld();
        g_deviced.MethodStatus = failures[i];
        __ExpectTiming(FAST_HIGH, FAST_LOW, FAST_HOLD, 3, "FMCN gave no usable timing");
    }

    // The other speed has a method, counts and registers of its own. Nothing on the machine
    // selects it, so it is asked for directly.
    __ResetWorld();
    g_deviced.Method = "SSCN";
    g_deviced.MethodStatus = OS_EOK;
    g_deviced.MethodCount = 3;
    memcpy(g_deviced.MethodValues, (uint64_t[]) { 0x300, 0x400, 0x1E }, 3 * sizeof(uint64_t));
    assert(DesignwareTimingQuery(DEVICE_ID, NAME, DESIGNWARE_SPEED_STANDARD, &timing) == OS_EOK);
    assert(timing.High == 0x300 && timing.Low == 0x400 && timing.Hold == 0x1E);
    {
        DeviceIo_t         io = { .Id = RANGE_ID, .Type = DeviceIoMemoryBased };
        DesignwareEngine_t engine = { .Name = NAME, .Registers = &io, .Timing = timing };

        io.Access.Memory.PhysicalBase = RANGE_BASE;
        g_range = &io;
        g_isMapped = 1;
        g_announced = 1;
        assert(DesignwareEngineSetUp(&engine) == OS_EOK);
        assert(g_core.Con == 0x63U && g_core.Counts[0] == 0x300 && g_core.Counts[1] == 0x400);
        assert(g_core.Counts[2] == 0 && g_core.Counts[3] == 0);
        g_isMapped = 0;
    }
}

static void
__TestTransfers(void)
{
    static const uint8_t           bytes[4] = { 0x11, 0x22, 0x33, 0x44 };
    static const struct ctt_i2c_message list[] = {
        WRITE_TO(TARGET, 2), WRITE_TO(TARGET, 1), READ_FROM(TARGET, 3), WRITE_TO(TARGET, 1), READ_FROM(TARGET, 2)
    };
    struct Answer answer;

    __ResetWorld();
    __Start();

    // A register read, a write and a read alone.
    answer = __ReadTarget(0x120, 5);
    __ExpectAnswer(answer, CTT_I2C_STATUS_SUCCESS, 2, 5);
    __CheckRead(0, 0x120, 5);
    __ExpectBus("S2cW 20 01Sr2cR.....P");
    __CheckIdle();
    // The first one fills the FIFO. Then each byte and the STOP may give one.
    assert(g_handled <= 7);
    __SleepUs(100);
    assert(g_eventCounter == 0 && !g_isSignaled);
    __ExpectAnswer(__Call(TARGET, bytes, 4, 0, 0), CTT_I2C_STATUS_SUCCESS, 4, 0);
    __ExpectBus("S2cW 11 22 33 44P");
    __ExpectAnswer(__Call(TARGET, NULL, 0, 1, 1), CTT_I2C_STATUS_SUCCESS, 0, 1);
    __ExpectBus("S2cR.P");

    // A list: a repeated START before every message, one STOP at the end.
    answer = __CallList(list, 5, bytes, 4, 5);
    __ExpectAnswer(answer, CTT_I2C_STATUS_SUCCESS, 4, 5);
    assert(answer.Completed == 5);
    __ExpectBus("S2cW 11 22Sr2cW 33Sr2cR...Sr2cW 44Sr2cR..P");
    assert(__CountProblems() == 0 && g_lineCount == 2);
    __Stop();
}

// Messages far longer than the FIFOs, on both kinds of core, and FIFOs of other sizes. The
// model stops the test when a FIFO runs over.
static void
__TestLongMessages(void)
{
    static uint8_t data[1024];
    static const struct ctt_i2c_message list[] = { READ_FROM(TARGET, 300), WRITE_TO(TARGET, 300), READ_FROM(TARGET, 200) };
    struct Answer  answer;

    for (uint32_t i = 0; i < sizeof(data); i++) {
        data[i] = (uint8_t)(i * 7U);
    }
    for (int i = 0; i < 4; i++) {
        __ResetWorld();
        g_core.HoldsWhenEmpty = i % 2;
        if (i >= 2) {
            // 16 entries to send and 8 to receive.
            g_core.Parameters = 0x000F0700U;
        }
        __Start();
        assert(g_core.TransmitThreshold == (i >= 2 ? 8U : 32U));
        if (i == 3) {
            // Late enough for the receive FIFO to be full at times.
            g_loopLatencyUs = 400;
        }
        answer = __ReadTarget(0x100, 4096);
        __ExpectAnswer(answer, CTT_I2C_STATUS_SUCCESS, 2, 4096);
        __CheckRead(0, 0x100, 4096);
        // At most one interrupt for a byte that came in.
        assert(g_handled <= 4096 + 100);
        g_core.Written = 0;
        __ExpectAnswer(__Call(TARGET, data, 1024, 0, 0), CTT_I2C_STATUS_SUCCESS, 1024, 0);
        assert(g_core.Written == 1024 && g_core.Transfers == 2);
        answer = __CallList(list, 3, data, 300, 500);
        __ExpectAnswer(answer, CTT_I2C_STATUS_SUCCESS, 300, 500);
        __CheckRead(300, 0x700, 200);
        assert(__CountProblems() == 0);
        __Stop();
    }
}

// The module does not come in time and the transmit FIFO runs empty.
static void
__TestStarvedCore(void)
{
    struct Answer answer;

    // A core that holds the clock line goes on.
    __ResetWorld();
    __Start();
    g_loopLatencyUs = 3000;
    answer = __ReadTarget(0, 600);
    __ExpectAnswer(answer, CTT_I2C_STATUS_SUCCESS, 2, 600);
    __CheckRead(0, 0, 600);
    __Stop();

    // One that sends a STOP has ended the transfer. The bytes that came are the client's, and
    // no command may start a new transfer.
    __ResetWorld();
    g_core.HoldsWhenEmpty = 0;
    __Start();
    g_loopLatencyUs = 3000;
    answer = __ReadTarget(0, 600);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_BUS_ERROR && answer.Written == 2);
    assert(answer.Read != 0 && answer.Read < 600 && g_core.Transfers == 1);
    __CheckRead(0, 0, answer.Read);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "address 0x2c: the controller ended the transfer early, its FIFO may "
                        "have run empty") == 1);
    __CheckIdle();
    // The same with a write, and only one line.
    {
        static const uint8_t data[200] = { 0 };

        answer = __Call(TARGET, data, 200, 0, 0);
        assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_BUS_ERROR && answer.Written == 0);
        assert(__CountProblems() == 1);
        // The STOP comes while the module does its work. What it adds then would go out as a
        // transfer of its own.
        g_loopLatencyUs = 5;
        g_core.Moved = 0;
        g_core.Transfers = 0;
        g_core.StopsInWorkAt = 20;
        answer = __Call(TARGET, data, 200, 0, 0);
        __ExpectAnswer(answer, CTT_I2C_STATUS_BUS_ERROR, 0, 0);
        assert(g_core.Transfers == 1);
    }
    __ExpectAnswer(__ReadTarget(0, 600), CTT_I2C_STATUS_SUCCESS, 2, 600);
    __Stop();
}

static void
__TestFailures(void)
{
    static const uint8_t           bytes[4] = { 1, 2, 3, 4 };
    static const struct ctt_i2c_message list[] = {
        WRITE_TO(TARGET, 1), READ_FROM(TARGET, 2), WRITE_TO(TARGET, 2), READ_FROM(TARGET, 4)
    };
    struct Answer answer;

    __ResetWorld();
    __Start();
    g_core.Absent = 1;
    __ExpectAnswer(__ReadTarget(0, 4), CTT_I2C_STATUS_ADDRESS_NACK, 0, 0);
    __ExpectAnswer(__ReadTarget(0, 4), CTT_I2C_STATUS_ADDRESS_NACK, 0, 0);
    assert(__CountProblems() == 0 && __CountLines(OSSYSLOGLEVEL_DEBUG, "no answer to the address (NACK)") == 1);
    __CheckIdle();
    // The device answers the write and not the read. The core does not say which one failed,
    // so the write is not counted.
    g_core.Absent = 0;
    g_core.AbsentForReads = 1;
    __ExpectAnswer(__ReadTarget(0, 4), CTT_I2C_STATUS_ADDRESS_NACK, 0, 0);
    g_core.AbsentForReads = 0;

    g_core.Moved = 0;
    g_core.NackAt = 1;
    __ExpectAnswer(__Call(TARGET, bytes, 4, 0, 0), CTT_I2C_STATUS_DATA_NACK, 0, 0);
    // In a list the failed message is the third. The byte of the first read proves that the
    // first two messages ended.
    g_core.Moved = 0;
    g_core.NackAt = 4;
    answer = __CallList(list, 4, bytes, 3, 6);
    __ExpectAnswer(answer, CTT_I2C_STATUS_DATA_NACK, 1, 2);
    assert(answer.Completed == 2);
    // Here the first read fails after one byte, which only proves the write before it.
    g_core.NackAt = -1;
    g_core.Moved = 0;
    g_core.OtherAbortAt = 2;
    g_loopLatencyUs = 0;
    answer = __CallList(list, 4, bytes, 3, 6);
    __ExpectAnswer(answer, CTT_I2C_STATUS_BUS_ERROR, 1, 1);
    assert(answer.Completed == 1);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "the controller ended the transfer (abort source 0x200)") == 1);
    g_loopLatencyUs = 5;
    g_core.OtherAbortAt = -1;

    g_core.Moved = 0;
    g_core.LoseArbitrationAt = 3;
    __ExpectAnswer(__Call(TARGET, bytes, 4, 0, 0), CTT_I2C_STATUS_ARBITRATION_LOST, 0, 0);
    g_core.LoseArbitrationAt = -1;

    // None of them needs a new setup.
    assert(g_core.ResetCount == 1 && g_core.Aborts == 0);
    g_core.Bus[0] = '\0';
    __ExpectAnswer(__ReadTarget(0, 4), CTT_I2C_STATUS_SUCCESS, 2, 4);
    __Stop();
}

static void
__RaiseFifoError(void* argument)
{
    __SleepUs(400);
    g_core.Raw |= *(uint32_t*)argument;
}

static void
__TestFifoErrors(void)
{
    uint32_t errors[] = { DW_EVENT_RECEIVE_UNDER, DW_EVENT_RECEIVE_OVER, DW_EVENT_TRANSMIT_OVER };

    for (int i = 0; i < 3; i++) {
        struct Job*   job;
        struct Answer answer;

        __ResetWorld();
        __Start();
        job = __StartJob(__RaiseFifoError, &errors[i]);
        answer = __ReadTarget(0, 200);
        assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_BUS_ERROR && answer.Read < 200);
        assert(__CountLines(OSSYSLOGLEVEL_WARNING, "a FIFO ran over or was read while empty") == 1);
        __Block(WaitJob, job, 0);
        assert(!(g_core.Raw & errors[i]));
        __ExpectAnswer(__ReadTarget(0, 200), CTT_I2C_STATUS_SUCCESS, 2, 200);
        __Stop();
    }
}

// Another function raises the shared line while the core is off, but its events were left on
// and one of them is still pending. The interrupt is not ours.
static void
__TestInterruptWhileDisabled(void)
{
    unsigned writes;

    __ResetWorld();
    __Start();
    __CheckIdle();
    writes = g_handlerWrites;
    g_eventCounter = 0;
    g_core.Mask = DW_EVENT_STOP | DW_EVENT_ABORT;
    g_core.Raw = DW_EVENT_STOP;
    assert(__ReadRegister(DW_EVENTS) == DW_EVENT_STOP);
    assert(__CallHandler() == IRQSTATUS_NOT_HANDLED && "a disabled core took the interrupt of another function");
    assert(g_handlerWrites == writes && g_core.Mask == (DW_EVENT_STOP | DW_EVENT_ABORT));
    assert(g_eventCounter == 0 && !g_isSignaled);

    // The same events are ours while the core is on.
    g_core.Enable = DW_ENABLE_ON;
    assert(__CallHandler() == IRQSTATUS_HANDLED && g_handlerWrites == writes + 1U && g_eventCounter == 1);
    g_core.Enable = 0;
    g_core.Raw = 0;
    __SleepUs(100);
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);
    __Stop();
}

// Runs a call and gives the virtual time it took.
static uint64_t
__TimeCall(uint32_t readLength, struct Answer* answer)
{
    uint64_t start = g_core.Now;

    *answer = __ReadTarget(0, readLength);
    return g_core.Now - start;
}

static void
__TestTimeouts(void)
{
    I2CTransfer_t transfer = { .Count = 1 };
    struct Answer answer;
    uint64_t      took;
    unsigned      resets;

    // A device that holds the clock line for good. The core is aborted and set up again.
    __ResetWorld();
    __Start();
    g_core.StretchAt = 4;
    took = __TimeCall(8, &answer);
    assert(answer.Result == OS_EOK && answer.Status == CTT_I2C_STATUS_TIMEOUT && answer.Written == 2 && answer.Read == 2);
    assert(took >= 1000000U && took < 1030000U && g_core.Aborts == 1 && g_core.ResetCount == 1);
    assert(g_core.Counts[2] == FAST_HIGH && g_core.Con == 0x65U);
    __CheckIdle();
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "address 0x2c: timed out (limit 1000 ms, raw events 0x1") == 1);
    g_core.Moved = 0;
    (void)__TimeCall(8, &answer);
    assert(answer.Status == CTT_I2C_STATUS_TIMEOUT && __CountProblems() == 1);
    g_core.StretchAt = -1;
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);

    // The core can't be disabled while the clock line is held. A reset of the block helps.
    g_core.IgnoresDisable = 1;
    g_core.StretchAt = 4;
    g_core.Moved = 0;
    resets = g_core.ResetCount;
    (void)__TimeCall(8, &answer);
    assert(answer.Status == CTT_I2C_STATUS_TIMEOUT && g_core.ResetCount == resets + 1);
    assert(g_core.RemapHigh == 0x40U && g_core.Counts[2] == FAST_HIGH);
    g_core.StretchAt = -1;
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);
    __Stop();

    // No interrupt arrives. The line shows events that the mask lets through.
    __ResetWorld();
    __Start();
    g_isLost = 1;
    (void)__TimeCall(8, &answer);
    assert(answer.Status == CTT_I2C_STATUS_TIMEOUT && answer.Written == 0);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "raw events 0x10, mask 0x254, status 0x0)") == 1);
    g_isLost = 0;
    __Stop();

    // The bus of another controller that never becomes free.
    __ResetWorld();
    __Start();
    g_core.IsBusy = 1;
    took = __TimeCall(8, &answer);
    assert(answer.Status == CTT_I2C_STATUS_TIMEOUT && took >= 20000U && took < 60000U && g_core.Transfers == 0);
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);
    __Stop();

    // The limit: one second, or the sum of what the contract gives each message.
    transfer.Messages[0].Length = 1;
    assert(DesignwareTransferLimitUs(&transfer, 400000U) == 1000000U);
    transfer.Messages[0].Length = 4096;
    assert(DesignwareTransferLimitUs(&transfer, 400000U) == 1000000U);
    assert(DesignwareTransferLimitUs(&transfer, 100000U) == 3686400U);
    transfer.Count = 8;
    for (int i = 1; i < 8; i++) {
        transfer.Messages[i].Length = 32;
    }
    assert(DesignwareTransferLimitUs(&transfer, 400000U) == 921600U + 7U * 300000U);
}

// A function that stops answering in the middle of a transfer. It gets no more transfers.
static void
__Vanish(void* argument)
{
    (void)argument;
    __SleepUs(300);
    g_core.Dead = 1;
}

static void
__TestVanished(void)
{
    struct Answer answer;
    struct Job*   job;
    unsigned      reads;

    __ResetWorld();
    __Start();
    job = __StartJob(__Vanish, NULL);
    answer = __ReadTarget(0, 200);
    __Block(WaitJob, job, 0);
    assert(answer.Status == CTT_I2C_STATUS_TIMEOUT || answer.Result == OS_EDEVFAULT);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "its transfers are refused from now on") == 1);
    reads = g_core.Reads;
    answer = __ReadTarget(0, 200);
    assert(answer.Result == OS_EDEVFAULT && g_core.Reads == reads);
    DesignwareControllersReleaseAll();
    __CheckReleased();
}

// What the core can't do is refused before anything is written.
static void
__TestRefusedLists(void)
{
    static const uint8_t           bytes[4] = { 0 };
    static const struct ctt_i2c_message list[] = { WRITE_TO(0x30, 1), WRITE_TO(0x50, 1), READ_FROM(0x50, 4) };
    static const struct ctt_i2c_message last[] = { WRITE_TO(TARGET, 1), WRITE_TO(TARGET, 1), READ_FROM(0x50, 4) };
    struct Answer answer;
    unsigned      writes;

    __ResetWorld();
    __Start();
    writes = g_core.Writes;
    answer = __CallList(list, 3, bytes, 2, 4);
    assert(answer.Result == OS_ENOTSUPPORTED && answer.Completed == 0);
    answer = __CallList(last, 3, bytes, 2, 4);
    assert(answer.Result == OS_ENOTSUPPORTED);
    assert(g_core.Writes == writes && g_core.Transfers == 0);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "refuses a transfer to more than one address") == 1);
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);
    __Stop();
}

static void
__KeepCoreOn(void* argument)
{
    (void)argument;
    __SleepUs(100);
    g_core.DisableLooks = 150;
}

// A core that needs a few looks until it is off, one that stays on after a transfer, and one
// that never turns off.
static void
__TestSlowDisable(void)
{
    struct Job* job;

    __ResetWorld();
    __Start();
    g_core.DisableLooks = 20;
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);
    assert(g_core.DisableLooks == 0 && g_core.Aborts == 0);

    // The transfer is through, so its answer stays. The core is set up again.
    job = __StartJob(__KeepCoreOn, NULL);
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);
    __Block(WaitJob, job, 0);
    assert(g_core.DisableLooks == 0 && g_core.Aborts == 1 && __CountProblems() == 0);
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);

    // The target may not be written while the core is on, so nothing starts.
    g_core.DisableLooks = 1000000;
    g_core.Transfers = 0;
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_TIMEOUT, 0, 0);
    assert(g_core.Transfers == 0 && __CountLines(OSSYSLOGLEVEL_ERROR, "can't be set up again") == 1);
    assert(__ReadTarget(0, 8).Result == OS_EDEVFAULT);
    g_core.DisableLooks = 0;
    DesignwareControllersReleaseAll();
    __CheckReleased();
}

static void
__RefuseEnable(void* argument)
{
    (void)argument;
    __SleepUs(100);
    g_core.RefusedWrite = DW_ENABLE;
}

// A core that was given up while it was on is off after the stop.
static void
__TestStopOfFaultedCore(void)
{
    struct Job* job;

    __ResetWorld();
    __Start();
    job = __StartJob(__RefuseEnable, NULL);
    __ExpectAnswer(__ReadTarget(0, 8), CTT_I2C_STATUS_SUCCESS, 2, 8);
    __Block(WaitJob, job, 0);
    assert((g_core.Enable & 1U) && __ReadTarget(0, 8).Result == OS_EDEVFAULT);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "writing register 0x6c failed") == 1);
    g_core.RefusedWrite = 0xFFFFFFFFU;
    __Stop();
}

// A core that holds the clock line, as its FIFO is empty, must be told to abort before it is
// disabled. The model stops the test when it is not.
static void
__TestHeldClock(void)
{
    static const uint8_t data[2] = { 1, 2 };
    I2CTransfer_t        transfer = { .Count = 1, .WriteLength = 200 };
    DeviceIo_t           io = { .Id = RANGE_ID, .Type = DeviceIoMemoryBased };
    DesignwareEngine_t   engine = { .Name = NAME, .Registers = &io };
    DesignwareRun_t      run;

    __ResetWorld();
    io.Access.Memory.PhysicalBase = RANGE_BASE;
    g_range = &io;
    g_isMapped = 1;
    g_announced = 1;
    DesignwareTimingCompute(DESIGNWARE_SPEED_FAST, &engine.Timing);
    transfer.Messages[0] = (I2CMessage_t) {
        .Address = TARGET, .Direction = CTT_I2C_DIRECTION_WRITE, .Source = &data[0], .Length = 2
    };
    assert(DesignwareEngineSetUp(&engine) == OS_EOK);
    assert(DesignwareEngineStart(&engine, &run, &transfer) == OS_EOK);
    // One command without a STOP, as if the module were late with the second one.
    assert(DeviceIoWrite(&io, DW_COMMAND, 1, 4) == OS_EOK);
    __SleepUs(1000);
    assert(g_core.Phase == BusStarved);
    assert(DesignwareEngineQuiet(&engine) == OS_EOK);
    assert(g_core.Aborts == 1);
    __CheckIdle();
    g_isMapped = 0;
}

static struct Answer g_stoppedAnswer;

static void
__CallInBackground(void* argument)
{
    (void)argument;
    g_stoppedAnswer = __ReadTarget(0, 4096);
}

// A stop during a transfer aborts it, and answers the client before the device goes.
static void
__TestStopDuringTransfer(void)
{
    struct Job* job;
    uint64_t    start;

    __ResetWorld();
    __Start();
    job = __StartJob(__CallInBackground, NULL);
    __SleepUs(2000);
    start = g_core.Now;
    DesignwareControllersReleaseAll();
    assert(g_core.Now - start < 100000U);
    __Block(WaitJob, job, 0);
    __CheckReleased();
    assert(g_stoppedAnswer.Result == OS_ECANCELLED && g_stoppedAnswer.Status != CTT_I2C_STATUS_SUCCESS);
    assert(g_stoppedAnswer.Read != 0 && g_stoppedAnswer.Read < 4096 && g_core.Aborts != 0);
    assert(__CountProblems() == 0);
}

// A stop during the start waits for the start, which then gives up.
static void
__TestStopDuringStart(void)
{
    struct Job* job;

    for (uint64_t delay = 100; delay < 1000; delay += 100) {
        __ResetWorld();
        g_deviced.AnswerUs = 100;
        job = __StartJob(__RegisterDevice, NULL);
        __SleepUs(delay);
        g_isStopping = 1;
        DesignwareControllersReleaseAll();
        g_isStopping = 0;
        __Block(WaitJob, job, 0);
        __CheckReleased();
    }
}

// A device that deviced does not stop is kept with what it holds, and does not keep the
// unload from ending.
static void
__TestKeptController(void)
{
    __ResetWorld();
    __Start();
    g_deviced.StopStatus = OS_EBUSY;
    DesignwareControllersReleaseAll();
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "stopping the device failed") == 1 && !g_isMapped);
    DesignwareControllersReleaseAll();
    assert(g_lineCount == 3 && __ReadTarget(0, 1).Result == OS_ENOENT);
}

int
main(void)
{
    struct Job* loop;

    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 1; i < MAX_JOBS; i++) {
        g_jobs[i].Wait = JobIsFree;
    }
    pthread_mutex_lock(&g_world);
    DesignwareControllersInitialize();
    assert(I2CServiceRegister("designware-i2c") == OS_EOK);
    loop = __StartJob(__EventLoop, NULL);

    __TestNumbers();
    __TestStart();
    __TestRefusedFunctions();
    __TestRefusedStart();
    __TestServedAtEnable();
    __TestTiming();
    __TestTransfers();
    __TestLongMessages();
    __TestStarvedCore();
    __TestFailures();
    __TestFifoErrors();
    __TestInterruptWhileDisabled();
    __TestTimeouts();
    __TestVanished();
    __TestRefusedLists();
    __TestSlowDisable();
    __TestHeldClock();
    __TestStopOfFaultedCore();
    __TestStopDuringTransfer();
    __TestStopDuringStart();
    // Last, as the record of the controller stays.
    __TestKeptController();

    g_isRunning = 0;
    __Block(WaitJob, loop, 0);
    assert(g_handledTotal > 1000);
    puts("DesignWare I2C driver: all cases passed");
    return 0;
}
