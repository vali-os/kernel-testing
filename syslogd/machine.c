/**
 * Copyright 2026, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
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
 * The machine that syslogd runs on, on a host (machine.h).
 */

#include <aio.h>
#include <ctt_serial_service_client.h>
#include <ddk/service/service.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/services/lookup.h>
#include <os/syslog.h>
#include <poll.h>
#include <stdarg.h>
#include <string.h>
#include <sys_device_service_client.h>
#include <sys_log_service_server.h>
#include "caller.h"
#include "console/fb.h"
#include "lock.h"
#include "machine.h"
#include "mapping_host.h"
#include "screen_session.h"

#define __DEVICED_ID   7U
#define __DEVICES_MAX  8
#define __EVENTS_MAX   32
#define __LOG_LINES    8192
#define __FRAME_RUN_MS 50U

// Color of a debug line on the screen, as 0xRRGGBB (console.c).
#define __DEBUG_COLOR 0x2ECC71U

extern const uint32_t g_fontHeight;
extern const uint32_t g_fontWidth;
extern const uint32_t g_fontCharCount;
extern const uint8_t  g_font[];
extern const uint16_t g_fontIndices[];

static void
__CopyRows(
    _In_ const struct DisplayTestRows* rows);

// Defined by main.c. The service runtime declares it the same way.
extern void ServiceInitialize(struct ServiceStartupOptions*);

struct __Device {
    uuid_t   DeviceId;
    uuid_t   DriverId;
    uint16_t Protocol;
};

/** One event of deviced on its way to syslogd. Protocol is zero for a removal. */
struct __DevicedEvent {
    uuid_t   DeviceId;
    uuid_t   DriverId;
    uint16_t Protocol;
};

struct __LogLine {
    enum OSSysLogLevel Level;
    uint64_t           Timestamp;
    char               Text[OSKERNELLOG_MESSAGE_MAX + 1];
};

/** The parts of the machine that no test looks at. */
static struct {
    struct __Device                         Devices[__DEVICES_MAX];
    int                                     DeviceCount;
    bool                                    DevicedSubscribed;
    struct __DevicedEvent                   Events[__EVENTS_MAX];
    int                                     EventCount;
    const struct sys_device_client_events*  DeviceHandlers;
    const struct ctt_display_client_events* DisplayHandlers;
    struct __LogLine                        Lines[__LOG_LINES];
    uint32_t                                LineCount;
    uint32_t                                FirstLine;
    int                                     Loop;          // what the event loop of syslogd waits for
    int                                     Module;        // what the display module waits for
    int                                     Answer;        // what an inhibit of the module waits for
    struct gracht_message*                  InhibitMessage;
    enum MachineCaller                      InhibitCaller;
    oserr_t                                 InhibitAnswer;
    uint32_t                                SerialWritten;
    struct gracht_message_context           LostCall;      // the last call without an answer
    bool                                    OldHandle;     // syslogd holds a handle of an ended driver
    int                                     Loops;         // event loops that were started
    bool                                    LoopsEnd;
    int                                     InhibitsWaiting;   // calls of the module on their way
    uuid_t                                  NextDriverId;
    size_t                                  CopyStride;    // of g_machine.Copy, in bytes
} g_parts;

struct Machine         g_machine;
struct DisplayTestLock g_displayTestLock;
uint32_t               g_displayTestErrors;
uint32_t               g_displayTestWarnings;

/////////////////////////////////////////////////////////////////////////////
// The kernel: its log and the framebuffer of the firmware.

static void
__AddLine(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        text)
{
    struct __LogLine* line;

    CHECK(g_parts.LineCount < __LOG_LINES);
    line = &g_parts.Lines[g_parts.LineCount++];
    line->Level     = level;
    line->Timestamp = JobsNow() * NSEC_PER_MSEC;
    snprintf(&line->Text[0], sizeof(line->Text), "%s", text);
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format, ...)
{
    va_list arguments;
    char    text[OSKERNELLOG_MESSAGE_MAX + 1];

    va_start(arguments, format);
    vsnprintf(&text[0], sizeof(text), format, arguments);
    va_end(arguments);
    __AddLine(level, &text[0]);
    if (getenv("SYSLOGD_TEST_VERBOSE") != NULL) {
        fprintf(stderr, "%6llu %d %s\n", (unsigned long long)JobsNow(), (int)level, &text[0]);
    }
    g_machine.Errors += level == OSSYSLOGLEVEL_ERROR;
    g_machine.Warnings += level == OSSYSLOGLEVEL_WARNING;
}

void
MachineLog(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        text)
{
    __AddLine(level, text);
}

void
MachineTrimLog(
    _In_ uint32_t keep)
{
    CHECK(keep <= g_parts.LineCount);
    g_parts.FirstLine = g_parts.LineCount - keep;
}

bool
MachineLogged(
    _In_ const char* text)
{
    for (uint32_t i = 0; i < g_parts.LineCount; i++) {
        if (strstr(&g_parts.Lines[i].Text[0], text) != NULL) {
            return true;
        }
    }
    return false;
}

