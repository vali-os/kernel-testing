/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include <time.h>
#include <internal/_tls.h>
#include "handle_host_os.h"
#include "shm_host.h"
#include <os/handle.h>
#include <os/notification_queue.h>
#include <os/usched/job.h>
#include <os/usched/mutex.h>
#include <assert.h>
#include <string.h>

// The IDs of the queue and the registration. Neither model hands them out.
#define __QUEUE_ID        0x30000001U
#define __REGISTRATION_ID 0x30000002U

// The first job ID.
#define __JOB_ID 0x30000100U

static_assert(GRAPHICS_SHM_HOST_SERVICE_GROUP == GRAPHICS_HANDLE_HOST_SERVICE_GROUP,
              "the two kernel models disagree on the group of the service");

struct GraphicsHandleHostOsState g_graphicsHandleHostOs;
static uint32_t                  g_locksHeld;
static OSAsyncContext_t          g_asyncContext;

static oserr_t
__TakeFailure(
    _InOut_ oserr_t* failure)
{
    oserr_t status = *failure;

    *failure = OS_EOK;
    return status;
}

void
GraphicsHandleHostOsReset(void)
{
    assert(g_locksHeld == 0 && __tls_current()->async_context == NULL);
    assert(g_graphicsHandleHostOs.Queue != GraphicsHandleHostObjectLive);
    assert(g_graphicsHandleHostOs.Registration != GraphicsHandleHostObjectLive);
    memset(&g_graphicsHandleHostOs, 0, sizeof(g_graphicsHandleHostOs));
}

void
GraphicsHandleHostEnterJob(void)
{
    assert(__tls_current()->async_context == NULL);
    __tls_current()->async_context = &g_asyncContext;
}

void
GraphicsHandleHostLeaveJob(void)
{
    __tls_current()->async_context = NULL;
}

oserr_t
OSNotificationQueueCreate(
    _In_  unsigned int flags,
    _Out_ OSHandle_t*  handleOut)
{
    oserr_t status;

    (void)flags;
    status = __TakeFailure(&g_graphicsHandleHostOs.FailQueue);
    if (status != OS_EOK) {
        return status;
    }
    assert(g_graphicsHandleHostOs.Queue == GraphicsHandleHostObjectNone);
    g_graphicsHandleHostOs.Queue = GraphicsHandleHostObjectLive;
    *handleOut = (OSHandle_t) { .ID = __QUEUE_ID, .Type = OSHANDLE_HQUEUE };
    return OS_EOK;
}

oserr_t
OSHandleRegisterProvider(
    _In_  OSHandle_t* notificationQueue,
    _Out_ OSHandle_t* registrationOut)
{
    oserr_t status;

    status = __TakeFailure(&g_graphicsHandleHostOs.FailRegister);
    if (status != OS_EOK) {
        return status;
    }
    if (notificationQueue->ID != __QUEUE_ID || g_graphicsHandleHostOs.Queue != GraphicsHandleHostObjectLive) {
        return OS_ENOENT;
    }
    assert(g_graphicsHandleHostOs.Registration == GraphicsHandleHostObjectNone);
    assert(g_graphicsShmHost.CurrentGroup == GRAPHICS_SHM_HOST_SERVICE_GROUP);
    g_graphicsHandleHostOs.Registration = GraphicsHandleHostObjectLive;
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

    assert(registration != NULL && accessMask == 0);
    if (g_graphicsShmHost.CurrentGroup != GRAPHICS_SHM_HOST_SERVICE_GROUP ||
        registration->ID != __REGISTRATION_ID ||
        g_graphicsHandleHostOs.Registration != GraphicsHandleHostObjectLive) {
        return OS_ENOENT;
    }
    status = GraphicsHandleHostCreate(g_graphicsShmHost.CurrentGroup, &id);
    if (status != OS_EOK) {
        return status;
    }
    *resourceOut = (OSHandle_t) { .ID = id, .Type = OSHANDLE_NULL };
    return OS_EOK;
}

oserr_t
OSHandleImport(
    _In_  const GrantToken_t* token,
    _Out_ OSHandle_t*         handleOut)
{
    uuid_t  id;
    oserr_t status;

    if (token->Options.ResourceType != GrantTokenResourceTypeProvider) {
        return OS_ENOTSUPPORTED;
    }
    status = GraphicsHandleHostImport(g_graphicsShmHost.CurrentGroup, token, &id);
    if (status != OS_EOK) {
        return status;
    }
    *handleOut = (OSHandle_t) { .ID = id, .Type = OSHANDLE_NULL };
    return OS_EOK;
}

