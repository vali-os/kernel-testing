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
 * Host test for the HID over I2C transport (modules/input/hid-i2c), linked
 * with the real bus.c, device.c, events.c, interrupt.c and protocol.c, with
 * the HID core (modules/input/hid-common) and with the generated ctt_i2c
 * client and server code, so every transfer travels the contract's wire
 * form from the driver to the device model and back. main.c only forwards
 * to device.c and is not linked.
 *
 * No QEMU machine has a HID over I2C device, so the device is a model of
 * one, after Microsoft's "HID over I2C" 1.00 as Linux's i2c-hid-core.c uses
 * it:
 * - A 30-byte HID descriptor at register 0x0001 and a report descriptor at
 *   register 0x0002, read with a 2-byte register write and a repeated START.
 * - Commands to register 0x0005: SET_POWER (opcode 8, ON 0 or SLEEP 1) and
 *   RESET (opcode 1). A RESET empties the report queue and queues the reset
 *   answer, a report of length 0.
 * - A plain read gives the next report, with its 2-byte length first, or
 *   the length 0 ("no report") when there is none.
 * - The pin is asserted while a report or the reset answer waits. A change
 *   from released to asserted is an edge. On an edge line only an edge
 *   interrupts, and only while the driver has the line enabled, as on the PDC.
 *   A level line (g_bus.Level) is a one-shot line: it interrupts as long as the
 *   pin is asserted, the line is enabled and no earlier interrupt holds it. An
 *   interrupt holds the line until DeviceInterruptAcknowledge or the destroy,
 *   as in the kernel. An acknowledge of a line that is not held fails the test.
 * - The model can refuse its address, refuse commands, answer a read with
 *   a timeout after 1 byte, give reports with a broken length field, never
 *   answer a RESET, keep its pin asserted through a RESET, give reports
 *   without end, and hold a read until the test lets it go.
 * Every transaction is written down as a token: D (HID descriptor read),
 * P0 and P1 (SET_POWER ON and SLEEP), R (RESET), G (report descriptor read),
 * I<n> (an input read that returned length n), X (a failed read).
 * deviced, the interrupt calls, the event descriptor, the shared memory
 * calls, the log, the input contract's events and usched (on pthreads, so
 * the worker really runs on its own thread) are fakes. A thread stands in
 * for the module's event loop: it runs the fast handler for each interrupt
 * and then the driver's event handling.
 */

#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ddk/devices/acpi_evaluate.h>
#include <ddk/devices/connections.h>
#include <ddk/devices/resources.h>
#include <ddk/interrupts/interrupt.h>
#include <ddk/types/interrupt_source.h>
#include <os/syslog.h>
#include <event.h>
#include <gracht/link/vali.h>
#include <gracht/server.h>
#include <internal/_utils.h>
#include <io.h>
#include <ioctl.h>
#include <ioset.h>
#include <os/convert/grants.h>
#include <os/device.h>
#include <os/grants.h>
#include <os/keycodes.h>
#include <os/memory.h>
#include <os/shm.h>
#include <os/usched/cond.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <os/usched/usched.h>

#include <ctt_i2c_service_client.h>
#include <ctt_i2c_service_server.h>
#include <ctt_input_service_server.h>

#include "i2c-hid.h"

#define DEVICE_ID          23U
#define CONTROLLER_ID      41U
#define CONTROLLER_DRIVER  0x77U
#define EVENT_FD           77
#define AIO_HANDLE         5
#define EVENT_HANDLE       0x4242U
#define SHM_ID             0x5150U
#define TOKEN_CONTROL      0x6160U
#define TARGET             0x15U
#define REG_DESCRIPTOR     0x0001U
#define REG_REPORT         0x0002U
#define REG_INPUT          0x0003U
#define REG_COMMAND        0x0005U
#define REG_DATA           0x0006U
#define BUFFER_BYTES       4096U
#define WAIT_LIMIT_MS      3000

// The limit the driver must use, written out: the test does not take it
// from the driver's header, so a changed limit shows.
#define EXPECTED_READS_PER_INTERRUPT 64U
#define EXPECTED_RETRY_ROUNDS        10U

// The test can't include unistd.h, as read and close are renamed for the
// fakes of the event descriptor.
static void
__Sleep(
    _In_ uint64_t microseconds)
{
    struct timespec duration = {
        .tv_sec = (time_t)(microseconds / 1000000U),
        .tv_nsec = (long)(microseconds % 1000000U) * 1000L
    };

    while (nanosleep(&duration, &duration) != 0 && errno == EINTR) {
    }
}

static double
__Now(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

// ---------------------------------------------------------------------------
// The log
// ---------------------------------------------------------------------------

#define MAX_LINES 256

static pthread_mutex_t g_logLock = PTHREAD_MUTEX_INITIALIZER;
static char            g_lines[MAX_LINES][512];
static int             g_lineLevels[MAX_LINES];
static int             g_lineCount;

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
    va_list arguments;

    if (level == OSSYSLOGLEVEL_TRACE) {
        return;
    }

    pthread_mutex_lock(&g_logLock);
    assert(g_lineCount < MAX_LINES);
    va_start(arguments, format);
    vsnprintf(g_lines[g_lineCount], sizeof(g_lines[0]), format, arguments);
    va_end(arguments);
    g_lineLevels[g_lineCount] = (int)level;
    printf("  log %d: %s\n", (int)level, g_lines[g_lineCount]);
    g_lineCount++;
    pthread_mutex_unlock(&g_logLock);
}

// Counts the lines of a level (any level for -1) that hold text.
static int
__CountLines(
    _In_ int         level,
    _In_ const char* text)
{
    int count = 0;

    pthread_mutex_lock(&g_logLock);
    for (int i = 0; i < g_lineCount; i++) {
        if ((level < 0 || g_lineLevels[i] == level) && strstr(g_lines[i], text) != NULL) {
            count++;
        }
    }
    pthread_mutex_unlock(&g_logLock);
    return count;
}

static int
__CountLevel(
    _In_ int level)
{
    return __CountLines(level, "");
}

// ---------------------------------------------------------------------------
// The device model
// ---------------------------------------------------------------------------

#define MAX_REPORTS 16
#define MAX_TOKENS  4096

struct ModelReport {
    uint8_t  Bytes[64];
    uint32_t Length;      // Report bytes, without the length field.
    uint32_t LengthField; // What the length field says, normally Length + 2.
};

static struct {
    pthread_mutex_t    Lock;
    pthread_cond_t     Changed;
    uint8_t            Descriptor[30];
    const uint8_t*     ReportDescriptor;
    uint32_t           ReportDescriptorLength;
    struct ModelReport Queue[MAX_REPORTS];
    uint32_t           Head;
    uint32_t           Count;
    int                ResetAnswer;    // The length-0 reset answer waits.
    int                LineHigh;       // The pin is asserted.
    int                Absent;         // Every address gets a NACK.
    int                RefuseCommands; // Commands get a NACK on data.
    int                NoResetAnswer;  // A RESET is never answered.
    int                HoldThroughReset; // The pin stays asserted through a RESET.
    int                Endless;        // Every read gives a report.
    int                Burst;          // Reads that give a report before "no report".
    int                OverRead;       // The next input read answers more bytes than asked.
    int                ControllerBusy; // The next call is answered OS_ETIMEOUT.
    int                FailReads;      // Reads that time out after 1 byte.
    int                FailLosesReport; // A failed read empties the device, so its pin is let go.
    int                ReportOnPower;  // The SET_POWER(ON) that queues a report, counted from 1.
    int                BlockRead;      // The next input read waits for the test.
    int                ReadBlocked;    // An input read waits now.
    int                Powered;
    int                Busy;           // A transfer runs.
    uint64_t           SleepPauseUs;   // How long SET_POWER(SLEEP) takes.
    char               Tokens[MAX_TOKENS][8];
    int                TokenCount;
} g_model = {
    .Lock = PTHREAD_MUTEX_INITIALIZER,
    .Changed = PTHREAD_COND_INITIALIZER
};

// The interrupt as the bus and the kernel see it.
static pthread_mutex_t g_irqLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_irqChanged = PTHREAD_COND_INITIALIZER;
static int             g_irqReserved;
static int             g_irqEnabled;
static int             g_irqDestroys;
static uint32_t        g_irqIndex;
static int             g_edges;
static int             g_edgesLost;
static int             g_edgesLatched;
static int             g_closes;

// The level line. PinHigh follows the device's pin. Held is set at each
// interrupt. Taken counts the interrupts the driver's event handling is done with.
static struct {
    int     PinHigh;
    int     Held;
    int     Interrupts;
    int     Taken;
    int     Acknowledges;
    int     HeldAtDestroy;
    oserr_t AcknowledgeResult;
} g_level;
static I2CHidDevice_t* g_device; // The driver's record of the device whose interrupt was set up last.
static __thread int    t_isEventLoop;
static InterruptHandler_t g_handler;
static uintptr_t       g_handlerMemory;
static atomic_int      g_eventCounter;
static int             g_eventLoopStop;
static int             g_eventDuringDestroy;

static void
__Token(
    _In_ const char* format,
    ...)
{
    va_list arguments;

    assert(g_model.TokenCount < MAX_TOKENS);
    va_start(arguments, format);
    vsnprintf(g_model.Tokens[g_model.TokenCount], sizeof(g_model.Tokens[0]), format, arguments);
    va_end(arguments);
    g_model.TokenCount++;
}

// Raises an edge when the pin goes from released to asserted. The model
// lock must be held. An edge while the line is not enabled is lost, as the
// PDC pin is not connected then.
static void
__UpdateLine(void)
{
    int high = g_model.Count != 0 || g_model.ResetAnswer || g_model.Endless || g_model.Burst > 0;

    pthread_mutex_lock(&g_irqLock);
    g_level.PinHigh = high;
    pthread_cond_broadcast(&g_irqChanged);
    pthread_mutex_unlock(&g_irqLock);

    if (high && !g_model.LineHigh) {
        // A reserved line that is not enabled yet latches the edge at the
        // interrupt controller, and delivers it once enabled.
        pthread_mutex_lock(&g_irqLock);
        if (g_irqEnabled) {
            g_edges++;
            pthread_cond_broadcast(&g_irqChanged);
        } else if (g_irqReserved) {
            g_edgesLatched++;
        } else {
            g_edgesLost++;
        }
        pthread_mutex_unlock(&g_irqLock);
    }
    g_model.LineHigh = high;
}

static void
__QueueReportWithLength(
    _In_ const uint8_t* bytes,
    _In_ uint32_t       length,
    _In_ uint32_t       lengthField)
{
    struct ModelReport* report;

    pthread_mutex_lock(&g_model.Lock);
    assert(g_model.Count < MAX_REPORTS && length <= sizeof(report->Bytes));
    report = &g_model.Queue[(g_model.Head + g_model.Count) % MAX_REPORTS];
    memcpy(report->Bytes, bytes, length);
    report->Length = length;
    report->LengthField = lengthField;
    g_model.Count++;
    __UpdateLine();
    pthread_mutex_unlock(&g_model.Lock);
}

static void
__QueueReport(
    _In_ const uint8_t* bytes,
    _In_ uint32_t       length)
{
    __QueueReportWithLength(bytes, length, length + 2);
}

// Queues several reports with one edge.
static void
__QueueReports(
    _In_ const uint8_t* first,
    _In_ const uint8_t* second,
    _In_ uint32_t       length)
{
    pthread_mutex_lock(&g_model.Lock);
    for (int i = 0; i < 2; i++) {
        struct ModelReport* report = &g_model.Queue[(g_model.Head + g_model.Count) % MAX_REPORTS];
        memcpy(report->Bytes, i == 0 ? first : second, length);
        report->Length = length;
        report->LengthField = length + 2;
        g_model.Count++;
    }
    __UpdateLine();
    pthread_mutex_unlock(&g_model.Lock);
}

static uint16_t
__Read16(
    _In_ const uint8_t* bytes)
{
    return (uint16_t)(bytes[0] | (bytes[1] << 8));
}