oserr_t
OSKernelLogRead(
    _In_  uint64_t                 sequence,
    _In_  void*                    buffer,
    _In_  size_t                   bufferSize,
    _Out_ OSKernelLogReadResult_t* result)
{
    OSKernelLogRecord_t* record;
    uint32_t             length;
    uint32_t             size;

    // The kernel answers a buffer that it cannot write to in this way.
    if (!__IsOneMapping(buffer, bufferSize)) {
        return OS_EINVALPARAMS;
    }
    memset(result, 0, sizeof(*result));
    result->Flags = g_machine.Options.KernelSerial ? OSKERNELLOG_READ_SERIAL_CONSOLE : 0;
    if (sequence < g_parts.FirstLine) {
        result->Dropped = g_parts.FirstLine - sequence;
        sequence        = g_parts.FirstLine;
    }
    for (; sequence < g_parts.LineCount; sequence++) {
        const struct __LogLine* line = &g_parts.Lines[sequence];

        length = (uint32_t)strlen(&line->Text[0]);
        size   = (uint32_t)((sizeof(OSKernelLogRecord_t) + length + 7U) & ~7U);
        if (result->BytesRead + size > bufferSize) {
            break;
        }
        record  = (OSKernelLogRecord_t*)((uint8_t*)buffer + result->BytesRead);
        *record = (OSKernelLogRecord_t) {
            .Size = size, .Length = (uint16_t)length, .Level = (uint8_t)line->Level,
            .Sequence = sequence, .Timestamp = line->Timestamp
        };
        memcpy(record + 1, &line->Text[0], length);
        result->BytesRead += size;
    }
    result->NextSequence = sequence;
    return OS_EOK;
}

oserr_t
BootVideoQuery(
    _In_ OSBootVideoDescriptor_t* descriptor)
{
    *descriptor = g_machine.Boot;
    return OS_EOK;
}

void*
BootVideoMapFramebuffer(void)
{
    return g_machine.BootPixels;
}

/////////////////////////////////////////////////////////////////////////////
// deviced.

static void
__QueueEvent(
    _In_ uuid_t   deviceId,
    _In_ uuid_t   driverId,
    _In_ uint16_t protocol)
{
    CHECK(g_parts.EventCount < __EVENTS_MAX);
    g_parts.Events[g_parts.EventCount++] = (struct __DevicedEvent) { deviceId, driverId, protocol };
}

static void
__Announce(
    _In_ uuid_t   deviceId,
    _In_ uuid_t   driverId,
    _In_ uint16_t protocol)
{
    CHECK(g_parts.DeviceCount < __DEVICES_MAX);
    g_parts.Devices[g_parts.DeviceCount++] = (struct __Device) { deviceId, driverId, protocol };
    if (g_parts.DevicedSubscribed) {
        __QueueEvent(deviceId, driverId, protocol);
    }
}

// A driver that ended is not in the list anymore.
static void
__ForgetDevice(
    _In_ uuid_t deviceId)
{
    int kept = 0;

    for (int i = 0; i < g_parts.DeviceCount; i++) {
        if (g_parts.Devices[i].DeviceId != deviceId) {
            g_parts.Devices[kept++] = g_parts.Devices[i];
        }
    }
    g_parts.DeviceCount = kept;
}

void
MachineAnnounceDisplay(void)
{
    __ForgetDevice(MACHINE_DISPLAY_DEVICE);
    __Announce(MACHINE_DISPLAY_DEVICE, g_machine.DriverId, SERVICE_CTT_DISPLAY_ID);
}

void
MachineAnnounceSerial(void)
{
    __Announce(MACHINE_SERIAL_DEVICE, MACHINE_SERIAL_DRIVER, SERVICE_CTT_SERIAL_ID);
}

void
MachineRemoveDevice(
    _In_ uuid_t deviceId)
{
    __ForgetDevice(deviceId);
    if (g_parts.DevicedSubscribed) {
        __QueueEvent(deviceId, UUID_INVALID, 0);
    }
}

static bool
__DevicedIsUp(void)
{
    return JobsNow() >= g_machine.Options.DevicedAfter;
}

oserr_t
OSServiceWaitForDevice(
    _In_ size_t timeout)
{
    CHECK(timeout == 0 && JobsHeldLocks() == 0);
    while (!__DevicedIsUp()) {
        usched_job_sleep_us(10 * 1000);
    }
    return OS_EOK;
}

uuid_t
OSServiceGetDevice(void)
{
    CHECK(__DevicedIsUp());
    return __DEVICED_ID;
}

static uuid_t
__Target(
    _In_ struct gracht_message_context* context)
{
    return ((struct vali_link_message*)context)->address.Data.GlobalHandleID;
}

int
sys_device_client_register(
    _In_ gracht_client_t*                       client,
    _In_ const struct sys_device_client_events* events)
{
    (void)client;
    g_parts.DeviceHandlers = events;
    return 0;
}

int
sys_device_subscribe(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    CHECK(__Target(context) == __DEVICED_ID && JobsHeldLocks() == 0);

    // A second subscribe of a client changes nothing (client_subscribe in
    // librt/libgracht/runtime/server.c).
    g_parts.DevicedSubscribed = true;
    return 0;
}

