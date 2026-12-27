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
 * Framebuffer display tests: the system around the module
 * - See module_host.h.
 */

#include <time.h>
#include <internal/_tls.h>
#include <ctt_display_service.h>
#include <ctt_driver_service_server.h>
#include <errno.h>
#include <gracht/link/vali.h>
#include <internal/_utils.h>
#include <os/handle.h>
#include <os/notification_queue.h>
#include <os/services/lookup.h>
#include <os/time.h>
#include <string.h>
#include <sys_log_service_client.h>

#include "module_host.h"

#define __QUEUE_ID        0x30000001U
#define __REGISTRATION_ID 0x30000002U

enum __Object {
    __ObjectNone,
    __ObjectLive,
    __ObjectClosed
};

struct ModuleHost    g_moduleHost;
static enum __Object g_queue;
static enum __Object g_registration;
static uint32_t      g_jobsQueued;

// What the cleanup job waits for, and whether it does.
static int  g_queueObject;
static bool g_queueWaits;

static oserr_t
__TakeFailure(
    _InOut_ oserr_t* failure)
{
    oserr_t status = *failure;

    *failure = OS_EOK;
    return status;
}

static void
__Note(
    _In_ char step)
{
    size_t length = strlen(&g_moduleHost.Order[0]);

    CHECK(length + 1U < sizeof(g_moduleHost.Order));
    g_moduleHost.Order[length] = step;
    g_moduleHost.Order[length + 1U] = '\0';
}

/////////////////////////////////////////////////////////////////////////////
// The kernel: the clock, the framebuffer and the handle service.

oserr_t
OSGetTime(
    _In_  enum OSTimeSource source,
    _Out_ OSTimestamp_t*    time)
{
    uint64_t now = JobsNowUs();

    CHECK(source == OSTimeSource_MONOTONIC);
    g_moduleHost.ClockReads++;
    if (g_moduleHost.ClockWorks != 0) {
        g_moduleHost.ClockWorks--;
    } else if (g_moduleHost.FailClock != 0) {
        g_moduleHost.FailClock--;
        return OS_EUNKNOWN;
    }
    time->Seconds = (int64_t)(now / USEC_PER_SEC);
    time->Nanoseconds = (int64_t)(now % USEC_PER_SEC) * NSEC_PER_USEC;
    return OS_EOK;
}

oserr_t __real_BootVideoQuery(OSBootVideoDescriptor_t* descriptor);

oserr_t
__wrap_BootVideoQuery(
    _In_ OSBootVideoDescriptor_t* descriptor)
{
    __Note('Q');
    return __real_BootVideoQuery(descriptor);
}

void* __real_BootVideoMapFramebuffer(void);

void*
__wrap_BootVideoMapFramebuffer(void)
{
    __Note('M');
    return __real_BootVideoMapFramebuffer();
}

void __real_FbDisplayFramebufferWrite(const struct FbDisplayFramebuffer* framebuffer,
    const struct FbDisplayPicture* picture, uint32_t firstRow, uint32_t rowCount);

void
__wrap_FbDisplayFramebufferWrite(
    _In_ const struct FbDisplayFramebuffer* framebuffer,
    _In_ const struct FbDisplayPicture*     picture,
    _In_ uint32_t                           firstRow,
    _In_ uint32_t                           rowCount)
{
    // Two writers of the framebuffer would mix their pictures.
    CHECK(!g_moduleHost.SysLogDraws && JobsHeldLocks() == 1);
    CHECK(g_moduleHost.WriteCount < MODULE_HOST_WRITES);
    g_moduleHost.Writes[g_moduleHost.WriteCount++] = (struct ModuleHostWrite) { firstRow, rowCount, JobsNowUs() };
    __real_FbDisplayFramebufferWrite(framebuffer, picture, firstRow, rowCount);
    JobsSpend(g_moduleHost.CopyUs);
}

struct thread_storage*
__tls_current(void)
{
    static struct thread_storage storage;
    static OSAsyncContext_t      context;

    storage.async_context = &context;
    return &storage;
}

uuid_t
usched_notification_handle(void)
{
    return UUID_INVALID;
}

uuid_t __real_usched_job_queue(usched_task_fn entry, void* argument);