static void
__Write16(
    _Out_ uint8_t* bytes,
    _In_  uint16_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

// A HID descriptor as the keyboard of the laptop would give it (vendor and
// product from Linux's device tree), with this model's registers.
static void
__SetDescriptor(
    _In_ uint16_t       vendor,
    _In_ uint16_t       product,
    _In_ const uint8_t* reportDescriptor,
    _In_ uint32_t       reportDescriptorLength,
    _In_ uint16_t       maxInputLength)
{
    uint8_t* d = g_model.Descriptor;

    memset(d, 0, sizeof(g_model.Descriptor));
    __Write16(&d[0], 30);
    __Write16(&d[2], 0x0100);
    __Write16(&d[4], (uint16_t)reportDescriptorLength);
    __Write16(&d[6], REG_REPORT);
    __Write16(&d[8], REG_INPUT);
    __Write16(&d[10], maxInputLength);
    __Write16(&d[12], 0x0004);
    __Write16(&d[14], 0);
    __Write16(&d[16], REG_COMMAND);
    __Write16(&d[18], REG_DATA);
    __Write16(&d[20], vendor);
    __Write16(&d[22], product);
    __Write16(&d[24], 0x0100);
    g_model.ReportDescriptor = reportDescriptor;
    g_model.ReportDescriptorLength = reportDescriptorLength;
}

// The client's read buffer, the shared memory the driver created.
static uint8_t g_shm[BUFFER_BYTES];
static int     g_shmCreated;
static int     g_tokensRevoked;

struct ModelAnswer {
    enum ctt_i2c_status Status;
    uint32_t            Written;
    uint32_t            Read;
};

// A register read: the HID descriptor or the report descriptor.
static struct ModelAnswer
__RegisterRead(
    _In_ uint16_t reg,
    _In_ uint32_t readLength,
    _In_ uint32_t writeLength)
{
    struct ModelAnswer answer = { CTT_I2C_STATUS_SUCCESS, writeLength, readLength };

    if (reg == REG_DESCRIPTOR) {
        __Token("D");
        assert(readLength == 30);
        memcpy(g_shm, g_model.Descriptor, 30);
    } else if (reg == REG_REPORT) {
        __Token("G");
        assert(readLength == g_model.ReportDescriptorLength);
        memcpy(g_shm, g_model.ReportDescriptor, readLength);
    } else {
        assert(!"read of an unknown register");
    }
    return answer;
}

// A command: SET_POWER or RESET.
static struct ModelAnswer
__Command(
    _In_ const uint8_t* bytes)
{
    struct ModelAnswer answer = { CTT_I2C_STATUS_SUCCESS, 4, 0 };

    assert(__Read16(bytes) == REG_COMMAND);
    if (g_model.RefuseCommands) {
        __Token("N");
        answer.Status = CTT_I2C_STATUS_DATA_NACK;
        answer.Written = 2;
        return answer;
    }

    if (bytes[3] == 0x08) {
        assert(bytes[2] == 0 || bytes[2] == 1);
        __Token("P%u", bytes[2]);
        if (bytes[2] == 1 && g_model.SleepPauseUs != 0) {
            // A slow SET_POWER(SLEEP): the transfer stays busy while the
            // model lock is free, so a second teardown's transfer meets the
            // busy check of ctt_i2c_transfer_invocation.
            pthread_mutex_unlock(&g_model.Lock);
            __Sleep(g_model.SleepPauseUs);
            pthread_mutex_lock(&g_model.Lock);
        }
        g_model.Powered = bytes[2] == 0;
        if (g_model.Powered && g_model.ReportOnPower != 0 && --g_model.ReportOnPower == 0) {
            // A key pressed while the device wakes: an edge before the
            // RESET, which must not count as the RESET's answer.
            g_model.Queue[0].Length = 8;
            g_model.Queue[0].LengthField = 10;
            g_model.Head = 0;
            g_model.Count = 1;
            __UpdateLine();
        }
    } else if (bytes[3] == 0x01) {
        assert(bytes[2] == 0);
        __Token("R");
        // The reset empties the queue. Its answer is a report of length 0.
        // A device that keeps its pin asserted through the reset gives no
        // new edge for the answer.
        g_model.Head = 0;
        g_model.Count = 0;
        if (!g_model.HoldThroughReset) {
            g_model.LineHigh = 0;
        }
        g_model.ResetAnswer = !g_model.NoResetAnswer;
        __UpdateLine();
    } else {
        assert(!"unknown command");
    }
    return answer;
}

// A plain read: the next report, the reset answer or "no report".
static struct ModelAnswer
__InputRead(
    _In_ uint32_t readLength)
{
    struct ModelAnswer  answer = { CTT_I2C_STATUS_SUCCESS, 0, readLength };
    struct ModelReport* report;
    uint32_t            copied;

    memset(g_shm, 0, readLength);
    if (g_model.BlockRead) {
        g_model.ReadBlocked = 1;
        pthread_cond_broadcast(&g_model.Changed);
        while (g_model.BlockRead) {
            pthread_cond_wait(&g_model.Changed, &g_model.Lock);
        }
        g_model.ReadBlocked = 0;
    }

    if (g_model.FailReads > 0) {
        g_model.FailReads--;
        if (g_model.FailLosesReport) {
            g_model.Count = 0;
            __UpdateLine();
        }
        __Token("X");
        answer.Status = CTT_I2C_STATUS_TIMEOUT;
        answer.Read = 1;
        return answer;
    }

    if (g_model.ResetAnswer) {
        g_model.ResetAnswer = 0;
        __Token("I0");
    } else if (g_model.Burst > 0) {
        // A device with a long queue: a report of one byte per read.
        g_model.Burst--;
        __Write16(g_shm, 3);
        g_shm[2] = 0x00;
        __Token("I3");
    } else if (g_model.Endless) {
        // A broken device: a report of one byte, always.
        __Write16(g_shm, 3);
        g_shm[2] = 0x55;
        __Token("I3");
    } else if (g_model.Count != 0) {
        report = &g_model.Queue[g_model.Head];
        g_model.Head = (g_model.Head + 1) % MAX_REPORTS;
        g_model.Count--;
        __Write16(g_shm, (uint16_t)report->LengthField);
        copied = report->Length + 2 <= readLength ? report->Length : readLength - 2;
        memcpy(&g_shm[2], report->Bytes, copied);
        __Token("I%u", report->LengthField);
    } else {
        __Token("I0");
    }

    // The pin is let go once the last report is read.
    __UpdateLine();
    return answer;
}

// ---------------------------------------------------------------------------
// The I2C controller's driver: the server side of ctt_i2c
// ---------------------------------------------------------------------------

static int g_serverMarker;

void
ctt_i2c_transfer_invocation(
    _In_ struct gracht_message*         message,
    _In_ const uuid_t                   deviceId,
    _In_ const uint16_t                 address,
    _In_ const uint8_t*                 writeData,
    _In_ const uint32_t                 writeData_count,
    _In_ const uint32_t                 readLength,
    _In_ const struct sys_shm_transfer* readBuffer)
{
    struct ModelAnswer answer = { CTT_I2C_STATUS_SUCCESS, 0, 0 };
    oserr_t            result = OS_EOK;
    SHMTransfer_t      transfer;

    assert(deviceId == CONTROLLER_ID && address == TARGET);
    assert(writeData_count != 0 || readLength != 0);
    assert(writeData_count <= CTT_I2C_LIMIT_WRITE_BYTES && readLength <= CTT_I2C_LIMIT_READ_BYTES);
    if (readLength != 0) {
        // The buffer is the one the driver created, and holds the read.
        assert(__FromSysSHMTransfer(readBuffer, &transfer) == OS_EOK);
        assert(__SHMTransferLength(&transfer) >= readLength);
        assert(transfer.Token.ControlHandleID == TOKEN_CONTROL);
        assert(transfer.Token.Options.Scope == (GrantTokenScopeRead | GrantTokenScopeWrite));
    }

    pthread_mutex_lock(&g_model.Lock);
    // The driver makes one transfer at a time per device: the start job,
    // the worker and the stop job take turns.
    assert(!g_model.Busy);
    g_model.Busy = 1;
    if (g_model.ControllerBusy) {
        // The controller's setup still waits for its bus (contract result
        // OS_ETIMEOUT). Nothing reached the bus.
        g_model.ControllerBusy = 0;
        __Token("B");
        result = OS_ETIMEOUT;
    } else if (g_model.Absent) {
        __Token("A");
        answer.Status = CTT_I2C_STATUS_ADDRESS_NACK;
    } else if (writeData_count == 2 && readLength != 0) {
        answer = __RegisterRead(__Read16(writeData), readLength, writeData_count);
    } else if (writeData_count == 4 && readLength == 0) {
        answer = __Command(writeData);
    } else if (writeData_count == 0) {
        answer = __InputRead(readLength);
    } else {
        assert(!"a transaction the protocol does not use");
    }
    if (g_model.OverRead && writeData_count == 0) {
        // A broken controller driver: more bytes read than asked for.
        g_model.OverRead = 0;
        answer.Read = readLength + 5;
    }
    g_model.Busy = 0;
    pthread_cond_broadcast(&g_model.Changed);
    pthread_mutex_unlock(&g_model.Lock);

    assert(ctt_i2c_transfer_response(message, result, answer.Status, answer.Written, answer.Read) == 0);
}

// The generated server names a function for every call of the contract. HID
// over I2C needs one write and one read to one address, so the driver never
// sends a list.
void
ctt_i2c_transfer_list_invocation(
    _In_ struct gracht_message*         message,
    _In_ const uuid_t                   deviceId,
    _In_ const struct ctt_i2c_message*  messages,
    _In_ const uint32_t                 messages_count,
    _In_ const uint8_t*                 writeData,
    _In_ const uint32_t                 writeData_count,
    _In_ const struct sys_shm_transfer* readBuffer)
{
    (void)message; (void)deviceId; (void)messages; (void)messages_count;
    (void)writeData; (void)writeData_count; (void)readBuffer;
    assert(!"the driver sent a list of messages");
}

// ---------------------------------------------------------------------------
// The gracht client and server, per thread
// ---------------------------------------------------------------------------

static __thread char     t_request[GRACHT_DEFAULT_MESSAGE_SIZE];
static __thread uint32_t t_requestLength;
static __thread char     t_response[GRACHT_DEFAULT_MESSAGE_SIZE];
static __thread uint32_t t_responseLength;
static int               g_clientMarker;
static int               g_answerLost;
static int               g_abandoned;

gracht_client_t*
GetGrachtClient(void)
{
    return (gracht_client_t*)&g_clientMarker;
}

int
gracht_client_get_buffer(
    _In_  gracht_client_t* client,
    _Out_ gracht_buffer_t* buffer)
{
    assert(client == GetGrachtClient());
    memset(t_request, 0, sizeof(t_request));
    *buffer = (gracht_buffer_t) { .data = t_request, .limit = sizeof(t_request) };
    return 0;
}

// The call goes through the generated server to the controller model at
// once. The answer waits in the thread's response buffer.
int
gracht_client_invoke(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ gracht_buffer_t*               buffer)
{
    struct gracht_message message = { .server = (gracht_server_t*)&g_serverMarker };
    struct vali_link_message* link = (struct vali_link_message*)context;
    gracht_buffer_t           request;
    void (*dispatch)(struct gracht_message*, gracht_buffer_t*);

    assert(client == GetGrachtClient() && buffer->error == 0);
    assert(link->address.Type == IPC_ADDRESS_HANDLE && link->address.Data.GlobalHandleID == CONTROLLER_DRIVER);
    t_requestLength = buffer->index;
    t_responseLength = 0;
    dispatch = ctt_i2c_server_protocol.functions[0].address;
    request = (gracht_buffer_t) { .data = t_request, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = t_requestLength };
    dispatch(&message, &request);
    assert(t_responseLength == GRACHT_MESSAGE_HEADER_SIZE + 16);
    return 0;
}

int
gracht_client_await_timeout(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                   flags,
    _In_ uint32_t                       timeoutMs)
{
    (void)context;
    assert(client == GetGrachtClient() && flags == GRACHT_AWAIT_ASYNC && timeoutMs != 0);
    if (g_answerLost) {
        errno = ETIMEDOUT;
        return -1;
    }
    return 0;
}

int
gracht_client_abandon(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)context;
    assert(client == GetGrachtClient());
    g_abandoned++;
    return 0;
}