int
sys_device_get_devices_by_protocol(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uint16_t                 protocolId)
{
    (void)client;
    CHECK(__Target(context) == __DEVICED_ID && JobsHeldLocks() == 0);
    for (int i = 0; i < g_parts.DeviceCount; i++) {
        if (g_parts.Devices[i].Protocol == protocolId) {
            __QueueEvent(g_parts.Devices[i].DeviceId, g_parts.Devices[i].DriverId, protocolId);
        }
    }
    return 0;
}

static void
__DeliverDevicedEvents(void)
{
    struct __DevicedEvent event;

    while (g_parts.EventCount != 0) {
        event = g_parts.Events[0];
        g_parts.EventCount--;
        memmove(&g_parts.Events[0], &g_parts.Events[1], sizeof(event) * (size_t)g_parts.EventCount);
        if (event.Protocol != 0) {
            g_parts.DeviceHandlers->protocol_device(NULL, NULL, event.DeviceId, event.DriverId, event.Protocol);
        } else {
            g_parts.DeviceHandlers->device_update(NULL, NULL, event.DeviceId, 0);
        }
    }
}

/////////////////////////////////////////////////////////////////////////////
// The serial port and its driver.

int
ctt_serial_client_register(
    _In_ gracht_client_t*                       client,
    _In_ const struct ctt_serial_client_events* events)
{
    (void)client;
    (void)events;
    return 0;
}

int
ctt_serial_subscribe_port(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t                   deviceId)
{
    (void)client;
    CHECK(__Target(context) == MACHINE_SERIAL_DRIVER && deviceId == MACHINE_SERIAL_DEVICE);
    return 0;
}

int
ctt_serial_subscribe_port_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       resultOut)
{
    (void)client;
    (void)context;
    *resultOut = OS_EOK;
    return 0;
}

int
ctt_serial_write(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ const uuid_t                   deviceId,
    _In_ const uint8_t*                 data,
    _In_ const uint32_t                 count)
{
    (void)client;
    CHECK(__Target(context) == MACHINE_SERIAL_DRIVER && deviceId == MACHINE_SERIAL_DEVICE);
    CHECK(g_machine.WireLength + count < sizeof(g_machine.Wire));
    memcpy(&g_machine.Wire[g_machine.WireLength], data, count);
    g_machine.WireLength += count;
    g_machine.Wire[g_machine.WireLength] = '\0';
    g_parts.SerialWritten = count;
    return 0;
}

int
ctt_serial_write_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       resultOut,
    _Out_ uint32_t*                      writtenOut)
{
    (void)client;
    (void)context;
    *resultOut  = OS_EOK;
    *writtenOut = g_parts.SerialWritten;
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// The lock of the display module (lock.h). A request waits for it as on Vali.

void
DisplayTestLockReset(void)
{
    memset(&g_displayTestLock, 0, sizeof(g_displayTestLock));
}

bool
DisplayTestLockHeld(void)
{
    return g_displayTestLock.Mutex.references != 0;
}

void
DisplayTestLockNeeded(void)
{
    CHECK(DisplayTestLockHeld() || g_displayTestLock.Serving == DisplayTestIdle);
}

void __real_usched_mtx_lock(struct usched_mtx* mutex);

void
__wrap_usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    __real_usched_mtx_lock(mutex);
    if (mutex == &g_displayTestLock.Mutex) {
        g_displayTestLock.Taken++;
    }
}

int __real_gracht_server_respond(struct gracht_message* message, gracht_buffer_t* buffer);

int
__wrap_gracht_server_respond(
    _In_ struct gracht_message* message,
    _In_ gracht_buffer_t*       buffer)
{
    CHECK(JobsHeldLocks() == 0);
    return __real_gracht_server_respond(message, buffer);
}

/////////////////////////////////////////////////////////////////////////////
// The Gracht client of syslogd, and what a driver knows of it.

gracht_client_t*
GetGrachtClient(void)
{
    return g_machine.Syslogd.Client;
}

int __real_ctt_display_client_register(gracht_client_t* client, const struct ctt_display_client_events* events);

int
__wrap_ctt_display_client_register(
    _In_ gracht_client_t*                        client,
    _In_ const struct ctt_display_client_events* events)
{
    // syslogd registers before there is a connection. The machine hands the table to
    // each connection it makes.
    if (client == NULL) {
        g_parts.DisplayHandlers = events;
        return 0;
    }
    return __real_ctt_display_client_register(client, events);
}

void __real_gracht_control_subscribe_invocation(const struct gracht_message* message, const uint16_t protocol);

void
__wrap_gracht_control_subscribe_invocation(
    _In_ const struct gracht_message* message,
    _In_ const uint16_t               protocol)
{
    if (message->client == g_machine.Syslogd.Endpoint) {
        CHECK(protocol == SERVICE_CTT_DISPLAY_ID);
        g_machine.Subscribed = true;
    }
    __real_gracht_control_subscribe_invocation(message, protocol);
}

int __real_gracht_server_send_event(gracht_server_t* server, gracht_conn_t client, gracht_buffer_t* message,
    unsigned int flags);