uuid_t
__wrap_usched_job_queue(
    _In_ usched_task_fn entry,
    _In_ void*          argument)
{
    if (++g_jobsQueued == g_moduleHost.FailJobAt) {
        return UUID_INVALID;
    }
    return __real_usched_job_queue(entry, argument);
}

oserr_t
OSNotificationQueueCreate(
    _In_  unsigned int flags,
    _Out_ OSHandle_t*  handleOut)
{
    oserr_t status = __TakeFailure(&g_moduleHost.FailQueue);

    (void)flags;
    if (status != OS_EOK) {
        return status;
    }
    __Note('H');
    g_queue = __ObjectLive;
    *handleOut = (OSHandle_t) { .ID = __QUEUE_ID, .Type = OSHANDLE_HQUEUE };
    return OS_EOK;
}

oserr_t
OSHandleRegisterProvider(
    _In_  OSHandle_t* notificationQueue,
    _Out_ OSHandle_t* registrationOut)
{
    oserr_t status = __TakeFailure(&g_moduleHost.FailRegister);

    if (status != OS_EOK) {
        return status;
    }
    CHECK(notificationQueue->ID == __QUEUE_ID && g_queue == __ObjectLive);
    g_registration = __ObjectLive;
    *registrationOut = (OSHandle_t) { .ID = __REGISTRATION_ID, .Type = OSHANDLE_NULL };
    return OS_EOK;
}

oserr_t
OSHandleCreate(
    _In_  OSHandle_t* registration,
    _In_  uint32_t    accessMask,
    _Out_ OSHandle_t* resourceOut)
{
    uuid_t  id;
    oserr_t status;

    CHECK(accessMask == 0);
    if (registration->ID != __REGISTRATION_ID || g_registration != __ObjectLive) {
        return OS_ENOENT;
    }
    status = GraphicsHandleHostCreate(GRAPHICS_HANDLE_HOST_SERVICE_GROUP, &id);
    if (status == OS_EOK) {
        *resourceOut = (OSHandle_t) { .ID = id, .Type = OSHANDLE_NULL };
    }
    return status;
}

static oserr_t
__CreateHandleToken(
    _In_  uuid_t                     handleId,
    _In_  const GrantTokenOptions_t* options,
    _Out_ GrantToken_t*              tokenOut)
{
    return GraphicsHandleHostCreateToken(GRAPHICS_HANDLE_HOST_SERVICE_GROUP, handleId, options, tokenOut);
}

static oserr_t
__RevokeHandleToken(
    _In_ uuid_t tokenId)
{
    return GraphicsHandleHostRevoke(GRAPHICS_HANDLE_HOST_SERVICE_GROUP, tokenId);
}

oserr_t
OSHandleReadCleanup(
    _In_  OSHandle_t* registration,
    _Out_ uuid_t*     resourceIDs,
    _In_  uint32_t    capacity,
    _Out_ uint32_t*   countOut)
{
    if (registration->ID != __REGISTRATION_ID || g_registration != __ObjectLive) {
        return OS_ENOENT;
    }
    *countOut = GraphicsHandleHostRead(resourceIDs, capacity);
    return OS_EOK;
}

oserr_t
OSNotificationQueuePost(
    _In_ OSHandle_t*  handle,
    _In_ unsigned int flags)
{
    CHECK(handle->ID == __REGISTRATION_ID && (flags & IOSETIN) != 0);
    CHECK(g_registration == __ObjectLive && g_queue == __ObjectLive);
    GraphicsHandleHostPost();
    return OS_EOK;
}

oserr_t
OSNotificationQueueWait(
    _In_  OSHandle_t*         handle,
    _In_  struct ioset_event* events,
    _In_  int                 maxEvents,
    _In_  int                 pollEvents,
    _In_  OSTimestamp_t*      deadline,
    _Out_ int*                numEventsOut,
    _In_  OSAsyncContext_t*   asyncContext)
{
    (void)pollEvents;
    CHECK(maxEvents >= 1 && deadline == NULL && asyncContext != NULL && JobsHeldLocks() == 0);
    if (handle->ID != __QUEUE_ID || g_queue != __ObjectLive) {
        return OS_ENOENT;
    }
    while (!GraphicsHandleHostTakePost()) {
        g_queueWaits = true;
        JobsWait(&g_queueObject);
        g_queueWaits = false;
    }
    events[0].events = IOSETIN;
    events[0].data.handle = __REGISTRATION_ID;
    *numEventsOut = 1;
    return OS_EOK;
}