int
gracht_client_get_status_buffer(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ gracht_buffer_t*               buffer)
{
    (void)context;
    assert(client == GetGrachtClient());
    *buffer = (gracht_buffer_t) { .data = t_response, .index = GRACHT_MESSAGE_HEADER_SIZE, .limit = t_responseLength };
    return GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_status_finalize(
    _In_ gracht_client_t*      client,
    _In_ struct gracht_buffer* buffer)
{
    (void)client;
    (void)buffer;
    return 0;
}

int
gracht_server_get_buffer(
    _In_  gracht_server_t* server,
    _Out_ gracht_buffer_t* buffer)
{
    assert(server == (gracht_server_t*)&g_serverMarker);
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

gracht_server_t*
__crt_get_module_server(void)
{
    return (gracht_server_t*)&g_serverMarker;
}

gracht_handle_t
gracht_server_get_aio_handle(
    _In_ gracht_server_t* server)
{
    assert(server == (gracht_server_t*)&g_serverMarker);
    return AIO_HANDLE;
}

// ---------------------------------------------------------------------------
// The input contract: where the HID core's events end
// ---------------------------------------------------------------------------

static pthread_mutex_t g_eventLock = PTHREAD_MUTEX_INITIALIZER;
static int             g_buttons;
static uint8_t         g_keys[64];
static uint16_t        g_modifiers[64];
static int             g_cursors;
static int             g_stats;
static enum ctt_input_type g_statTypes[8];

int
ctt_input_event_button_event_all(
    _In_ gracht_server_t* server,
    _In_ const uuid_t     deviceId,
    _In_ const uint8_t    keyCode,
    _In_ const uint16_t   modifiers)
{
    assert(server == __crt_get_module_server() && deviceId == DEVICE_ID);
    pthread_mutex_lock(&g_eventLock);
    assert(g_buttons < 64);
    g_keys[g_buttons] = keyCode;
    g_modifiers[g_buttons++] = modifiers;
    pthread_mutex_unlock(&g_eventLock);
    return 0;
}

int
ctt_input_event_cursor_event_all(
    _In_ gracht_server_t* server,
    _In_ const uuid_t     deviceId,
    _In_ const uint16_t   flags,
    _In_ const int16_t    relX,
    _In_ const int16_t    relY,
    _In_ const int16_t    relZ)
{
    (void)flags;
    (void)relX;
    (void)relY;
    (void)relZ;
    assert(server == __crt_get_module_server() && deviceId == DEVICE_ID);
    pthread_mutex_lock(&g_eventLock);
    g_cursors++;
    pthread_mutex_unlock(&g_eventLock);
    return 0;
}

int
ctt_input_event_stats_single(
    _In_ gracht_server_t*          server,
    _In_ const gracht_conn_t       client,
    _In_ const uuid_t              deviceId,
    _In_ const enum ctt_input_type type)
{
    (void)client;
    assert(server == __crt_get_module_server() && deviceId == DEVICE_ID && g_stats < 8);
    g_statTypes[g_stats++] = type;
    return 0;
}

// ---------------------------------------------------------------------------
// deviced and libddk fakes
// ---------------------------------------------------------------------------

// What the device's HID over I2C _DSM answers when the driver has deviced
// evaluate it (OSIOCTLREQUEST_ACPI_EVALUATE). The firmware answers the
// register only for the HID UUID, revision 1 and function 1, and a buffer
// with a 0 byte for anything else, as the Zenbook's _DSM does.
enum TestDsm {
    DsmRegister,  // the integer REG_DESCRIPTOR
    DsmMissing,   // the device has no _DSM: OS_ENOENT
    DsmFails,     // the AML of the _DSM fails: OS_EDEVFAULT
    DsmBuffer,    // a buffer, no integer
    DsmTooLarge,  // the integer 0x10000
    DsmNothing,   // the method returns nothing
    DsmTimeout,   // the AML thread did not answer in time: OS_ETIMEOUT
    DsmBusy       // another evaluation of the device runs: OS_EBUSY
};

static int g_dsmEvaluations;

static struct {
    const char* Path;
    const char* Controller;
    enum TestDsm Dsm;
    int         HasGpioPin;
    int         Routed;
    uint32_t    InterruptCount;
    int         Level;
    int         Shared;
    uint32_t    Address;
    int         TenBit;
    int         SecondI2c;      // A second I2C connection after the pin.
    int         QueueOnReserve; // A report comes while the line is reserved, not yet enabled.
    uuid_t      ControllerDriver;
} g_bus;

static int g_prepares;
static int g_stops;

// The job threads (the workers) that wait on the driver's condition right
// now, counted under the driver's lock. A worker never waits again once its
// device is torn down, so a teardown that reaches DeviceStop with a worker
// still waiting did not wait for it, and would free the device under it.
static pthread_mutex_t g_driverLock;
static __thread int    t_isJob;
static int             g_jobsWaiting;

oserr_t
DeviceSetStage(
    _In_ uuid_t           device,
    _In_ enum DeviceStage stage)
{
    assert(device == DEVICE_ID);
    assert(stage == DevicePrepare || stage == DeviceStop);
    if (stage == DevicePrepare) {
        g_prepares++;
    } else {
        // The interrupt and the buffer are gone before the stop, and each
        // prepare is stopped once.
        assert(!g_irqReserved && !g_shmCreated);
        assert(g_stops < g_prepares);
        pthread_mutex_lock(&g_driverLock);
        assert(g_jobsWaiting == 0);
        pthread_mutex_unlock(&g_driverLock);
        g_stops++;
    }
    return OS_EOK;
}

// The connections of the keyboard: the I2C connection on \_SB_.IC20 first,
// then the GpioInt pin, as in ECKB's _CRS.
oserr_t
DeviceConnectionsQuery(
    _In_  uuid_t                           device,
    _In_  uint32_t                         index,
    _Out_ struct DeviceConnectionsRequest* answer)
{
    assert(device == DEVICE_ID);
    memset(answer, 0, sizeof(*answer));
    answer->Version = DEVICE_CONNECTIONS_VERSION;
    answer->Index = index;
    answer->ConnectionCount = 1 + (g_bus.HasGpioPin ? 1 : 0) + (g_bus.SecondI2c ? 1 : 0);
    answer->InterruptCount = g_bus.InterruptCount;
    if (index == DEVICE_CONNECTIONS_DEVICE) {
        return OS_EOK;
    }
    if (index >= answer->ConnectionCount) {
        return OS_ENOENT;
    }

    if (index == 0) {
        answer->Connection.Kind = DeviceConnectionI2c;
        answer->Connection.Flags = g_bus.TenBit ? DEVICE_CONNECTION_I2C_10BIT : 0;
        answer->Connection.Address = g_bus.Address;
        answer->Connection.Speed = 400000;
        answer->Connection.InterruptIndex = DEVICE_CONNECTION_NO_INTERRUPT;
        answer->Connection.ControllerId = CONTROLLER_ID;
        answer->Connection.ControllerDriver = g_bus.ControllerDriver;
        strcpy(answer->Connection.Controller, g_bus.Controller);
    } else if (index == answer->ConnectionCount - 1 && g_bus.SecondI2c) {
        // Another bus: the driver must keep the first one.
        answer->Connection.Kind = DeviceConnectionI2c;
        answer->Connection.Address = 0x2C;
        answer->Connection.Speed = 100000;
        answer->Connection.InterruptIndex = DEVICE_CONNECTION_NO_INTERRUPT;
        answer->Connection.ControllerId = 61;
        answer->Connection.ControllerDriver = 0x99;
        strcpy(answer->Connection.Controller, "\\_SB_.IC11");
    } else {
        answer->Connection.Kind = DeviceConnectionGpioInterrupt;
        answer->Connection.Flags = DEVICE_CONNECTION_GPIO_LEVEL | DEVICE_CONNECTION_GPIO_ACTIVE_LOW |
                                   DEVICE_CONNECTION_GPIO_WAKE;
        answer->Connection.FirstPin = 0x2C0;
        answer->Connection.PinCount = 1;
        answer->Connection.Pull = DEVICE_CONNECTION_PULL_UP;
        answer->Connection.InterruptIndex = g_bus.Routed ? g_bus.InterruptCount : DEVICE_CONNECTION_NO_INTERRUPT;
        answer->Connection.ControllerId = 51;
        answer->Connection.ControllerDriver = 0x88;
        strcpy(answer->Connection.Controller, "\\_SB_.GIO0");
    }
    return OS_EOK;
}

static int __TokenCount(void);

// Answers the _DSM evaluation as deviced and the firmware would. The answer
// is built with the builders of libddk, so it has the packed form deviced
// writes, and the driver reads it with the real readers of libddk.
static oserr_t
__AnswerDsm(
    _InOut_ struct DeviceAcpiEvaluateRequest* request,
    _In_    size_t                            length)
{
    static const uint8_t hidUuid[16] = {
        0xF7, 0xF6, 0xDF, 0x3C, 0x67, 0x42, 0x55, 0x45, 0xAD, 0x05, 0xB3, 0x0A, 0x3D, 0x89, 0x38, 0xDE
    };
    static const uint8_t zero = 0;
    DeviceAcpiCall_t     answer;
    DeviceAcpiValue_t    arguments[4];
    const uint8_t*       uuid;
    uint32_t             uuidLength;
    uint64_t             revision;
    uint64_t             function;
    uint32_t             offset = 0;
    int                  hidCall;

    // The evaluation is part of the refusal checks: no transfer, no
    // prepare and no interrupt line before it.
    assert(length == sizeof(*request));
    assert(__TokenCount() == 0 && g_prepares == 0 && !g_irqReserved);
    g_dsmEvaluations++;

    assert(request->Version == DEVICE_ACPI_EVALUATE_VERSION && !memcmp(request->Name, "_DSM", 4));
    assert(request->Count == 4 && DeviceAcpiValuesCheck(request->Data, request->Length, 4) == OS_EOK);
    for (int i = 0; i < 4; i++) {
        assert(DeviceAcpiValueParse(&request->Data[offset], request->Length - offset, 1, &arguments[i]) == OS_EOK);
        offset += arguments[i].Size;
    }
    assert(DeviceAcpiValueBuffer(&arguments[0], &uuid, &uuidLength) == OS_EOK);
    assert(DeviceAcpiValueInteger(&arguments[1], &revision) == OS_EOK);
    assert(DeviceAcpiValueInteger(&arguments[2], &function) == OS_EOK);
    assert(arguments[3].Type == DEVICE_ACPI_VALUE_PACKAGE);
    hidCall = uuidLength == 16 && !memcmp(uuid, hidUuid, 16) && revision == 1 && function == 1;

    switch (g_bus.Dsm) {
        case DsmMissing: return OS_ENOENT;
        case DsmFails:   return OS_EDEVFAULT;
        case DsmTimeout: return OS_ETIMEOUT;
        case DsmBusy:    return OS_EBUSY;
        default:         break;
    }

    assert(DeviceAcpiCallInitialize(&answer, "_DSM") == OS_EOK);
    if (!hidCall || g_bus.Dsm == DsmBuffer) {
        assert(DeviceAcpiCallAddBuffer(&answer, &zero, 1) == OS_EOK);
    } else if (g_bus.Dsm == DsmTooLarge) {
        assert(DeviceAcpiCallAddInteger(&answer, 0x10000) == OS_EOK);
    } else if (g_bus.Dsm == DsmRegister) {
        assert(DeviceAcpiCallAddInteger(&answer, REG_DESCRIPTOR) == OS_EOK);
    }
    request->Count = answer.Request.Count;
    request->Length = answer.Request.Length;
    memcpy(request->Data, answer.Request.Data, answer.Request.Length);
    return OS_EOK;
}

oserr_t
OSDeviceIOCtl(
    _In_ uuid_t              deviceID,
    _In_ enum OSIOCtlRequest request,
    _In_ void*               buffer,
    _In_ size_t              length)
{
    struct DeviceInterruptSourceQuery* query = buffer;

    assert(deviceID == DEVICE_ID);
    if (request == OSIOCTLREQUEST_ACPI_EVALUATE) {
        return __AnswerDsm(buffer, length);
    }
    assert(request == OSIOCTLREQUEST_INTERRUPT_QUERY && length == sizeof(*query));
    // The bus refuses a query with fields set.
    assert(query->Kind == 0 && query->ControllerID == 0 && query->Line.Line == 0 && query->Line.AcpiConform == 0);
    assert(query->Index < g_bus.InterruptCount + (g_bus.Routed ? 1U : 0U));
    query->Kind = InterruptSourceFixedLine;
    query->ControllerID = 3;
    query->Line.Line = 751;
    query->Line.Pin = INTERRUPT_NONE;
    query->Line.AcpiConform = INTERRUPT_ACPICONFORM_PRESENT | INTERRUPT_ACPICONFORM_FIXED;
    if (g_bus.Level) {
        query->Line.AcpiConform |= INTERRUPT_ACPICONFORM_TRIGGERMODE;
    }
    if (g_bus.Shared) {
        query->Line.AcpiConform |= INTERRUPT_ACPICONFORM_SHAREABLE;
    }
    return OS_EOK;
}

void
DeviceInterruptInitialize(
    _Out_ DeviceInterrupt_t* interrupt,
    _In_  Device_t*          device)
{
    assert(device->Id == DEVICE_ID);
    memset(interrupt, 0, sizeof(*interrupt));
    interrupt->DeviceId = device->Id;
    g_device = (I2CHidDevice_t*)((uint8_t*)interrupt - offsetof(I2CHidDevice_t, Interrupt.Source));
}

oserr_t
DeviceInterruptSelectSource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index)
{
    interrupt->SourceIndex = index;
    return OS_EOK;
}

oserr_t
DeviceInterruptAllocate(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           min,
    _In_    uint32_t           optimal,
    _Out_   uint32_t*          countOut)
{
    assert(min == 1 && optimal == 1 && !g_irqReserved);
    // Never a shared line: the driver checks that first. A level line must be a
    // one-shot line of its own, and the kernel refuses an edge line as one.
    assert(!g_bus.Shared);
    assert(interrupt->Flags == (g_bus.Level ? (INTERRUPT_ONESHOT | INTERRUPT_EXCLUSIVE) : 0U));
    pthread_mutex_lock(&g_irqLock);
    g_irqReserved = 1;
    g_irqIndex = interrupt->SourceIndex;
    pthread_mutex_unlock(&g_irqLock);
    interrupt->Count = 1;
    *countOut = 1;
    if (g_bus.QueueOnReserve) {
        // A key pressed right now: its edge waits at the interrupt
        // controller until the line is enabled.
        static const uint8_t keys[8] = { 0 };

        __QueueReport(keys, sizeof(keys));
    }
    return OS_EOK;
}

oserr_t
DeviceInterruptSetDescriptor(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    int                descriptor)
{
    (void)interrupt;
    assert(g_irqReserved && index == 0 && descriptor == EVENT_FD);
    return OS_EOK;
}

oserr_t
DeviceInterruptSetHandler(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    InterruptHandler_t handler)
{
    (void)interrupt;
    assert(g_irqReserved && index == 0 && handler != NULL);
    g_handler = handler;
    return OS_EOK;
}

oserr_t
DeviceInterruptAddMemoryResource(
    _InOut_ DeviceInterrupt_t* interrupt,
    _In_    uint32_t           index,
    _In_    uintptr_t          address,
    _In_    size_t             length,
    _In_    unsigned int       flags)
{
    (void)interrupt;
    assert(index == 0 && address != 0 && length == sizeof(I2CHidInterruptShared_t) && flags == 0);
    g_handlerMemory = address;
    return OS_EOK;
}

oserr_t
DeviceInterruptEnable(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    (void)interrupt;
    assert(g_irqReserved && g_handler != NULL && g_handlerMemory != 0);
    pthread_mutex_lock(&g_irqLock);
    g_irqEnabled = 1;
    g_edges += g_edgesLatched;
    g_edgesLatched = 0;
    pthread_cond_broadcast(&g_irqChanged);
    pthread_mutex_unlock(&g_irqLock);
    return OS_EOK;
}

// Ends the hold of a level line, as the kernel does. When the device still
// asserts its pin, the next interrupt comes at once on another core: the driver
// takes it here before this call returns.
oserr_t
DeviceInterruptAcknowledge(
    _In_ DeviceInterrupt_t* interrupt)
{
    double start = __Now();
    int    taken;

    (void)interrupt;
    // Only the job that makes the transfers ends an interrupt.
    assert(!t_isEventLoop);
    pthread_mutex_lock(&g_irqLock);
    assert(g_irqReserved && g_irqEnabled && g_bus.Level);
    // The driver has let go of the hold before it tells the kernel. The line is
    // still masked here, so no new interrupt can have set it again.
    assert(g_device->Interrupt.Hold == I2C_HID_HOLD_NONE);
    if (g_level.AcknowledgeResult != OS_EOK) {
        pthread_mutex_unlock(&g_irqLock);
        return g_level.AcknowledgeResult;
    }
    assert(g_level.Held);
    g_level.Held = 0;
    g_level.Acknowledges++;
    taken = g_level.Taken;
    pthread_cond_broadcast(&g_irqChanged);
    while (g_level.Taken == taken && (g_level.PinHigh || g_level.Held)) {
        pthread_mutex_unlock(&g_irqLock);
        assert(__Now() - start < WAIT_LIMIT_MS / 1000.0);
        __Sleep(100);
        pthread_mutex_lock(&g_irqLock);
    }
    pthread_mutex_unlock(&g_irqLock);
    return OS_EOK;
}

oserr_t
DeviceInterruptDestroy(
    _InOut_ DeviceInterrupt_t* interrupt)
{
    oserr_t result;

    // An event the module's event loop took from its I/O set just before
    // the interrupt went: it must still be the device's.
    if (g_eventDuringDestroy) {
        g_eventDuringDestroy = 0;
        result = I2CHidDevicesHandleEvent(EVENT_FD);
        assert(result == OS_EOK);
    }

    // Waits for a running handler, as the kernel does: the event loop holds
    // g_irqLock while it runs the handler. A second destroy of the same
    // reservation is a double teardown.
    pthread_mutex_lock(&g_irqLock);
    assert(g_irqReserved);
    g_irqEnabled = 0;
    g_irqReserved = 0;
    g_handler = NULL;
    g_handlerMemory = 0;
    g_edges = 0;
    g_edgesLatched = 0;
    g_level.HeldAtDestroy = g_level.Held;
    g_level.Held = 0;
    g_irqDestroys++;
    pthread_mutex_unlock(&g_irqLock);
    interrupt->Count = 0;
    return OS_EOK;
}

int
eventd(
    _In_ unsigned int initialValue,
    _In_ unsigned int flags)
{
    assert(initialValue == 0 && flags == EVT_RESET_EVENT);
    atomic_store(&g_eventCounter, 0);
    return EVENT_FD;
}

int
I2CHidTestIoctl(
    _In_ int           iod,
    _In_ unsigned long request,
    ...)
{
    va_list arguments;
    int*    value;

    assert(iod == EVENT_FD);
    va_start(arguments, request);
    value = va_arg(arguments, int*);
    va_end(arguments);
    if (request == FIONREAD) {
        *value = atomic_load(&g_eventCounter);
    } else {
        assert(request == FIONBIO && *value == 1);
    }
    return 0;
}

int
I2CHidTestRead(
    _In_ int          fd,
    _In_ void*        buffer,
    _In_ unsigned int length)
{
    assert(fd == EVENT_FD && length == sizeof(unsigned int));
    *(unsigned int*)buffer = (unsigned int)atomic_exchange(&g_eventCounter, 0);
    return (int)length;
}

int
I2CHidTestClose(
    _In_ int fd)
{
    assert(fd == EVENT_FD);
    g_closes++;
    return 0;
}

int
ioset_ctrl(
    _In_ int                 setIod,
    _In_ int                 op,
    _In_ int                 iod,
    _In_ struct ioset_event* event)
{
    assert(setIod == AIO_HANDLE && iod == EVENT_FD && event->data.iod == EVENT_FD && event->events == IOSETSYN);
    (void)op;
    return 0;
}

void
spinlock_init(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

// ---------------------------------------------------------------------------
// Shared memory and grants
// ---------------------------------------------------------------------------

size_t
MemoryPageSize(void)
{
    return 4096;
}

oserr_t
SHMCreate(
    _In_  SHM_t*      shm,
    _Out_ OSHandle_t* handleOut)
{
    assert(!g_shmCreated && shm->Size == BUFFER_BYTES);
    assert(shm->Access == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    memset(handleOut, 0, sizeof(*handleOut));
    handleOut->ID = SHM_ID;
    handleOut->Payload = g_shm;
    g_shmCreated = 1;
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    assert(handle->ID == SHM_ID && handle->Payload == g_shm);
    return handle->Payload;
}

// The driver releases its buffer with OSHandleRelease. OSHandleDestroy is
// only used by __SHMTransferAllocate when its grant fails, which the test
// never does.
void
OSHandleDestroy(
    _In_ struct OSHandle* handle)
{
    (void)handle;
    assert(!"OSHandleDestroy is not expected");
}

oserr_t
OSHandleRelease(
    _InOut_ struct OSHandle* handle)
{
    assert(handle->ID == SHM_ID && g_shmCreated);
    // The grant goes first.
    assert(g_tokensRevoked == 1);
    g_shmCreated = 0;
    memset(handle, 0, sizeof(*handle));
    return OS_EOK;
}

oserr_t
OSGrantTokenCreate(
    _In_  uuid_t                     handleID,
    _In_  const GrantTokenOptions_t* options,
    _Out_ GrantToken_t*              tokenOut)
{
    assert(handleID == SHM_ID && options->Flags == 0 && options->Data.SHM.Length == BUFFER_BYTES);
    memset(tokenOut, 0, sizeof(*tokenOut));
    tokenOut->ControlHandleID = TOKEN_CONTROL;
    tokenOut->Version = GRANT_TOKEN_VERSION;
    tokenOut->ExportGlobalHandleID = TOKEN_CONTROL;
    tokenOut->Options = *options;
    g_tokensRevoked = 0;
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(
    _In_ uuid_t controlHandleID)
{
    assert(controlHandleID == TOKEN_CONTROL);
    g_tokensRevoked++;
    return OS_EOK;
}

// ---------------------------------------------------------------------------
// usched on pthreads
// ---------------------------------------------------------------------------

static pthread_mutex_t g_driverLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_driverCondition;
static int             g_conditionReady;
static atomic_int      g_workers;

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    (void)mutex;
    assert(type == USCHED_MUTEX_PLAIN);
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
    assert(pthread_mutex_lock(&g_driverLock) == 0);
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
    assert(pthread_mutex_unlock(&g_driverLock) == 0);
}

void
usched_cnd_init(
    _In_ struct usched_cnd* condition)
{
    pthread_condattr_t attributes;

    // The driver has one condition for all devices.
    (void)condition;
    if (g_conditionReady) {
        return;
    }
    pthread_condattr_init(&attributes);
    pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    pthread_cond_init(&g_driverCondition, &attributes);
    g_conditionReady = 1;
}

void
usched_cnd_wait(
    _In_ struct usched_cnd* condition,
    _In_ struct usched_mtx* mutex)
{
    (void)condition;
    (void)mutex;
    g_jobsWaiting += t_isJob;
    pthread_cond_wait(&g_driverCondition, &g_driverLock);
    g_jobsWaiting -= t_isJob;
}

int
usched_cnd_timedwait(
    _In_ struct usched_cnd*     condition,
    _In_ struct usched_mtx*     mutex,
    _In_ const struct timespec* until)
{
    int result;

    (void)condition;
    (void)mutex;
    g_jobsWaiting += t_isJob;
    result = pthread_cond_timedwait(&g_driverCondition, &g_driverLock, until);
    g_jobsWaiting -= t_isJob;
    if (result == ETIMEDOUT) {
        errno = ETIME;
        return -1;
    }
    assert(result == 0);
    return 0;
}

void
usched_cnd_notify_all(
    _In_ struct usched_cnd* condition)
{
    (void)condition;
    pthread_cond_broadcast(&g_driverCondition);
}

int
usched_deadline_after_us(
    _In_  uint64_t         microseconds,
    _Out_ struct timespec* until)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    now.tv_sec += (time_t)(microseconds / 1000000U);
    now.tv_nsec += (long)(microseconds % 1000000U) * 1000L;
    if (now.tv_nsec >= 1000000000L) {
        now.tv_sec++;
        now.tv_nsec -= 1000000000L;
    }
    *until = now;
    return 0;
}

int
usched_job_sleep_us(
    _In_ uint64_t microseconds)
{
    __Sleep(microseconds);
    return 0;
}

struct JobStart {
    usched_task_fn Entry;
    void*          Argument;
};

static void*
__JobThread(
    _In_ void* argument)
{
    struct JobStart start = *(struct JobStart*)argument;

    free(argument);
    t_isJob = 1;
    start.Entry(start.Argument, NULL);
    atomic_fetch_sub(&g_workers, 1);
    return NULL;
}

uuid_t
usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    struct JobStart* start = malloc(sizeof(*start));
    pthread_t        thread;

    assert(start != NULL);
    start->Entry = entry;
    start->Argument = argument;
    atomic_fetch_add(&g_workers, 1);
    assert(pthread_create(&thread, NULL, __JobThread, start) == 0);
    assert(pthread_detach(thread) == 0);
    return 1;
}

// ---------------------------------------------------------------------------
// The event loop: the fast handler per interrupt, then the driver's event work
// ---------------------------------------------------------------------------

static oserr_t
__EventSignal(
    _In_ uuid_t handle)
{
    assert(handle == EVENT_HANDLE);
    return atomic_exchange(&g_eventCounter, 1) == 0 ? OS_EINCOMPLETE : OS_EOK;
}

static InterruptFunctionTable_t g_functions = { .EventSignal = __EventSignal };

static void*
__EventLoop(
    _In_ void* argument)
{
    InterruptResourceTable_t resources;
    oserr_t                  result;
    (void)argument;

    t_isEventLoop = 1;
    pthread_mutex_lock(&g_irqLock);
    while (!g_eventLoopStop) {
        if (!g_irqEnabled || (g_bus.Level ? (!g_level.PinHigh || g_level.Held) : g_edges == 0)) {
            pthread_cond_wait(&g_irqChanged, &g_irqLock);
            continue;
        }
        if (g_bus.Level) {
            g_level.Held = 1;
            g_level.Interrupts++;
        } else {
            g_edges--;
        }
        memset(&resources, 0, sizeof(resources));
        resources.Handler = g_handler;
        resources.HandleResource = EVENT_HANDLE;
        resources.MemoryResources[0].Address = g_handlerMemory;
        resources.MemoryResources[0].Length = sizeof(I2CHidInterruptShared_t);
        assert(g_handler(&g_functions, &resources) == IRQSTATUS_HANDLED);
        pthread_mutex_unlock(&g_irqLock);
        // The module's event loop: never waits for a transfer. A device
        // that stops in between no longer knows the descriptor.
        result = I2CHidDevicesHandleEvent(EVENT_FD);
        assert(result == OS_EOK || result == OS_ENOENT);
        pthread_mutex_lock(&g_irqLock);
        g_level.Taken++;
    }
    pthread_mutex_unlock(&g_irqLock);
    return NULL;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static int
__Buttons(void)
{
    int count;

    pthread_mutex_lock(&g_eventLock);
    count = g_buttons;
    pthread_mutex_unlock(&g_eventLock);
    return count;
}

// Waits until the driver has seen count buttons and the device has no
// report left.
static void
__WaitButtons(
    _In_ int count)
{
    double start = __Now();

    while (__Buttons() < count) {
        assert(__Now() - start < WAIT_LIMIT_MS / 1000.0);
        __Sleep(1000);
    }
}

// Waits until the model has written count tokens and nothing changed for
// 50 ms, so a round of reads is over.
static void
__WaitQuiet(void)
{
    int    last = -1;
    double start = __Now();

    while (1) {
        int count;

        __Sleep(50000);
        pthread_mutex_lock(&g_model.Lock);
        count = g_model.TokenCount;
        pthread_mutex_unlock(&g_model.Lock);
        if (count == last) {
            return;
        }
        last = count;
        assert(__Now() - start < WAIT_LIMIT_MS / 1000.0);
    }
}

// The tokens from index first on, joined by spaces.
static void
__Tokens(
    _In_  int    first,
    _Out_ char*  text,
    _In_  size_t size)
{
    size_t used = 0;

    text[0] = '\0';
    pthread_mutex_lock(&g_model.Lock);
    for (int i = first; i < g_model.TokenCount && used < size; i++) {
        used += (size_t)snprintf(&text[used], size - used, "%s%s", i == first ? "" : " ", g_model.Tokens[i]);
    }
    pthread_mutex_unlock(&g_model.Lock);
}

static int
__TokenCount(void)
{
    int count;

    pthread_mutex_lock(&g_model.Lock);
    count = g_model.TokenCount;
    pthread_mutex_unlock(&g_model.Lock);
    return count;
}

static int
__CountTokens(
    _In_ int         first,
    _In_ const char* token)
{
    int count = 0;

    pthread_mutex_lock(&g_model.Lock);
    for (int i = first; i < g_model.TokenCount; i++) {
        count += strcmp(g_model.Tokens[i], token) == 0;
    }
    pthread_mutex_unlock(&g_model.Lock);
    return count;
}

// An ordinary keyboard without report IDs: 8 modifier bits, a reserved byte
// and six key slots (the boot keyboard layout).
static const uint8_t g_keyboard[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65,
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00,
    0xC0
};

// A vendor collection as report 3, a keyboard as report 1 and a mouse as
// report 2, as built-in keyboards on I2C often have (from hid_core_test.c).
static const uint8_t g_keyboardWithIds[] = {
    0x06, 0x00, 0xFF, 0x09, 0x10, 0xA1, 0x01, 0x85, 0x03,
    0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02, 0xC0,
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
    0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65,
    0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xC0,
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02,
    0x09, 0x01, 0xA1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x95, 0x03, 0x75, 0x01, 0x81, 0x02,
    0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xC0, 0xC0
};

// A touchpad in the style of a precision touchpad: a digitizer collection
// (usage page 0x0D, usage 0x05 touch pad) as report 1, with a finger
// collection that holds a tip switch, a contact ID and X and Y.
static const uint8_t g_touchpad[] = {
    0x05, 0x0D, 0x09, 0x05, 0xA1, 0x01, 0x85, 0x01,
    0x09, 0x22, 0xA1, 0x02,
    0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x09, 0x51, 0x25, 0x7F, 0x75, 0x07, 0x95, 0x01, 0x81, 0x02,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26, 0xFF, 0x0F,
    0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
    0xC0, 0xC0
};

static const uint8_t g_pressA[8]   = { 0x00, 0x00, 0x04, 0, 0, 0, 0, 0 };
static const uint8_t g_pressAB[8]  = { 0x00, 0x00, 0x04, 0x05, 0, 0, 0, 0 };
static const uint8_t g_release[8]  = { 0 };

// Puts every fake back as for the laptop's keyboard ECKB, without report IDs.
static void
__Reset(void)
{
    pthread_mutex_lock(&g_model.Lock);
    memset(g_model.Queue, 0, sizeof(g_model.Queue));
    g_model.Head = 0;
    g_model.Count = 0;
    g_model.ResetAnswer = 0;
    g_model.LineHigh = 0;
    g_model.Absent = 0;
    g_model.RefuseCommands = 0;
    g_model.NoResetAnswer = 0;
    g_model.HoldThroughReset = 0;
    g_model.Endless = 0;
    g_model.Burst = 0;
    g_model.OverRead = 0;
    g_model.ControllerBusy = 0;
    g_model.FailReads = 0;
    g_model.FailLosesReport = 0;
    g_model.ReportOnPower = 0;
    g_model.BlockRead = 0;
    g_model.ReadBlocked = 0;
    g_model.Powered = 0;
    g_model.Busy = 0;
    g_model.SleepPauseUs = 0;
    g_model.TokenCount = 0;
    pthread_mutex_unlock(&g_model.Lock);
    pthread_mutex_lock(&g_irqLock);
    memset(&g_level, 0, sizeof(g_level));
    pthread_mutex_unlock(&g_irqLock);
    __SetDescriptor(0x0B05, 0x4B42, g_keyboard, sizeof(g_keyboard), 10);

    g_bus.Path = "\\_SB_.ECKB";
    g_bus.Controller = "\\_SB_.IC20";
    g_bus.Dsm = DsmRegister;
    g_dsmEvaluations = 0;
    g_bus.HasGpioPin = 1;
    g_bus.Routed = 1;
    g_bus.InterruptCount = 0;
    g_bus.Level = 0;
    g_bus.Shared = 0;
    g_bus.Address = TARGET;
    g_bus.TenBit = 0;
    g_bus.SecondI2c = 0;
    g_bus.QueueOnReserve = 0;
    g_bus.ControllerDriver = CONTROLLER_DRIVER;

    g_prepares = 0;
    g_stops = 0;
    g_irqDestroys = 0;
    g_edgesLost = 0;
    g_edgesLatched = 0;
    g_eventDuringDestroy = 0;
    g_answerLost = 0;
    g_abandoned = 0;
    g_buttons = 0;
    g_cursors = 0;
    g_stats = 0;
    pthread_mutex_lock(&g_logLock);
    g_lineCount = 0;
    pthread_mutex_unlock(&g_logLock);
}

// The worker sets its state before its thread ends, so the thread may
// still be leaving when the stop returns.
static void
__WaitWorkers(void)
{
    double start = __Now();

    while (atomic_load(&g_workers) != 0) {
        assert(__Now() - start < WAIT_LIMIT_MS / 1000.0);
        __Sleep(1000);
    }
}

static void
__Register(void)
{
    I2CHidDeviceRegister(DEVICE_ID, g_bus.Path);
}

// Stops the device and checks that it let go of everything.
static void
__Unregister(void)
{
    assert(I2CHidDeviceUnregister(DEVICE_ID) == OS_EOK);
    assert(!g_irqReserved && !g_shmCreated && g_tokensRevoked == 1);
    assert(g_stops == g_prepares);
    assert(I2CHidDeviceUnregister(DEVICE_ID) == OS_ENOENT);
    __WaitWorkers();
}

// A refused device: one error line that holds text, nothing held, nothing
// on the bus.
static void
__CheckRefused(
    _In_ const char* text)
{
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, text) == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_DEBUG) == 0);
    assert(g_prepares == 0 && g_stops == 0 && !g_irqReserved && !g_shmCreated);
    assert(__TokenCount() == 0);
    assert(!I2CHidDeviceServes(DEVICE_ID));
    assert(I2CHidDeviceUnregister(DEVICE_ID) == OS_ENOENT);
}