int
__wrap_gracht_server_send_event(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t    client,
    _In_ gracht_buffer_t* message,
    _In_ unsigned int     flags)
{
    if (client == g_machine.Syslogd.Endpoint && !g_machine.Subscribed) {
        // The real call with a connection it does not know releases the message and
        // answers ENOENT, as for an unknown Vali client.
        g_machine.RefusedEvents++;
        return __real_gracht_server_send_event(server, (gracht_conn_t)-1, message, flags);
    }
    return __real_gracht_server_send_event(server, client, message, flags);
}

int __real_gracht_client_invoke(gracht_client_t* client, struct gracht_message_context* context,
    gracht_buffer_t* message);

int
__wrap_gracht_client_invoke(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ gracht_buffer_t*               message)
{
    int status;

    if (client != g_machine.Syslogd.Client) {
        return __real_gracht_client_invoke(client, context, message);
    }

    // The driver can wait for syslogd before it answers, so no lock may be held.
    CHECK(JobsHeldLocks() == 0);
    g_machine.Calls++;
    if (g_machine.Calls == g_machine.FailCallAt || g_machine.Driver == MachineDriverAbsent ||
        __Target(context) != g_machine.DriverId) {
        // The real call releases the send buffer and gives this error back.
        message->error = ENOENT;
        return __real_gracht_client_invoke(client, context, message);
    }
    status = __real_gracht_client_invoke(client, context, message);
    if (g_machine.CallHook != NULL && g_machine.Calls == g_machine.HookAt) {
        g_machine.CallHook();
    }
    return status;
}

int __real_ctt_display_update_rows(gracht_client_t* client, struct gracht_message_context* context,
    const struct ctt_displaysessionref* session, const struct ctt_displayobjectref* image, const uint32_t firstRow,
    const uint32_t rowCount);

int
__wrap_ctt_display_update_rows(
    _In_ gracht_client_t*                    client,
    _In_ struct gracht_message_context*      context,
    _In_ const struct ctt_displaysessionref* session,
    _In_ const struct ctt_displayobjectref*  image,
    _In_ const uint32_t                      firstRow,
    _In_ const uint32_t                      rowCount)
{
    void     (*hook)(void) = g_machine.Rows.Hook;
    uint32_t calls = g_machine.Calls;
    int      status;

    CHECK(client == g_machine.Syslogd.Client && JobsHeldLocks() == 0);
    if (g_machine.Rows.NoRoom) {
        // What the Vali link answers when the queue of the receiver is full.
        g_machine.Rows.Failed++;
        g_machine.Rows.Hook = NULL;
        if (hook != NULL) {
            hook();
        }
        errno = EPIPE;
        return -1;
    }
    status = __real_ctt_display_update_rows(client, context, session, image, firstRow, rowCount);

    // The tests count the calls with an answer, and choose one of them to fail.
    g_machine.Calls = calls;
    if (status != 0) {
        g_machine.Rows.Failed++;
        return status;
    }
    g_machine.Rows.Sent++;
    g_machine.Rows.FirstRow = firstRow;
    g_machine.Rows.RowCount = rowCount;
    return status;
}

int
__wrap_gracht_client_await_timeout(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                   flags,
    _In_ uint32_t                       timeoutMs)
{
    uint64_t end = JobsNow() + timeoutMs;
    bool     lost = g_machine.Calls == g_machine.LoseAnswerAt;

    // The event loop of syslogd reads the answer, so the wait must let it run.
    CHECK(client == g_machine.Syslogd.Client && flags == GRACHT_AWAIT_ASYNC);
    CHECK(JobsHeldLocks() == 0);
    CHECK(timeoutMs == SCREEN_SESSION_ANSWER_MS);
    while (lost || gracht_client_get_status(client, context) == GRACHT_MESSAGE_INPROGRESS) {
        if (JobsNow() >= end) {
            g_parts.LostCall = *context;
            errno = ETIMEDOUT;
            return -1;
        }
        // The poll of the event loop is what moves this wait on. The step only ends a
        // wait that has no answer.
        usched_job_sleep_us(lost || g_machine.Driver == MachineDriverHanging ? 100 * 1000 : 100);
    }
    if (g_machine.AnswerHook != NULL && g_machine.Calls == g_machine.AnswerHookAt) {
        g_machine.AnswerHook();
        usched_job_sleep_us(1000);
    }
    return 0;
}

int __real_ctt_display_create_image_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* statusOut, struct ctt_displayobjectref* imageOut, struct sys_grant_token* tokenOut, uint64_t* sizeOut);

int
__wrap_ctt_display_create_image_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       statusOut,
    _Out_ struct ctt_displayobjectref*   imageOut,
    _Out_ struct sys_grant_token*        tokenOut,
    _Out_ uint64_t*                      sizeOut)
{
    int status = __real_ctt_display_create_image_result(client, context, statusOut, imageOut, tokenOut, sizeOut);

    // display-common never gives such an image. The backend adds the slack.
    if (g_machine.ShortImage && client == g_machine.Syslogd.Client) {
        g_machine.ShortImage = false;
        *sizeOut -= DISPLAY_TEST_STORAGE_SLACK + 1U;
    }
    return status;
}

int __real_gracht_client_await(gracht_client_t* client, struct gracht_message_context* context, unsigned int flags);