oserr_t
OSHandleReadCleanup(
    _In_  OSHandle_t* registration,
    _Out_ uuid_t*     resourceIDs,
    _In_  uint32_t    capacity,
    _Out_ uint32_t*   countOut)
{
    oserr_t status;

    if (registration->ID != __REGISTRATION_ID ||
        g_graphicsHandleHostOs.Registration != GraphicsHandleHostObjectLive) {
        return OS_ENOENT;
    }
    if (capacity == 0) {
        return OS_EINVALPARAMS;
    }
    status = __TakeFailure(&g_graphicsHandleHostOs.FailRead);
    if (status == OS_EOK) {
        *countOut = GraphicsHandleHostRead(resourceIDs, capacity);
    }
    if (GraphicsHandleHostPending() != 0) {
        GraphicsHandleHostPost();
    }
    return status;
}

oserr_t
OSNotificationQueuePost(
    _In_ OSHandle_t*  handle,
    _In_ unsigned int flags)
{
    // Only the registration is on the cleanup queue, with IOSETIN.
    if (handle->ID != __REGISTRATION_ID || !(flags & IOSETIN) ||
        g_graphicsHandleHostOs.Registration != GraphicsHandleHostObjectLive ||
        g_graphicsHandleHostOs.Queue != GraphicsHandleHostObjectLive) {
        return OS_ENOENT;
    }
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
    assert(asyncContext != NULL && asyncContext == __tls_current()->async_context);
    assert(g_locksHeld == 0 && maxEvents >= 1 && deadline == NULL);
    if (handle->ID != __QUEUE_ID || g_graphicsHandleHostOs.Queue != GraphicsHandleHostObjectLive) {
        return OS_ENOENT;
    }
    assert(GraphicsHandleHostTakePost() && "the cleanup job would wait for ever");
    events[0].events = IOSETIN;
    events[0].data.handle = __REGISTRATION_ID;
    *numEventsOut = 1;
    return OS_EOK;
}

oserr_t
GraphicsHandleHostRelease(
    _InOut_ OSHandle_t* handle)
{
    oserr_t status = OS_EOK;

    g_graphicsHandleHostOs.ReleaseCalls++;
    if (handle->ID == UUID_INVALID) {
        return OS_EOK;
    }
    if (handle->ID == __REGISTRATION_ID) {
        assert(g_graphicsHandleHostOs.Registration == GraphicsHandleHostObjectLive);
        g_graphicsHandleHostOs.Registration = GraphicsHandleHostObjectClosed;
        GraphicsHandleHostCloseRegistration();
    } else if (handle->ID == __QUEUE_ID) {
        // The registration keeps the kernel's queue alive, but the service
        // must not rely on that: it closes the registration first.
        assert(g_graphicsHandleHostOs.Queue == GraphicsHandleHostObjectLive);
        assert(g_graphicsHandleHostOs.Registration != GraphicsHandleHostObjectLive);
        g_graphicsHandleHostOs.Queue = GraphicsHandleHostObjectClosed;
    } else {
        status = GraphicsHandleHostClose(g_graphicsShmHost.CurrentGroup, handle->ID);
    }
    if (status == OS_EOK) {
        memset(handle, 0, sizeof(*handle));
    }
    return status;
}

/////////////////////////////////////////////////////////////////////////////
// usched, for the cleanup job.

uuid_t
usched_job_queue(
    _In_ usched_task_fn function,
    _In_ void*          argument)
{
    (void)function;
    (void)argument;
    if (g_graphicsHandleHostOs.FailJob) {
        g_graphicsHandleHostOs.FailJob = false;
        return UUID_INVALID;
    }
    return __JOB_ID + g_graphicsHandleHostOs.Jobs++;
}

int
usched_job_sleep_us(
    _In_ uint64_t microseconds)
{
    (void)microseconds;
    assert(g_locksHeld == 0);
    return 0;
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
    (void)type;
    memset(mutex, 0, sizeof(*mutex));
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    assert(mutex->references == 0 && "a job waits for ever for a mutex");
    mutex->references = 1;
    g_locksHeld++;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    assert(mutex->references == 1 && g_locksHeld != 0);
    mutex->references = 0;
    g_locksHeld--;
}