// A device whose start failed after DevicePrepare: one error line that
// holds text, everything given back.
static void
__CheckFailed(
    _In_ const char* text)
{
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, text) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, ": i2c ") == 0);
    assert(g_prepares == 1 && g_stops == 1 && !g_irqReserved && !g_shmCreated && g_tokensRevoked == 1);
    assert(!I2CHidDeviceServes(DEVICE_ID));
    assert(I2CHidDeviceUnregister(DEVICE_ID) == OS_ENOENT);
    __WaitWorkers();
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

// The laptop's keyboard on a good run: the transactions of the start in
// order, the start line, a key press that reaches the button event through
// the HID core, the first-report line once, then stop.
static void
__TestKeyboard(void)
{
    char tokens[512];
    int  mark;

    __Reset();
    __Register();
    __WaitQuiet();

    // The driver had deviced evaluate the _DSM once, before any transfer
    // (__AnswerDsm checks that), and read the register it answered.
    assert(g_dsmEvaluations == 1);

    // HID descriptor, SET_POWER(ON), RESET and its answer, SET_POWER(ON)
    // again, the report descriptor, then the first round of reads, which
    // finds no report.
    __Tokens(0, tokens, sizeof(tokens));
    printf("  start: %s\n", tokens);
    assert(strcmp(tokens, "D P0 R I0 P0 G I0") == 0);
    assert(__CountLevel(OSSYSLOGLEVEL_DEBUG) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG,
           "HID 23: i2c 0b05:4b42 at 0x15 on \\_SB_.IC20, keyboard, 1 report, up to 8 bytes") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    assert(g_irqReserved && g_irqIndex == 0 && g_edgesLost == 0);
    assert(I2CHidDeviceServes(DEVICE_ID));

    // Key A down, then up: each report is read, then "no report".
    mark = __TokenCount();
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    assert(g_keys[0] == VK_A && g_modifiers[0] == 0);
    __QueueReport(g_release, sizeof(g_release));
    __WaitButtons(2);
    assert(g_keys[1] == VK_A && g_modifiers[1] == VK_MODIFIER_RELEASED);
    __WaitQuiet();
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "I10 I0 I10 I0") == 0);

    // One first-report line, and nothing for the second report.
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "HID 23: first input report, 8 bytes, key usage 0x4") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_DEBUG) == 2);

    // stat names one keyboard.
    ctt_input_stat_invocation(&(struct gracht_message) { .client = 1 }, DEVICE_ID);
    assert(g_stats == 1 && g_statTypes[0] == CTT_INPUT_TYPE_KEYBOARD);

    // Stop: SET_POWER(SLEEP), and every resource back.
    mark = __TokenCount();
    __Unregister();
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "P1") == 0 && !g_model.Powered);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    puts("I2C HID: the keyboard starts, a key press reaches the button event, stop puts it to sleep");
}