int
__wrap_gracht_client_await(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                   flags)
{
    if (client != g_machine.Syslogd.Client) {
        return __real_gracht_client_await(client, context, flags);
    }

    // Only the serial output waits without a limit. Its driver has answered already.
    CHECK(flags == GRACHT_AWAIT_ASYNC && __Target(context) == MACHINE_SERIAL_DRIVER);
    return 0;
}

int __real_gracht_client_get_status(gracht_client_t* client, struct gracht_message_context* context);

int
__wrap_gracht_client_get_status(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    if (client == g_machine.Syslogd.Client && __Target(context) == MACHINE_SERIAL_DRIVER) {
        return GRACHT_MESSAGE_COMPLETED;
    }
    return __real_gracht_client_get_status(client, context);
}

int __real_ctt_display_release_image_result(gracht_client_t* client, struct gracht_message_context* context,
    oserr_t* statusOut);

int
__wrap_ctt_display_release_image_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       statusOut)
{
    int status = __real_ctt_display_release_image_result(client, context, statusOut);

    if (g_machine.RefuseRelease && client == g_machine.Syslogd.Client) {
        g_machine.RefuseRelease = false;
        *statusOut = OS_EUNKNOWN;
    }
    return status;
}

/////////////////////////////////////////////////////////////////////////////
// The Gracht server of syslogd.

gracht_protocol_t sys_log_server_protocol;

int __real_gracht_server_register_protocol(gracht_server_t* server, gracht_protocol_t* protocol);

int
__wrap_gracht_server_register_protocol(
    _In_ gracht_server_t*   server,
    _In_ gracht_protocol_t* protocol)
{
    if (protocol == &sys_log_server_protocol) {
        return 0;
    }
    return __real_gracht_server_register_protocol(server, protocol);
}

const struct gracht_security_context* __real_gracht_server_get_security_context(
    const struct gracht_message* message);

const struct gracht_security_context*
__wrap_gracht_server_get_security_context(
    _In_ const struct gracht_message* message)
{
    if (message == g_parts.InhibitMessage) {
        return MachineCallerContext((int)g_parts.InhibitCaller);
    }
    return __real_gracht_server_get_security_context(message);
}

int
sys_log_inhibit_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result)
{
    CHECK(message == g_parts.InhibitMessage && JobsHeldLocks() == 0);
    g_parts.InhibitAnswer = result;
    return 0;
}

oserr_t
MachineInhibit(
    _In_ enum MachineCaller caller)
{
    // The handler only looks at the caller, and that is found by the address.
    static uint64_t message[64];

    g_parts.InhibitMessage = (struct gracht_message*)&message[0];
    g_parts.InhibitCaller  = caller;
    g_parts.InhibitAnswer  = OS_EUNKNOWN;
    sys_log_inhibit_invocation(g_parts.InhibitMessage);
    g_parts.InhibitMessage = NULL;
    return g_parts.InhibitAnswer;
}

oserr_t
MachineInhibitFromModule(void)
{
    oserr_t answer;

    usched_mtx_lock(&g_displayTestLock.Mutex);
    g_parts.InhibitsWaiting++;
    while (g_parts.InhibitsWaiting != 0) {
        JobsWait(&g_parts.Answer);
    }
    answer = g_parts.InhibitAnswer;
    usched_mtx_unlock(&g_displayTestLock.Mutex);
    return answer;
}

void
MachineUninhibit(
    _In_ enum MachineCaller caller)
{
    static uint64_t message[64];

    g_parts.InhibitMessage = (struct gracht_message*)&message[0];
    g_parts.InhibitCaller  = caller;
    sys_log_uninhibit_invocation(g_parts.InhibitMessage);
    g_parts.InhibitMessage = NULL;
}

/////////////////////////////////////////////////////////////////////////////
// The jobs of the machine.

static bool
__HasInput(
    _In_ int descriptor)
{
    struct pollfd watch = { .fd = descriptor, .events = POLLIN };

    return poll(&watch, 1, 0) == 1;
}

// The event loop of syslogd (librt/libcrt/service.c): the events of deviced and of the
// display driver, and the answers.
static void
__SyslogdLoop(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    (void)argument;
    (void)cancellationToken;
    while (!g_parts.LoopsEnd) {
        __DeliverDevicedEvents();
        if (g_parts.InhibitsWaiting != 0) {
            CHECK(MachineInhibit(MachineCallerDisplayModule) == OS_EOK);
            g_parts.InhibitsWaiting--;
            JobsWake(&g_parts.Answer);
        }
        if (g_machine.Syslogd.Client != NULL) {
            while (gracht_client_wait_message(g_machine.Syslogd.Client, NULL, 0) == 0) {
            }
        }
        JobsWait(&g_parts.Loop);
    }
}

// The kernel reports the session handles that lost their last reference, and the
// cleanup job of the module ends their sessions.
static void
__EndSessionsOfClosedHandles(void)
{
    uuid_t resource;

    while (DisplayTestNextReported(&g_machine.Display.Handles, &resource)) {
        (void)DisplayServiceSessionHandleClosed(g_machine.Display.Service, resource);
    }
}