oserr_t
OSHandleRelease(
    _InOut_ OSHandle_t* handle)
{
    oserr_t status;

    status = GraphicsHandleHostClose(GRAPHICS_HANDLE_HOST_SERVICE_GROUP, handle->ID);
    if (status == OS_EOK) {
        memset(handle, 0, sizeof(*handle));
    }
    return status;
}

void
OSHandleDestroy(
    _In_ struct OSHandle* handle)
{
    // The registration goes before its queue.
    if (handle->ID == __REGISTRATION_ID) {
        CHECK(g_registration == __ObjectLive);
        g_registration = __ObjectClosed;
        GraphicsHandleHostCloseRegistration();
        return;
    }
    CHECK(handle->ID == __QUEUE_ID && g_queue == __ObjectLive && g_registration != __ObjectLive);
    g_queue = __ObjectClosed;
}

/////////////////////////////////////////////////////////////////////////////
// syslogd.

uuid_t
OSServiceGetSysLog(void)
{
    return g_moduleHost.Inhibit == ModuleHostInhibitNoService ? UUID_INVALID : MODULE_HOST_SYSLOG;
}

gracht_client_t*
GetGrachtClient(void)
{
    return NULL;
}

static bool
__IsForSysLog(
    _In_ struct gracht_message_context* context)
{
    return ((struct vali_link_message*)context)->address.Data.GlobalHandleID == MODULE_HOST_SYSLOG;
}

int
sys_log_inhibit(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    CHECK(__IsForSysLog(context));
    __Note('I');
    if (g_moduleHost.Inhibit == ModuleHostInhibitNotSent) {
        errno = EPIPE;
        return -1;
    }
    if (g_moduleHost.Inhibit != ModuleHostInhibitRefused) {
        g_moduleHost.SysLogDraws = false;
    }
    return 0;
}

int
sys_log_inhibit_result(
    _In_  gracht_client_t*               client,
    _In_  struct gracht_message_context* context,
    _Out_ oserr_t*                       result)
{
    (void)client;
    (void)context;
    if (g_moduleHost.Inhibit == ModuleHostInhibitBadAnswer) {
        errno = EPROTO;
        return -1;
    }
    *result = g_moduleHost.Inhibit == ModuleHostInhibitRefused ? OS_EPERMISSIONS : OS_EOK;
    return 0;
}

int
sys_log_uninhibit(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    CHECK(__IsForSysLog(context));
    __Note('U');
    g_moduleHost.SysLogDraws = true;
    return 0;
}

int
gracht_client_await(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context,
    _In_ unsigned int                   flags)
{
    (void)client;
    (void)context;

    // A job that waits in another way stops the whole module.
    CHECK(flags == GRACHT_AWAIT_ASYNC);
    return 0;
}