// A descriptor with report IDs: the ID stays at the start of the report for
// the HID core, a key press and a mouse report both arrive.
static void
__TestReportIds(void)
{
    const uint8_t press[]  = { 1, 0x00, 0x00, 0x04, 0, 0, 0, 0, 0 };
    const uint8_t mouse[]  = { 2, 0x00, 5, 0xFB };

    __Reset();
    __SetDescriptor(0x0B05, 0x4B42, g_keyboardWithIds, sizeof(g_keyboardWithIds), 11);
    __Register();
    __WaitQuiet();
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "HID 23: i2c 0b05:4b42 at 0x15 on \\_SB_.IC20, other (0xff00:0x10) + "
                                             "keyboard + pointer, 3 reports, up to 9 bytes") == 1);
    __QueueReport(press, sizeof(press));
    __WaitButtons(1);
    assert(g_keys[0] == VK_A && g_modifiers[0] == 0);

    // A report shorter than the longest: the core reads the rest as zeros.
    __QueueReport(mouse, sizeof(mouse));
    __WaitQuiet();
    assert(g_cursors == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __Unregister();
    puts("I2C HID: reports with report IDs reach the keyboard and the pointer");
}

// Two reports behind one edge: the line stays asserted after the first, so
// no second edge comes. The driver reads both before it waits.
static void
__TestTwoQueuedReports(void)
{
    char tokens[256];
    int  mark;

    __Reset();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    __QueueReports(g_pressA, g_pressAB, sizeof(g_pressA));
    __WaitButtons(2);
    __WaitQuiet();
    assert(g_keys[0] == VK_A && g_keys[1] == VK_B);
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "I10 I10 I0") == 0);
    __Unregister();
    puts("I2C HID: two reports behind one edge are both read before the driver waits");
}