// The event loop of the display module.
static void
__ModuleLoop(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    gracht_aio_event_t events[8];
    int                count;

    (void)argument;
    (void)cancellationToken;
    while (!g_parts.LoopsEnd) {
        if (g_machine.Driver == MachineDriverServing) {
            count = epoll_wait(gracht_server_get_aio_handle(g_machine.Display.Server), events, 8, 0);
            CHECK(count >= 0);
            for (int i = 0; i < count; i++) {
                g_displayTestLock.Serving = DisplayTestServingRequest;
                CHECK(gracht_server_handle_event(g_machine.Display.Server, events[i].data.fd, events[i].events) == 0);
                g_displayTestLock.Serving = DisplayTestIdle;
            }
            __EndSessionsOfClosedHandles();
        }
        JobsWait(&g_parts.Module);
    }
}

// Wakes the loops that have input.
static bool
__PollInput(void)
{
    bool found = false;

    if (g_parts.EventCount != 0 || g_parts.InhibitsWaiting != 0 ||
        (g_machine.Syslogd.Client != NULL && __HasInput(gracht_client_iod(g_machine.Syslogd.Client)))) {
        JobsWake(&g_parts.Loop);
        found = true;
    }
    if (g_machine.Driver == MachineDriverServing && !DisplayTestLockHeld() &&
        __HasInput(gracht_server_get_aio_handle(g_machine.Display.Server))) {
        JobsWake(&g_parts.Module);
        found = true;
    }
    return found;
}

static void
__StartService(
    _In_ void* argument,
    _In_ void* cancellationToken)
{
    struct ServiceStartupOptions options = { 0 };

    (void)argument;
    (void)cancellationToken;
    ServiceInitialize(&options);
}

/////////////////////////////////////////////////////////////////////////////
// The machine.

static OSBootVideoDescriptor_t
__BootVideo(
    _In_ uint32_t width,
    _In_ uint32_t height)
{
    OSBootVideoDescriptor_t video = { .Type = OSBOOTVIDEO_NONE };

    if (width == 0) {
        return video;
    }
    return (OSBootVideoDescriptor_t) {
        .Type = OSBOOTVIDEO_FRAMEBUFFER, .Width = width, .Height = height,
        .BytesPerScanline = width * 4U, .DepthBits = 32,
        .Red = { 16, 0xFF }, .Green = { 8, 0xFF }, .Blue = { 0, 0xFF }
    };
}

void
MachineStart(
    _In_ const struct MachineOptions* options)
{
    memset(&g_machine, 0, sizeof(g_machine));
    memset(&g_parts, 0, sizeof(g_parts));
    g_machine.Options          = *options;
    g_machine.Boot             = __BootVideo(options->BootWidth, options->BootHeight);
    g_machine.Syslogd.Endpoint = (gracht_conn_t)-1;
    g_parts.NextDriverId       = MACHINE_DISPLAY_DRIVER;
    if (options->BootWidth != 0) {
        g_machine.BootPixels = malloc(g_machine.Boot.BytesPerScanline * options->BootHeight);
        CHECK(g_machine.BootPixels != NULL);
        memset(g_machine.BootPixels, 0xAA, g_machine.Boot.BytesPerScanline * options->BootHeight);
    }
    DisplayOsHostStart(&g_machine.Display);
    JobsStart(__PollInput);
    g_parts.Loops = 1;
    CHECK(usched_job_queue(__SyslogdLoop, NULL) != UUID_INVALID);
    CHECK(usched_job_queue(__StartService, NULL) != UUID_INVALID);
}

static void
__SetModes(
    _In_ const struct DisplayMode* modes,
    _In_ uint32_t                  count)
{
    CHECK(count <= DISPLAY_TEST_MODES);
    memset(&g_machine.Display.Backend.Modes[0][0], 0, sizeof(g_machine.Display.Backend.Modes[0]));
    for (uint32_t i = 0; i < count; i++) {
        g_machine.Display.Backend.Modes[0][i] = modes[i];
    }
    g_machine.Display.Backend.Outputs[0].ModeCount = count;
}

void
MachineStartDisplayQuietly(
    _In_ const struct DisplayMode* modes,
    _In_ uint32_t                  count)
{
    struct DisplayDeviceInfo info = DisplayTestDeviceInfo();

    CHECK(g_machine.Driver == MachineDriverAbsent && g_parts.DisplayHandlers != NULL);
    info.MaxImageBytes = 32U * 1024U * 1024U;
    if (g_machine.Options.Copies) {
        DisplayTestStartCopying(&g_machine.Display, "syslogd", &info);
        g_machine.Display.Backend.OnUpdateRows = __CopyRows;
    } else {
        DisplayTestStartWith(&g_machine.Display, "syslogd", &info);
    }
    __SetModes(modes, count);
    DisplayTestConnect(&g_machine.Display, &g_machine.Syslogd);
    CHECK(__real_ctt_display_client_register(g_machine.Syslogd.Client, g_parts.DisplayHandlers) == 0);
    g_machine.Subscribed = false;
    g_machine.Driver     = MachineDriverServing;
    g_machine.DriverId   = g_parts.NextDriverId++;
    if (g_parts.Loops == 1) {
        g_parts.Loops++;
        CHECK(usched_job_queue(__ModuleLoop, NULL) != UUID_INVALID);
    }
}