int
gracht_client_get_status(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    (void)context;

    // A wait can succeed for a call that failed.
    return g_moduleHost.Inhibit == ModuleHostInhibitNoAnswer ? GRACHT_MESSAGE_ERROR : GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(
    _In_ gracht_client_t*               client,
    _In_ struct gracht_message_context* context)
{
    (void)client;
    (void)context;
    CHECK(g_moduleHost.Inhibit == ModuleHostInhibitNoAnswer);
    return 0;
}

/////////////////////////////////////////////////////////////////////////////
// The server of the module, and what display-common does with it (protocol.c).

gracht_protocol_t ctt_driver_server_protocol;

gracht_server_t*
__crt_get_module_server(void)
{
    static int server;

    return (gracht_server_t*)&server;
}

int
gracht_server_register_protocol(
    _In_ gracht_server_t*   server,
    _In_ gracht_protocol_t* protocol)
{
    CHECK(server == __crt_get_module_server() && protocol == &ctt_driver_server_protocol);
    return 0;
}

int
ctt_driver_event_device_protocol_all(
    _In_ gracht_server_t* server,
    _In_ const uuid_t     deviceId,
    _In_ const char*      protocolName,
    _In_ const uint16_t   protocolId)
{
    (void)server;
    (void)deviceId;
    CHECK(strcmp(protocolName, "display") == 0 && protocolId == SERVICE_CTT_DISPLAY_ID);
    CHECK(g_moduleHost.Attached);
    __Note('P');
    return g_moduleHost.FailAnnounce ? -1 : 0;
}

int
ctt_driver_event_device_protocol_single(
    _In_ gracht_server_t*    server,
    _In_ const gracht_conn_t client,
    _In_ const uuid_t        deviceId,
    _In_ const char*         protocolName,
    _In_ const uint16_t      protocolId)
{
    (void)server;
    (void)client;
    (void)deviceId;
    CHECK(strcmp(protocolName, "display") == 0 && protocolId == SERVICE_CTT_DISPLAY_ID);
    CHECK(JobsHeldLocks() == 0);
    g_moduleHost.Answers++;
    return 0;
}

int
ctt_driver_ioctl_response(
    _In_ struct gracht_message* message,
    _In_ uint8_t*               out,
    _In_ uint32_t               outCount,
    _In_ oserr_t                result)
{
    (void)message;
    (void)out;
    CHECK(outCount == 0 && result == OS_ENOTSUPPORTED);
    return 0;
}

oserr_t
DisplayAuthenticateVali(
    _In_  const struct gracht_message* message,
    _Out_ struct DisplayCaller*        callerOut)
{
    (void)message;
    (void)callerOut;
    return OS_EPERMISSIONS;
}

oserr_t
DisplayProtocolAttach(
    _In_ gracht_server_t*       server,
    _In_ struct DisplayService* service,
    _In_ DisplayAuthenticateFn  authenticate,
    _In_ struct usched_mtx*     lock)
{
    oserr_t status = __TakeFailure(&g_moduleHost.FailAttach);

    CHECK(server == __crt_get_module_server() && service != NULL && lock != NULL);
    CHECK(authenticate == DisplayAuthenticateVali && !g_moduleHost.Attached);
    if (status != OS_EOK) {
        return status;
    }
    __Note('A');
    g_moduleHost.Attached = true;
    return OS_EOK;
}

oserr_t
DisplayProtocolDetach(
    _In_ gracht_server_t* server)
{
    if (!g_moduleHost.Attached || server != __crt_get_module_server()) {
        return OS_ENOENT;
    }
    g_moduleHost.Attached = false;
    return OS_EOK;
}

static oserr_t
__CheckControl(
    _In_ void*                       context,
    _In_ const struct DisplayCaller* caller)
{
    (void)context;
    return (caller->Capabilities & CAPABILITY_DISPLAY_CONTROL) != 0 ? OS_EOK : OS_EPERMISSIONS;
}

static oserr_t
__CheckConsole(
    _In_ void*                       context,
    _In_ const struct DisplayCaller* caller)
{
    (void)context;
    return (caller->Capabilities & CAPABILITY_DISPLAY_CONSOLE) != 0 ? OS_EOK : OS_EPERMISSIONS;
}

const struct DisplayControlCheck*
DisplayCapabilityControlCheck(void)
{
    static const struct DisplayControlCheck check = { .Check = __CheckControl, .CheckConsole = __CheckConsole };

    return &check;
}

/////////////////////////////////////////////////////////////////////////////

// The kernel wakes the cleanup job when its queue has something.
static bool
__PollInput(void)
{
    if (!GraphicsHandleHostPosted() || !g_queueWaits) {
        return false;
    }
    JobsWake(&g_queueObject);
    return true;
}

void
ModuleHostStart(
    _In_ const OSBootVideoDescriptor_t* video)
{
    memset(&g_moduleHost, 0, sizeof(g_moduleHost));
    g_moduleHost.SysLogDraws = true;
    g_queue = __ObjectNone;
    g_registration = __ObjectNone;
    g_jobsQueued = 0;
    g_queueWaits = false;
    MemoryHostStart(video);
    g_memoryHost.CreateOtherToken = __CreateHandleToken;
    g_memoryHost.RevokeOtherToken = __RevokeHandleToken;
    GraphicsHandleHostReset();
    JobsStart(__PollInput);
}

void
ModuleHostStop(void)
{
    CHECK(JobsLeft() == 0 && !g_moduleHost.Attached);
    CHECK(g_queue != __ObjectLive && g_registration != __ObjectLive);
    GraphicsHandleHostReset();
    MemoryHostStop();
}