// Reports whose length field does not fit: longer than the read, and
// shorter than the field itself. Both are dropped and counted, with one
// warning for all of them, and the next good report is handled.
static void
__TestBadLengths(void)
{
    __Reset();
    __Register();
    __WaitQuiet();
    __QueueReportWithLength(g_pressA, sizeof(g_pressA), 0x4000);
    __WaitQuiet();
    __QueueReportWithLength(g_pressA, sizeof(g_pressA), 1);
    __WaitQuiet();
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    assert(g_buttons == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "a report of length 16384 does not fit the 10 bytes read") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __Unregister();
    puts("I2C HID: bad report lengths are dropped with one warning");
}

// A read that ends early on the bus: counted, one warning, and the round
// goes on, so the report behind it still arrives.
static void
__TestShortRead(void)
{
    char tokens[256];
    int  mark;

    __Reset();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "X I10 I0") == 0);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "reading an input report failed: the transaction timed out "
                                               "on the bus") == 1);

    // A second one is only counted.
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_release, sizeof(g_release));
    __WaitButtons(2);
    __WaitQuiet();
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __Unregister();
    puts("I2C HID: a short read is counted, logged once, and the round goes on");
}

// A device that never stops giving reports keeps its pin asserted, so no
// edge comes after a round ends at its limit. The worker starts the rounds
// itself, 10 in a row, then logs once that the input has stopped. Once the
// device lets its pin go, its next report flows again.
static void
__TestEndlessReports(void)
{
    int mark;

    __Reset();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.Endless = 1;
    __UpdateLine();
    pthread_mutex_unlock(&g_model.Lock);
    __WaitQuiet();
    assert(__CountTokens(mark, "I3") == (int)(EXPECTED_READS_PER_INTERRUPT * EXPECTED_RETRY_ROUNDS));
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "HID 23: \\_SB_.ECKB 0b05:4b42: its input has stopped: the device "
                        "still gave reports after 64 reads in each of the last 10 rounds") == 1);
    ctt_input_stat_invocation(&(struct gracht_message) { .client = 1 }, DEVICE_ID);
    assert(g_stats == 1 && g_statTypes[0] == CTT_INPUT_TYPE_INVALID);

    // The device lets its pin go. Its next report gives an edge and flows.
    pthread_mutex_lock(&g_model.Lock);
    g_model.Endless = 0;
    __UpdateLine();
    pthread_mutex_unlock(&g_model.Lock);
    g_buttons = 0;
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    ctt_input_stat_invocation(&(struct gracht_message) { .client = 1 }, DEVICE_ID);
    assert(g_stats == 2 && g_statTypes[1] == CTT_INPUT_TYPE_KEYBOARD);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);

    // A second stop of the input is only counted.
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.Endless = 1;
    __UpdateLine();
    pthread_mutex_unlock(&g_model.Lock);
    __WaitQuiet();
    assert(__CountTokens(mark, "I3") == (int)(EXPECTED_READS_PER_INTERRUPT * EXPECTED_RETRY_ROUNDS));
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    __Unregister();
    puts("I2C HID: a device that never stops reporting gets 10 rounds, then one line, and flows again later");
}

// A queue longer than one round: the round ends at its limit with reports
// left and the pin asserted. The next round, without an edge, reads the
// rest and the "no report".
static void
__TestLongQueue(void)
{
    char tokens[16];
    int  mark;

    __Reset();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.Burst = 70;
    __UpdateLine();
    pthread_mutex_unlock(&g_model.Lock);
    __WaitQuiet();
    assert(__CountTokens(mark, "I3") == 70);
    pthread_mutex_lock(&g_model.Lock);
    snprintf(tokens, sizeof(tokens), "%s", g_model.Tokens[g_model.TokenCount - 1]);
    pthread_mutex_unlock(&g_model.Lock);
    assert(strcmp(tokens, "I0") == 0);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 0 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 0);
    __Unregister();
    puts("I2C HID: a report left after the read limit is read by the next round, without an edge");
}

// Three failed reads end a round while a key report waits and the pin stays
// asserted. The next round reads it.
static void
__TestFailedRoundRetried(void)
{
    char tokens[256];
    int  mark;

    __Reset();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 3;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "X X X I10 I0") == 0);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __Unregister();
    puts("I2C HID: a round of failed reads is followed by another, and the waiting key arrives");
}

// Reads that keep failing: 10 rounds of 3 failed reads, then one line.
static void
__TestReadsKeepFailing(void)
{
    int mark;

    __Reset();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 1000;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitQuiet();
    assert(__CountTokens(mark, "X") == 3 * (int)EXPECTED_RETRY_ROUNDS);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "its input has stopped: 3 reads in a row failed on the bus in each "
                                             "of the last 10 rounds") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 1);
    assert(g_buttons == 0);
    __Unregister();
    puts("I2C HID: reads that keep failing stop the input after 10 rounds, with one line");
}

// The controller's driver does not answer a read while the device runs:
// the buffer is lost, the input stops with one line, and the stop still
// gives everything back.
static void
__TestBufferLostWhileRunning(void)
{
    __Reset();
    __Register();
    __WaitQuiet();
    g_answerLost = 1;
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitQuiet();
    assert(g_abandoned == 1 && g_buttons == 0);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "reading an input report failed: the driver of \\_SB_.IC20 did "
                                               "not answer within 10000 ms") == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "its input has stopped: an earlier transfer was never answered") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 1);
    __Unregister();
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "SET_POWER(SLEEP) at stop failed: an earlier transfer on "
                                             "\\_SB_.IC20 was never answered") == 1);
    puts("I2C HID: a read without an answer stops the input with one line, the stop still cleans up");
}

// A controller driver that says it read more bytes than asked for: the read
// counts as failed, its bytes are not used.
static void
__TestOverRead(void)
{
    __Reset();
    __Register();
    __WaitQuiet();
    pthread_mutex_lock(&g_model.Lock);
    g_model.OverRead = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitQuiet();
    assert(g_buttons == 0);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "reading an input report failed: the answer of the driver of "
                                               "\\_SB_.IC20 could not be read") == 1);
    __Unregister();
    puts("I2C HID: an answer with more bytes than asked for is not used");
}

// The pin was asserted before the driver turned the line on, and stays
// asserted through the RESET, so no edge ever comes. The reset times out
// with one warning, the read after it empties the device, and the next key
// press gives an edge.
static void
__TestLineAssertedBeforeStart(void)
{
    char   tokens[256];
    double start;

    __Reset();
    pthread_mutex_lock(&g_model.Lock);
    g_model.HoldThroughReset = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    assert(g_edgesLost == 1);

    start = __Now();
    __Register();
    __WaitQuiet();
    assert(__Now() - start >= 0.9);
    __Tokens(0, tokens, sizeof(tokens));
    assert(strcmp(tokens, "D P0 R I0 P0 G I0") == 0);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "no interrupt with the reset report within 1000 ms") == 1);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "HID 23: i2c 0b05:4b42") == 1);

    // The stale key from before the reset is gone. A new press arrives.
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    assert(g_keys[0] == VK_A);
    __Unregister();
    puts("I2C HID: a line asserted before the start is emptied after the reset, the next key gives an edge");
}

// A device that never answers the RESET: one warning after 1 second, the
// start goes on as in Linux. The interrupt of a report before the RESET
// does not count as its answer.
static void
__TestResetNoAnswer(void)
{
    char tokens[256];

    __Reset();
    pthread_mutex_lock(&g_model.Lock);
    g_model.NoResetAnswer = 1;
    g_model.ReportOnPower = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __Register();
    __WaitQuiet();
    __Tokens(0, tokens, sizeof(tokens));
    assert(strcmp(tokens, "D P0 R I0 P0 G I0") == 0);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    assert(I2CHidDeviceServes(DEVICE_ID));
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __Unregister();
    puts("I2C HID: a reset without an answer gives one warning, the device still works");
}

// HID descriptors the driver refuses, and a device that does not answer.
static void
__TestDescriptors(void)
{
    __Reset();
    g_model.Descriptor[0] = 32;
    __Register();
    __CheckFailed("HID 23: \\_SB_.ECKB: reading the HID descriptor at register 0x1 failed: "
                  "its length field is 32, not 30");
    assert(__TokenCount() == 1);

    __Reset();
    g_model.Descriptor[3] = 0x02;
    __Register();
    __CheckFailed("failed: version 0x0200, the driver knows 0x0100");

    __Reset();
    __SetDescriptor(0x0B05, 0x4B42, g_keyboard, sizeof(g_keyboard), 1);
    __Register();
    __CheckFailed("failed: input reports of up to 1 bytes");

    __Reset();
    pthread_mutex_lock(&g_model.Lock);
    g_model.Absent = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __Register();
    __CheckFailed("HID 23: \\_SB_.ECKB: reading the HID descriptor at register 0x1 failed: no answer at "
                  "address 0x15 on \\_SB_.IC20 (NACK on the address: no device answers at that address)");

    __Reset();
    g_answerLost = 1;
    __Register();
    __CheckFailed("failed: the driver of \\_SB_.IC20 did not answer within 10000 ms");
    assert(g_abandoned == 1);
    puts("I2C HID: bad HID descriptors and a missing device are refused with one line");
}

// A device that refuses SET_POWER after its interrupt was set up: one line,
// and the interrupt is given back.
static void
__TestPowerRefused(void)
{
    __Reset();
    pthread_mutex_lock(&g_model.Lock);
    g_model.RefuseCommands = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __Register();
    __CheckFailed("HID 23: \\_SB_.ECKB 0b05:4b42: SET_POWER(ON) failed: the device refused a written byte "
                  "(NACK on data)");
    assert(g_irqDestroys == 1);
    // The first SET_POWER(ON) is sent once more, as in Linux.
    assert(__CountTokens(0, "N") == 2);
    puts("I2C HID: a refused SET_POWER(ON) is retried once, then the device is given back");
}