void
MachineStartDisplay(
    _In_ const struct DisplayMode* modes,
    _In_ uint32_t                  count)
{
    MachineStartDisplayQuietly(modes, count);
    MachineAnnounceDisplay();
}

// Ends the display service. syslogd keeps its connection object, which no call reaches
// anymore, until its session is dropped.
static void
__StopDisplay(void)
{
    gracht_client_t* client = g_machine.Syslogd.Client;

    g_machine.Driver             = MachineDriverAbsent;
    g_machine.Syslogd.Client     = NULL;
    g_machine.Syslogd.Endpoint   = (gracht_conn_t)-1;
    gracht_client_shutdown(client);
    DisplayTestStop(&g_machine.Display);
}

void
MachineEndDisplay(void)
{
    // The next display service starts with new handles. The one that syslogd still holds
    // is only counted, see __wrap_OSHandleRelease.
    g_parts.OldHandle = g_displayOsHost.Imports != g_displayOsHost.Releases;
    __StopDisplay();
}

oserr_t __real_OSHandleRelease(OSHandle_t* handle);

oserr_t
__wrap_OSHandleRelease(
    _InOut_ OSHandle_t* handle)
{
    CHECK(JobsHeldLocks() == 0);
    if (!g_parts.OldHandle) {
        return __real_OSHandleRelease(handle);
    }
    CHECK(handle->ID != 0);
    memset(handle, 0, sizeof(*handle));
    g_parts.OldHandle = false;
    g_displayOsHost.Releases++;
    return OS_EOK;
}

void
MachineStop(void)
{
    // The screen output closes its session at the end, and the driver answers. So the
    // event loops end after every other job.
    g_machine.FailCallAt   = 0;
    g_machine.LoseAnswerAt = 0;
    g_machine.CallHook     = NULL;
    g_machine.AnswerHook   = NULL;
    JobsCancel();
    for (int i = 0; i < 60 && JobsLeft() != g_parts.Loops; i++) {
        JobsRun(1000);
    }
    CHECK(JobsLeft() == g_parts.Loops);
    g_parts.LoopsEnd = true;
    JobsWake(&g_parts.Loop);
    JobsWake(&g_parts.Module);
    JobsRun(0);
    CHECK(JobsLeft() == 0);
    if (g_machine.Driver != MachineDriverAbsent) {
        // The client of syslogd has forgotten a call that got no answer.
        if (g_parts.LostCall.message_id != 0) {
            CHECK(__real_gracht_client_get_status(g_machine.Syslogd.Client, &g_parts.LostCall) ==
                  GRACHT_MESSAGE_ERROR);
        }
        __EndSessionsOfClosedHandles();
        for (uint32_t i = 0; i < DISPLAY_TEST_HANDLES; i++) {
            // Every imported handle was closed again.
            CHECK(g_machine.Display.Handles.Handles[i].Token != DisplayTestTokenImported ||
                  g_machine.Display.Handles.Handles[i].References == 0);
        }
        __StopDisplay();
    }
    DisplayOsHostCheckReleased();
    CHECK(g_displayOsHost.Imports == g_displayOsHost.Releases);
    free(g_machine.BootPixels);
    g_machine.BootPixels = NULL;
    free(g_machine.Copy);
    g_machine.Copy = NULL;
}

void
MachineChangeModes(
    _In_ const struct DisplayMode* modes,
    _In_ uint32_t                  count)
{
    __SetModes(modes, count);
    g_machine.Display.Backend.Outputs[0].ListNumber++;
    usched_mtx_lock(&g_displayTestLock.Mutex);
    CHECK(DisplayServiceOutputChanged(g_machine.Display.Service, 0,
                                      g_machine.Display.Backend.Outputs[0].State) == OS_EOK);
    usched_mtx_unlock(&g_displayTestLock.Mutex);
}

// The attachment of syslogd for a storage, or NULL for an image of another client.
static const struct DisplayOsHostAttachment*
__AttachmentOf(
    _In_ const struct DisplayTestStorage* storage)
{
    for (uint32_t i = 0; i < DISPLAY_OS_HOST_ATTACHMENTS; i++) {
        if (g_displayOsHost.Attachments[i].State == DisplayOsHostAttachmentMapped &&
            g_displayOsHost.Attachments[i].Storage == storage) {
            return &g_displayOsHost.Attachments[i];
        }
    }
    return NULL;
}

static uint32_t
__StrideOf(
    _In_ uint32_t width)
{
    return ((width * 4U + DISPLAY_TEST_STRIDE_ALIGNMENT - 1U) / DISPLAY_TEST_STRIDE_ALIGNMENT) *
           DISPLAY_TEST_STRIDE_ALIGNMENT;
}

// Puts the whole image of a list on the screen of a display that copies.
static void
__CopyImage(
    _In_ const struct DisplayTestList* list)
{
    const struct DisplayOsHostAttachment* attachment = __AttachmentOf(list->Storage);

    if (!g_machine.Options.Copies || attachment == NULL) {
        return;
    }
    g_parts.CopyStride = __StrideOf(g_machine.Display.Backend.Modes[0][list->ModeIndex].Width);
    free(g_machine.Copy);
    g_machine.Copy = malloc(attachment->Length);
    CHECK(g_machine.Copy != NULL);
    memcpy(g_machine.Copy, attachment->Bytes, attachment->Length);
}