// Devices the driver can't serve, refused with one line before anything is
// taken (I14).
static void
__TestRefusals(void)
{
    __Reset();
    g_bus.Routed = 0;
    __Register();
    __CheckRefused("HID 23: \\_SB_.ECKB: its GpioInt pin has no interrupt line");

    __Reset();
    g_bus.Routed = 0;
    g_bus.HasGpioPin = 0;
    __Register();
    __CheckRefused("its _CRS has no interrupt, the driver does not poll (I14)");

    // The _DSM answers that give no register (as the walk of the bus left
    // the register out before) and the answers about the request itself.
    // Each is refused with one line before anything is taken.
    __Reset();
    g_bus.Dsm = DsmMissing;
    __Register();
    __CheckRefused("HID 23: \\_SB_.ECKB: it has no _DSM, so the register of its HID descriptor is not known");
    assert(g_dsmEvaluations == 1);

    __Reset();
    g_bus.Dsm = DsmFails;
    __Register();
    __CheckRefused("its HID _DSM failed (deviced logs the AML error)");

    __Reset();
    g_bus.Dsm = DsmBuffer;
    __Register();
    __CheckRefused("its HID _DSM answered no 16-bit register (value type 3)");

    __Reset();
    g_bus.Dsm = DsmTooLarge;
    __Register();
    __CheckRefused("its HID _DSM answered no 16-bit register (value type 1)");

    __Reset();
    g_bus.Dsm = DsmNothing;
    __Register();
    __CheckRefused("its HID _DSM answered no 16-bit register (value type 0)");

    // No retry: the start refuses the device, as for a failed connections
    // request.
    __Reset();
    g_bus.Dsm = DsmTimeout;
    __Register();
    __CheckRefused("evaluating its HID _DSM failed (6)");
    assert(g_dsmEvaluations == 1);

    __Reset();
    g_bus.Dsm = DsmBusy;
    __Register();
    __CheckRefused("evaluating its HID _DSM failed (10)");

    __Reset();
    g_bus.ControllerDriver = UUID_INVALID;
    __Register();
    __CheckRefused("its I2C controller \\_SB_.IC20 has no driver");

    // An Interrupt descriptor serves when no pin has a route.
    __Reset();
    g_bus.Routed = 0;
    g_bus.InterruptCount = 1;
    __Register();
    __WaitQuiet();
    assert(I2CHidDeviceServes(DEVICE_ID) && g_irqIndex == 0);
    __Unregister();
    puts("I2C HID: no route, no interrupt, no usable _DSM answer and no controller driver are refused with "
         "one line");
}

static void*
__UnregisterThread(
    _In_ void* argument)
{
    *(oserr_t*)argument = I2CHidDeviceUnregister(DEVICE_ID);
    return NULL;
}

// A stop while a read is on the bus: the stop waits for the read, no read
// comes after it, then the device is put to sleep and given back.
static void
__TestStopDuringRead(void)
{
    pthread_t thread;
    oserr_t   result = OS_EUNKNOWN;
    char      tokens[256];
    int       mark;

    __Reset();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.BlockRead = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    pthread_mutex_lock(&g_model.Lock);
    while (!g_model.ReadBlocked) {
        pthread_cond_wait(&g_model.Changed, &g_model.Lock);
    }
    pthread_mutex_unlock(&g_model.Lock);

    assert(pthread_create(&thread, NULL, __UnregisterThread, &result) == 0);
    __Sleep(100000);
    // The stop waits for the read.
    assert(result == OS_EUNKNOWN && g_irqReserved);
    pthread_mutex_lock(&g_model.Lock);
    g_model.BlockRead = 0;
    pthread_cond_broadcast(&g_model.Changed);
    pthread_mutex_unlock(&g_model.Lock);
    assert(pthread_join(thread, NULL) == 0);
    assert(result == OS_EOK);
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "I10 P1") == 0);
    assert(!g_irqReserved && !g_shmCreated && g_stops == 1);
    __WaitWorkers();
    puts("I2C HID: a stop during a read waits for it, reads no more, then puts the device to sleep");
}

// The touchpad binds through PNP0C50 too. Its descriptor is parsed and
// described, and it starts without a warning. Stage N7 decides what its
// reports become.
static void
__TestTouchpad(void)
{
    __Reset();
    g_bus.Path = "\\_SB_.TCPD";
    g_bus.Controller = "\\_SB_.I2C1";
    __SetDescriptor(0x2808, 0x0219, g_touchpad, sizeof(g_touchpad), 2 + 6);
    __Register();
    __WaitQuiet();
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "HID 23: i2c 2808:0219 at 0x15 on \\_SB_.I2C1, other (0xd:0x5), "
                                             "1 report, up to 6 bytes") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    // stat answers with one event. Its type is left out: the core takes
    // the usage 0x05 of the digitizer page for the gamepad usage of the
    // generic desktop page, which is the core's matter and stage N7's.
    ctt_input_stat_invocation(&(struct gracht_message) { .client = 1 }, DEVICE_ID);
    assert(g_stats == 1);
    __Unregister();
    puts("I2C HID: a touchpad-style device is parsed and described and binds without a warning");
}

// A device whose controller is gone at stop: the SET_POWER(SLEEP) fails
// with one debug line, and everything is still given back.
static void
__TestStopWithoutBus(void)
{
    __Reset();
    __Register();
    __WaitQuiet();
    pthread_mutex_lock(&g_model.Lock);
    g_model.Absent = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __Unregister();
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "SET_POWER(SLEEP) at stop failed: no answer at address 0x15") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    puts("I2C HID: a stop without an answer from the device still gives everything back");
}

// The controller's own OS_ETIMEOUT (its setup still waits for the bus) is
// told apart from an answer that never came.
static void
__TestControllerBusy(void)
{
    __Reset();
    pthread_mutex_lock(&g_model.Lock);
    g_model.ControllerBusy = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __Register();
    __CheckFailed("HID 23: \\_SB_.ECKB: reading the HID descriptor at register 0x1 failed: the setup of "
                  "\\_SB_.IC20 still waits for its bus");
    assert(g_abandoned == 0);
    puts("I2C HID: the controller's OS_ETIMEOUT is told apart from a lost answer");
}

// Connections the driver refuses before it takes anything, and a second
// I2C connection that must not replace the first.
static void
__TestConnections(void)
{
    __Reset();
    g_bus.Address = 0x05;
    __Register();
    __CheckRefused("HID 23: \\_SB_.ECKB: its I2C address 0x5 is reserved by the I2C specification");

    __Reset();
    g_bus.Address = 0x78;
    __Register();
    __CheckRefused("its I2C address 0x78 is reserved by the I2C specification");

    __Reset();
    g_bus.TenBit = 1;
    __Register();
    __CheckRefused("its I2C address 0x15 has 10 bits, the I2C contract takes 7-bit addresses only");

    __Reset();
    g_bus.Shared = 1;
    __Register();
    __CheckRefused("interrupt line 0 (GSIV 751) is shared");

    __Reset();
    g_bus.Shared = 1;
    g_bus.Level = 1;
    __Register();
    __CheckRefused("interrupt line 0 (GSIV 751) is shared");

    // With both an Interrupt descriptor and a routed pin the descriptor is
    // the interrupt, as in Linux. The pin would be line 1.
    __Reset();
    g_bus.InterruptCount = 1;
    __Register();
    __WaitQuiet();
    assert(I2CHidDeviceServes(DEVICE_ID) && g_irqIndex == 0);
    __Unregister();

    // The model fails on any controller but the first connection's.
    __Reset();
    g_bus.SecondI2c = 1;
    __Register();
    __WaitQuiet();
    assert(I2CHidDeviceServes(DEVICE_ID));
    __Unregister();
    puts("I2C HID: reserved and 10-bit addresses and a shared line are refused, the first I2C connection is kept");
}

// An edge that the interrupt controller latched while the line was reserved
// but not enabled is delivered at enable, and does not count as the answer
// to the RESET that comes later.
static void
__TestEdgeBeforeEnable(void)
{
    char tokens[256];

    __Reset();
    g_bus.QueueOnReserve = 1;
    __Register();
    __WaitQuiet();
    __Tokens(0, tokens, sizeof(tokens));
    assert(strcmp(tokens, "D P0 R I0 P0 G I0") == 0);
    assert(g_edgesLost == 0);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __Unregister();
    puts("I2C HID: an edge latched before the line was enabled is harmless");
}

// Two stops of one device while its worker reads: one tears it down, the
// other waits for that and returns its result. The device is put to sleep,
// its interrupt destroyed and its memory freed once.
static void
__TestTwoStops(void)
{
    pthread_t threads[2];
    oserr_t   results[2] = { OS_EUNKNOWN, OS_EUNKNOWN };

    // The SET_POWER(SLEEP) of the teardown takes 100 ms, so a second
    // teardown would send its own while the first runs, and fail the
    // model's check of one transfer at a time.
    __Reset();
    pthread_mutex_lock(&g_model.Lock);
    g_model.SleepPauseUs = 100000;
    pthread_mutex_unlock(&g_model.Lock);
    __Register();
    __WaitQuiet();
    pthread_mutex_lock(&g_model.Lock);
    g_model.BlockRead = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    pthread_mutex_lock(&g_model.Lock);
    while (!g_model.ReadBlocked) {
        pthread_cond_wait(&g_model.Changed, &g_model.Lock);
    }
    pthread_mutex_unlock(&g_model.Lock);

    assert(pthread_create(&threads[0], NULL, __UnregisterThread, &results[0]) == 0);
    assert(pthread_create(&threads[1], NULL, __UnregisterThread, &results[1]) == 0);
    __Sleep(100000);
    pthread_mutex_lock(&g_model.Lock);
    g_model.BlockRead = 0;
    pthread_cond_broadcast(&g_model.Changed);
    pthread_mutex_unlock(&g_model.Lock);
    assert(pthread_join(threads[0], NULL) == 0 && pthread_join(threads[1], NULL) == 0);
    assert(results[0] == OS_EOK && results[1] == OS_EOK);
    assert(__CountTokens(0, "P1") == 1 && g_irqDestroys == 1 && g_stops == 1);
    assert(!g_irqReserved && !g_shmCreated);
    __WaitWorkers();
    puts("I2C HID: two stops of one device tear it down once");
}

// An event that the module's event loop took just before the interrupt was
// destroyed, and one that comes after the stop: both are the driver's and
// never reach the IPC server. The descriptor stays open until unload.
static void
__TestEventDuringRelease(void)
{
    int closes;

    __Reset();
    __Register();
    __WaitQuiet();
    closes = g_closes;
    g_eventDuringDestroy = 1;
    __Unregister();
    assert(g_eventDuringDestroy == 0);
    assert(I2CHidDevicesHandleEvent(EVENT_FD) == OS_EOK);
    assert(g_closes == closes);
    puts("I2C HID: events of a stopping device's descriptor are swallowed, never passed on");
}

// Puts every fake back as for the touchpad of a PC: an Interrupt descriptor
// with a level line and no GpioInt pin. The keyboard's descriptor stays, as its
// reports are easy to see.
static void
__ResetLevel(void)
{
    __Reset();
    g_bus.Path = "\\_SB_.PCI0.I2C1.TPD0";
    g_bus.HasGpioPin = 0;
    g_bus.Routed = 0;
    g_bus.InterruptCount = 1;
    g_bus.Level = 1;
}

// Every interrupt so far was ended once, and the line is not held.
static void
__CheckAllDone(
    _In_ int interrupts)
{
    pthread_mutex_lock(&g_irqLock);
    printf("  level line: %d interrupts, %d done\n", g_level.Interrupts, g_level.Acknowledges);
    assert(g_level.Interrupts == interrupts && g_level.Acknowledges == interrupts && !g_level.Held);
    pthread_mutex_unlock(&g_irqLock);
}

// The start and two keys on a level line: one read per interrupt, "done" after
// each, and no read without an interrupt.
static void
__TestLevelLine(void)
{
    char tokens[512];
    int  mark;

    __ResetLevel();
    __Register();
    __WaitQuiet();
    __Tokens(0, tokens, sizeof(tokens));
    printf("  start: %s\n", tokens);
    assert(strcmp(tokens, "D P0 R I0 P0 G") == 0);
    __CheckAllDone(1);
    assert(__CountLevel(OSSYSLOGLEVEL_DEBUG) == 2);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "HID 23: \\_SB_.PCI0.I2C1.TPD0: interrupt line 0 (GSIV 751) is level "
                                             "triggered, the driver reads one report per interrupt") == 1);

    mark = __TokenCount();
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    __CheckAllDone(2);

    // Two reports at once: the line fires again for the second.
    __QueueReports(g_pressAB, g_release, sizeof(g_pressAB));
    __WaitButtons(4);
    __WaitQuiet();
    __CheckAllDone(4);
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "I10 I10 I10") == 0);

    // A report that is dropped ends its interrupt too.
    __QueueReportWithLength(g_pressA, sizeof(g_pressA), 0x4000);
    __WaitQuiet();
    __CheckAllDone(5);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __Unregister();
    assert(!g_level.HeldAtDestroy);
    puts("I2C HID: a level line gives one read per interrupt, and each interrupt is ended once");
}

// Interrupts that come while the device starts. One before the RESET gets its
// read before the RESET, or the line would stay masked and the answer would
// never come. One after the RESET's answer waits for the worker.
static void
__TestLevelLineDuringStart(void)
{
    char   tokens[256];
    double start;

    // The pin is asserted before the driver takes the line. This costs no wait,
    // unlike on an edge line.
    __ResetLevel();
    __QueueReport(g_pressA, sizeof(g_pressA));
    start = __Now();
    __Register();
    assert(__Now() - start < 0.9);
    __WaitQuiet();
    __Tokens(0, tokens, sizeof(tokens));
    assert(strcmp(tokens, "D P0 I10 R I0 P0 G") == 0);
    __CheckAllDone(2);
    assert(g_buttons == 0 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 0);
    __Unregister();

    // The read of an interrupt before the RESET fails. The device keeps its pin
    // asserted, so the line fires again.
    __ResetLevel();
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __Register();
    __WaitQuiet();
    assert(I2CHidDeviceServes(DEVICE_ID) && __CountTokens(0, "X") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 0 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    assert(g_level.Interrupts == g_level.Acknowledges && !g_level.Held);
    __Unregister();

    __ResetLevel();
    pthread_mutex_lock(&g_model.Lock);
    g_model.ReportOnPower = 2;
    pthread_mutex_unlock(&g_model.Lock);
    __Register();
    __WaitQuiet();
    __Tokens(0, tokens, sizeof(tokens));
    assert(strcmp(tokens, "D P0 R I0 P0 G I10") == 0);
    __CheckAllDone(2);
    __Unregister();

    // A RESET without an answer: no read without an interrupt after the wait.
    __ResetLevel();
    pthread_mutex_lock(&g_model.Lock);
    g_model.NoResetAnswer = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __Register();
    __WaitQuiet();
    __Tokens(0, tokens, sizeof(tokens));
    assert(strcmp(tokens, "D P0 R P0 G") == 0);
    assert(__CountLines(OSSYSLOGLEVEL_WARNING, "no interrupt with the reset report within 1000 ms") == 1);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    __CheckAllDone(1);
    __Unregister();
    puts("I2C HID: interrupts of a level line during the start are read and ended");
}

// Failed reads on a level line: each interrupt is ended, 10 ms after its read.
static void
__TestLevelLineFailedReads(void)
{
    double start;
    char   tokens[256];
    int    mark;

    __ResetLevel();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 6;
    pthread_mutex_unlock(&g_model.Lock);
    start = __Now();
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    assert(__Now() - start >= 0.06);
    __WaitQuiet();
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "X X X X X X I10") == 0);
    __CheckAllDone(8);

    // A good read in between starts the count of failed reads again.
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 6;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_release, sizeof(g_release));
    __WaitButtons(2);
    __WaitQuiet();
    __CheckAllDone(15);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 0);

    // 25 in a row: one line after the tenth, and the input flows again after.
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 25;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(3);
    __WaitQuiet();
    __CheckAllDone(41);
    assert(__CountLevel(OSSYSLOGLEVEL_WARNING) == 1 && __CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "its input has stopped: the last 10 reads failed on the bus, the driver "
                                             "reads again at the device's next interrupt") == 1);
    ctt_input_stat_invocation(&(struct gracht_message) { .client = 1 }, DEVICE_ID);
    assert(g_stats == 1 && g_statTypes[0] == CTT_INPUT_TYPE_KEYBOARD);
    __Unregister();
    puts("I2C HID: a failed read ends its interrupt after a pause, and the report behind it arrives");
}

// A device that fails a read and then has nothing more to say. Its pin is let go,
// so no interrupt comes back, and the driver must not read again on its own.
static void
__TestLevelLineFailedReadAlone(void)
{
    char tokens[64];
    int  mark;

    __ResetLevel();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.FailReads = 1;
    g_model.FailLosesReport = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    // Ten times the pause after a failed read, then until nothing changes.
    __Sleep(100000);
    __WaitQuiet();
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "X") == 0);
    __CheckAllDone(2);

    // The next report has its own interrupt and one read.
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "X I10") == 0);
    __CheckAllDone(3);
    __Unregister();
    puts("I2C HID: a failed read on a level line is not repeated without an interrupt");
}

// The end of one interrupt, asked for twice: the kernel is told once. The
// driver has no path that asks twice, so the test calls the function itself. The
// worker waits meanwhile, so this thread is the only one that ends interrupts.
static void
__TestLevelLineDoneOnce(void)
{
    __ResetLevel();
    __Register();
    __WaitQuiet();
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    __CheckAllDone(2);
    assert(g_device->Interrupt.Hold == I2C_HID_HOLD_NONE);

    // The worker ended it. A second end has no interrupt.
    I2CHidDeviceFinishInterrupt(g_device, I2C_HID_READ_ONE);
    __CheckAllDone(2);
    assert(g_device->Interrupt.Hold == I2C_HID_HOLD_NONE);

    // The next interrupt is ended as usual.
    __QueueReport(g_release, sizeof(g_release));
    __WaitButtons(2);
    __WaitQuiet();
    __CheckAllDone(3);
    __Unregister();
    puts("I2C HID: an interrupt of a level line is ended once, also when its end is asked for twice");
}

// A device that always has a report: every report has its own interrupt and
// no limit ends it. The stop still works.
static void
__TestLevelLineEndless(void)
{
    __ResetLevel();
    __Register();
    __WaitQuiet();
    pthread_mutex_lock(&g_model.Lock);
    g_model.Endless = 1;
    __UpdateLine();
    pthread_mutex_unlock(&g_model.Lock);
    __Sleep(200000);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 0);
    __Unregister();
    assert(__CountTokens(0, "I3") > 20);
    // The reset answer has the one interrupt more. A read that a stop meets
    // leaves its interrupt for the destroy.
    assert(g_level.Interrupts - g_level.Acknowledges <= 1);
    assert(__CountTokens(0, "I3") <= g_level.Interrupts);
    puts("I2C HID: a device that never stops reporting gets one interrupt per read on a level line");
}

// The read buffer is lost: the device can't be read any more, so the line
// stays masked. Unmasking it would give interrupts without end. The destroy
// ends the hold.
static void
__TestLevelLineBufferLost(void)
{
    __ResetLevel();
    __Register();
    __WaitQuiet();
    g_answerLost = 1;
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitQuiet();
    assert(g_level.Interrupts == 2 && g_level.Acknowledges == 1 && g_level.Held);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "its input has stopped: an earlier transfer was never answered") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 1);
    __Unregister();
    assert(g_level.HeldAtDestroy);
    puts("I2C HID: a level line stays masked once the device can't be read any more");
}

// The kernel refuses to end the interrupt: one line, and the input has stopped.
static void
__TestLevelLineDoneFails(void)
{
    __ResetLevel();
    __Register();
    __WaitQuiet();
    pthread_mutex_lock(&g_irqLock);
    g_level.AcknowledgeResult = OS_EPERMISSIONS;
    pthread_mutex_unlock(&g_irqLock);
    __QueueReport(g_pressA, sizeof(g_pressA));
    __WaitButtons(1);
    __WaitQuiet();
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 1);
    assert(__CountLines(OSSYSLOGLEVEL_ERROR, "HID 23: \\_SB_.PCI0.I2C1.TPD0 0b05:4b42: interrupt line 0 could not be "
                                             "unmasked") == 1);
    ctt_input_stat_invocation(&(struct gracht_message) { .client = 1 }, DEVICE_ID);
    assert(g_stats == 1 && g_statTypes[0] == CTT_INPUT_TYPE_INVALID);
    __Unregister();
    puts("I2C HID: a level line that can't be unmasked gives one line, and the stop cleans up");
}

// A stop while the read of a level interrupt is on the bus: nothing unmasks
// the line after it, and the destroy ends the hold.
static void
__TestLevelLineStopDuringRead(void)
{
    pthread_t thread;
    oserr_t   result = OS_EUNKNOWN;
    char      tokens[256];
    int       mark;

    __ResetLevel();
    __Register();
    __WaitQuiet();
    mark = __TokenCount();
    pthread_mutex_lock(&g_model.Lock);
    g_model.BlockRead = 1;
    pthread_mutex_unlock(&g_model.Lock);
    __QueueReports(g_pressA, g_pressAB, sizeof(g_pressA));
    pthread_mutex_lock(&g_model.Lock);
    while (!g_model.ReadBlocked) {
        pthread_cond_wait(&g_model.Changed, &g_model.Lock);
    }
    pthread_mutex_unlock(&g_model.Lock);
    // The read is still on the bus, so nothing has ended its interrupt.
    assert(g_level.Interrupts == 2 && g_level.Acknowledges == 1);

    assert(pthread_create(&thread, NULL, __UnregisterThread, &result) == 0);
    __Sleep(100000);
    pthread_mutex_lock(&g_model.Lock);
    g_model.BlockRead = 0;
    pthread_cond_broadcast(&g_model.Changed);
    pthread_mutex_unlock(&g_model.Lock);
    assert(pthread_join(thread, NULL) == 0);
    assert(result == OS_EOK);
    __Tokens(mark, tokens, sizeof(tokens));
    assert(strcmp(tokens, "I10 P1") == 0);
    assert(g_level.Interrupts == 2 && g_level.Acknowledges == 1 && g_level.HeldAtDestroy);
    assert(!g_irqReserved && !g_shmCreated && g_stops == 1);
    __WaitWorkers();
    puts("I2C HID: a stop during the read of a level interrupt leaves the line to the destroy");
}

static void*
__RegisterThread(
    _In_ void* argument)
{
    (void)argument;
    __Register();
    return NULL;
}

// A stop while the start waits for the reset answer: the start ends at
// once, the start job gives everything back, the stop returns quickly.
static void
__TestStopDuringStart(void)
{
    pthread_t thread;
    double    start;
    char      tokens[256];

    __Reset();
    pthread_mutex_lock(&g_model.Lock);
    g_model.NoResetAnswer = 1;
    pthread_mutex_unlock(&g_model.Lock);
    assert(pthread_create(&thread, NULL, __RegisterThread, NULL) == 0);
    while (__CountTokens(0, "R") == 0) {
        __Sleep(1000);
    }

    start = __Now();
    assert(I2CHidDeviceUnregister(DEVICE_ID) == OS_EOK);
    assert(__Now() - start < 0.5);
    assert(pthread_join(thread, NULL) == 0);
    __Tokens(0, tokens, sizeof(tokens));
    assert(strcmp(tokens, "D P0 R P1") == 0);
    assert(__CountLines(OSSYSLOGLEVEL_DEBUG, "HID 23: \\_SB_.ECKB 0b05:4b42: stopped while it started") == 1);
    assert(__CountLevel(OSSYSLOGLEVEL_ERROR) == 0 && __CountLevel(OSSYSLOGLEVEL_WARNING) == 0);
    assert(!g_irqReserved && !g_shmCreated && g_stops == 1 && g_prepares == 1);
    assert(I2CHidDeviceUnregister(DEVICE_ID) == OS_ENOENT);
    puts("I2C HID: a stop during the reset wait ends the start at once and cleans up");
}

int
main(void)
{
    pthread_t eventLoop;
    int       closes;

    I2CHidDevicesInitialize();
    assert(pthread_create(&eventLoop, NULL, __EventLoop, NULL) == 0);

    __TestKeyboard();
    __TestReportIds();
    __TestTwoQueuedReports();
    __TestBadLengths();
    __TestShortRead();
    __TestEndlessReports();
    __TestLongQueue();
    __TestFailedRoundRetried();
    __TestReadsKeepFailing();
    __TestBufferLostWhileRunning();
    __TestOverRead();
    __TestControllerBusy();
    __TestConnections();
    __TestEdgeBeforeEnable();
    __TestTwoStops();
    __TestEventDuringRelease();
    __TestStopDuringStart();
    __TestLineAssertedBeforeStart();
    __TestResetNoAnswer();
    __TestDescriptors();
    __TestPowerRefused();
    __TestRefusals();
    __TestStopDuringRead();
    __TestTouchpad();
    __TestStopWithoutBus();
    __TestLevelLine();
    __TestLevelLineDuringStart();
    __TestLevelLineFailedReads();
    __TestLevelLineFailedReadAlone();
    __TestLevelLineDoneOnce();
    __TestLevelLineEndless();
    __TestLevelLineBufferLost();
    __TestLevelLineDoneFails();
    __TestLevelLineStopDuringRead();

    // The unload closes the descriptors of stopped devices.
    closes = g_closes;
    I2CHidDevicesReleaseAll();
    assert(g_closes > closes);

    pthread_mutex_lock(&g_irqLock);
    g_eventLoopStop = 1;
    pthread_cond_broadcast(&g_irqChanged);
    pthread_mutex_unlock(&g_irqLock);
    assert(pthread_join(eventLoop, NULL) == 0);
    puts("I2C HID: all cases passed");
    return 0;
}