void
MachineTakeList(void)
{
    oserr_t status;

    const struct DisplayTestOutput* hardware = &g_machine.Display.Backend.Hardware[0];
    const struct DisplayTestList*   newest = DisplayTestBackendNewest(&g_machine.Display.Backend, 0);

    usched_mtx_lock(&g_displayTestLock.Mutex);
    if (newest != NULL && newest->Sequence > hardware->TakenSequence) {
        // A display that copies does so before it reports the list as taken.
        __CopyImage(newest);
        DisplayTestTakeNewest(&g_machine.Display, 0, 0);
    }
    // The worker of a module goes on when a state of an old list was dropped.
    status = DisplayServiceCollect(g_machine.Display.Service);
    CHECK(status == OS_EOK || status == OS_ENOENT);
    usched_mtx_unlock(&g_displayTestLock.Mutex);
}

void
MachineFrame(void)
{
    MachineTakeList();
    JobsRun(__FRAME_RUN_MS);
}

/////////////////////////////////////////////////////////////////////////////
// What is on the screen.

// The list the scaler reads. Lists that it has not taken come after it.
static const struct DisplayTestList*
__ShownList(void)
{
    const struct DisplayTestOutput* hardware = &g_machine.Display.Backend.Hardware[0];

    if (hardware->ListCount == 0 || hardware->Lists[0].Sequence > hardware->TakenSequence) {
        return NULL;
    }
    return &hardware->Lists[0];
}

const uint8_t*
MachineImage(void)
{
    const struct DisplayTestList*         shown = __ShownList();
    const struct DisplayOsHostAttachment* attachment;

    if (shown == NULL || shown->Storage == NULL) {
        return NULL;
    }
    attachment = __AttachmentOf(shown->Storage);
    return attachment != NULL ? attachment->Bytes : NULL;
}

const uint8_t*
MachineScreen(void)
{
    const uint8_t* image = MachineImage();

    return image != NULL && g_machine.Options.Copies ? g_machine.Copy : image;
}

// Copies the rows that syslogd named to the screen (OnUpdateRows).
static void
__CopyRows(
    _In_ const struct DisplayTestRows* rows)
{
    const uint8_t* image = MachineImage();
    size_t         stride = g_parts.CopyStride;

    CHECK(image != NULL && rows->Output == 0);
    memcpy(g_machine.Copy + rows->FirstRow * stride, image + rows->FirstRow * stride, rows->RowCount * stride);
}

uint32_t
MachineScreenMode(void)
{
    const struct DisplayTestList* shown = __ShownList();

    CHECK(shown != NULL && shown->Storage != NULL);
    return shown->ModeIndex;
}

uint32_t
MachineMappings(void)
{
    return g_displayOsHost.LiveAttachments;
}

static bool
__CellShows(
    _In_ const uint8_t* pixels,
    _In_ uint32_t       bytesPerScanline,
    _In_ uint32_t       column,
    _In_ uint32_t       row,
    _In_ uint32_t       character)
{
    uint32_t glyph = 0;
    uint32_t left = FRAMEBUFFER_MARGIN + column * (g_fontWidth + 1);
    uint32_t top = FRAMEBUFFER_MARGIN + row * g_fontHeight;

    for (uint32_t i = 0; i < g_fontCharCount; i++) {
        if (g_fontIndices[i] == character) {
            glyph = i;
            break;
        }
    }
    for (uint32_t y = 0; y < g_fontHeight; y++) {
        const uint32_t* line = (const uint32_t*)(pixels + (size_t)(top + y) * bytesPerScanline);

        for (uint32_t x = 0; x < g_fontWidth + 1; x++) {
            bool set = (g_font[glyph * g_fontHeight + y] & (0x80 >> x)) != 0;

            if (line[left + x] != (set ? __DEBUG_COLOR : 0U)) {
                return false;
            }
        }
    }
    return true;
}

// Skips the time of the line, which the test does not know: "<9 digits> ".
#define __TIME_COLUMNS 10U

bool
MachineRowShows(
    _In_ const uint8_t* pixels,
    _In_ uint32_t       bytesPerScanline,
    _In_ uint32_t       row,
    _In_ const char*    text)
{
    char line[OSKERNELLOG_MESSAGE_MAX + 32];

    snprintf(&line[0], sizeof(line), "[debug-0-0] %s ", text);
    for (uint32_t i = 0; line[i]; i++) {
        if (!__CellShows(pixels, bytesPerScanline, __TIME_COLUMNS + i, row, (unsigned char)line[i])) {
            return false;
        }
    }
    return true;
}

int
MachineFindLine(
    _In_ const uint8_t* pixels,
    _In_ uint32_t       width,
    _In_ uint32_t       height,
    _In_ const char*    text)
{
    uint32_t stride = __StrideOf(width);
    uint32_t rows = (height - 2 * FRAMEBUFFER_MARGIN) / g_fontHeight;

    for (uint32_t row = 0; row < rows; row++) {
        if (MachineRowShows(pixels, stride, row, text)) {
            return (int)row;
        }
    }
    return -1;
}
