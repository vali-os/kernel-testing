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
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * The handle service of the kernel for the tests of the Vioarr server on a Linux host. It refuses what
 * kernel/handles/provider.c refuses, for the calls that core/vioarr_session_handles.c makes:
 *
 * - A resource has the ID of its first handle, which belongs to the server. No ID is used twice. A token
 *   that was not used holds the resource as a handle does.
 * - A client that uses its token gets a handle with an ID of its own. When a process ends, the kernel
 *   closes its handles.
 * - When nothing holds a resource any more, its ID waits to be read. The first ID that waits wakes the
 *   queue once. A read that leaves IDs behind, or fails, wakes it again.
 * - A registration that is closed forgets its resources and wakes nobody.
 * - The descriptor and the event set are the ones of the C library of Vali. A wait with a lock of the
 *   server held ends the test, and so does a wait without the queue or the registration.
 *
 * The file that includes this has Fail and CHECK, and says with HOST_LOCKS_HELD how many locks of the
 * server the thread has. It can have the lock, the condition and the wait of its own. HOST_WAIT waits once
 * for the condition, with the lock held.
 */

#ifndef __SESSION_HOST_H__
#define __SESSION_HOST_H__

#include <errno.h>
#include <ioset.h>
#include <os/handle.h>
#include <os/notification_queue.h>
#include <pthread.h>
#include <string.h>

#include "token_host.h"

#define HOST_DESCRIPTOR   77
#define HOST_QUEUE        5000U
#define HOST_REGISTRATION 5001U
#define HOST_RESOURCES    10000U // the first ID of a resource
#define HOST_HANDLES      4096
#define HOST_SERVER       3U     // the security group of the server

#ifndef HOST_LOCK
#define HOST_LOCK    (&g_host.Lock)
#define HOST_CHANGED (&g_host.Changed)
#define HOST_WAIT()  pthread_cond_wait(HOST_CHANGED, HOST_LOCK)
#endif

enum HostObjectState {
    HOST_OBJECT_NONE,
    HOST_OBJECT_LIVE,
    HOST_OBJECT_CLOSED
};

enum HostResourceState {
    HOST_RESOURCE_NONE,
    HOST_RESOURCE_LIVE,
    HOST_RESOURCE_QUEUED, // its ID waits to be read
    HOST_RESOURCE_READ,
    HOST_RESOURCE_FREED   // with the registration
};

// The index is the ID without HOST_RESOURCES. An entry is a handle, and the first handle of a resource
// is the resource as well.
struct HostHandle {
    uuid_t                 Group;    // 0 when the handle is closed
    uuid_t                 Resource;
    enum HostResourceState State;    // of the resource, in the entry of the first handle
    int                    References;
};

static struct {
    pthread_mutex_t      Lock;
    pthread_cond_t       Changed;
    enum HostObjectState Queue;
    enum HostObjectState Registration;
    int                  Posted;    // the queue was woken and nobody has seen it
    int                  Waiting;   // the cleanup job waits
    int                  Held;      // the test keeps the wakeups back
    int                  Reads;     // that gave an ID
    int                  FailWaits; // the next waits fail, and so on
    int                  FailReads;
    int                  FailQueue;
    int                  FailLookup;
    int                  FailRegister;
    int                  FailCreate;
    int                  FailRelease;
    int                  FailPost;
    uint32_t             Pending[HOST_HANDLES];
    uint32_t             PendingCount;
    struct HostHandle    Handles[HOST_HANDLES];
    uint32_t             HandleCount;
} g_host = { .Lock = PTHREAD_MUTEX_INITIALIZER, .Changed = PTHREAD_COND_INITIALIZER };

static int
HostTakeFailure(int* count)
{
    if (*count == 0) {
        return 0;
    }
    (*count)--;
    return 1;
}

/** Must be called with the lock held, as the next ones. */
static void
HostPost(void)
{
    g_host.Posted = 1;
    pthread_cond_broadcast(HOST_CHANGED);
}

static struct HostHandle*
HostFindHandle(uuid_t id, uuid_t group)
{
    uint32_t index = id - HOST_RESOURCES;

    if (id < HOST_RESOURCES || index >= g_host.HandleCount || group == 0 || g_host.Handles[index].Group != group) {
        return NULL;
    }
    return &g_host.Handles[index];
}

static uuid_t
HostAddHandle(uuid_t resource, uuid_t group)
{
    uint32_t           index = g_host.HandleCount++;
    struct HostHandle* handle;

    CHECK(index < HOST_HANDLES);
    handle = &g_host.Handles[index];
    handle->Group = group;
    handle->Resource = resource != 0 ? resource : HOST_RESOURCES + index;
    g_host.Handles[handle->Resource - HOST_RESOURCES].References++;
    return HOST_RESOURCES + index;
}

/** Lets go of a resource. */
static void
HostDropReference(uuid_t id)
{
    struct HostHandle* resource = &g_host.Handles[id - HOST_RESOURCES];

    CHECK(resource->References > 0);
    if (--resource->References != 0 || resource->State == HOST_RESOURCE_FREED) {
        return;
    }
    CHECK(resource->State == HOST_RESOURCE_LIVE);
    resource->State = HOST_RESOURCE_QUEUED;
    if (g_host.PendingCount == 0) {
        HostPost();
    }
    g_host.Pending[g_host.PendingCount++] = id;
}

static int
HostCloseHandle(uuid_t id, uuid_t group)
{
    struct HostHandle* handle = HostFindHandle(id, group);

    if (handle == NULL) {
        return -1;
    }
    handle->Group = 0;
    HostDropReference(handle->Resource);
    return 0;
}

/** Makes a token for a handle of the server, as kernel/handles/grants.c does. */
static oserr_t
HostHandleTokenCreate(uuid_t id, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    struct HostHandle* handle;
    oserr_t            status = OS_ENOENT;

    if (options->ResourceType != GrantTokenResourceTypeProvider ||
        options->TargetType != GrantTokenTargetTypeSpecific || options->TargetGlobalHandleID == UUID_INVALID ||
        (options->Flags & ~(unsigned int)GrantTokenFlagsSingleUse) != 0 || options->Data.Words[0] != 0 ||
        options->Data.Words[1] != 0) {
        return OS_EINVALPARAMS;
    }

    // the handles of the server have no rights
    if (options->Scope != 0) {
        return OS_EPERMISSIONS;
    }

    pthread_mutex_lock(HOST_LOCK);
    handle = HostFindHandle(id, HOST_SERVER);
    if (handle != NULL) {
        status = HostTokenAdd(handle->Resource, options, tokenOut);
        if (status == OS_EOK) {
            g_host.Handles[handle->Resource - HOST_RESOURCES].References++;
        }
    }
    pthread_mutex_unlock(HOST_LOCK);
    return status;
}

/** Ends a token. One that was not used lets go of its resource. */
static oserr_t
HostHandleTokenRevoke(uuid_t control)
{
    struct HostToken* token = HostTokenFind(control);
    oserr_t           status;

    pthread_mutex_lock(HOST_LOCK);
    if (token != NULL && token->State == HOST_TOKEN_ACTIVE &&
        token->Token.Options.ResourceType == GrantTokenResourceTypeProvider) {
        HostDropReference(token->Resource);
    }
    status = HostTokenRevoke(control);
    pthread_mutex_unlock(HOST_LOCK);
    return status;
}

// ---------------------------------------------------------------------------------------------
// What the server calls

oserr_t
OSHandleRegisterProvider(OSHandle_t* queue, OSHandle_t* registrationOut)
{
    oserr_t status = OS_EOK;

    pthread_mutex_lock(HOST_LOCK);
    if (HostTakeFailure(&g_host.FailRegister)) {
        status = OS_EOOM;
    }
    else if (queue->ID != HOST_QUEUE || g_host.Queue != HOST_OBJECT_LIVE) {
        status = OS_ENOENT;
    }
    else {
        CHECK(g_host.Registration != HOST_OBJECT_LIVE);
        g_host.Registration = HOST_OBJECT_LIVE;
        *registrationOut = (OSHandle_t) { .ID = HOST_REGISTRATION, .Type = OSHANDLE_NULL };
    }
    pthread_mutex_unlock(HOST_LOCK);
    return status;
}

oserr_t
OSHandleCreate(OSHandle_t* registration, uint32_t accessMask, OSHandle_t* resourceOut)
{
    oserr_t status = OS_EOK;

    pthread_mutex_lock(HOST_LOCK);
    if (HostTakeFailure(&g_host.FailCreate)) {
        status = OS_EOOM;
    }
    else if (registration->ID != HOST_REGISTRATION || g_host.Registration != HOST_OBJECT_LIVE) {
        status = OS_ENOENT;
    }
    else {
        uuid_t id = HostAddHandle(0, HOST_SERVER);

        CHECK(accessMask == 0);
        g_host.Handles[id - HOST_RESOURCES].State = HOST_RESOURCE_LIVE;
        *resourceOut = (OSHandle_t) { .ID = id, .Type = OSHANDLE_NULL };
    }
    pthread_mutex_unlock(HOST_LOCK);
    return status;
}

oserr_t
OSHandleReadCleanup(OSHandle_t* registration, uuid_t* ids, uint32_t capacity, uint32_t* countOut)
{
    oserr_t  status = OS_EOK;
    uint32_t count;

    pthread_mutex_lock(HOST_LOCK);
    if (registration->ID != HOST_REGISTRATION || g_host.Registration != HOST_OBJECT_LIVE) {
        status = OS_ENOENT;
    }
    else if (capacity == 0) {
        status = OS_EINVALPARAMS;
    }
    else if (HostTakeFailure(&g_host.FailReads)) {
        // No output is valid. This is the worst that it can be, as these handles are still open.
        count = 0;
        for (uint32_t i = 0; i < g_host.HandleCount && count < capacity; i++) {
            if (g_host.Handles[i].State == HOST_RESOURCE_LIVE) {
                ids[count++] = HOST_RESOURCES + i;
            }
        }
        *countOut = count;
        status = OS_EINVALPARAMS;
    }
    else {
        count = g_host.PendingCount < capacity ? g_host.PendingCount : capacity;
        for (uint32_t i = 0; i < count; i++) {
            ids[i] = g_host.Pending[i];
            g_host.Handles[ids[i] - HOST_RESOURCES].State = HOST_RESOURCE_READ;
        }
        g_host.PendingCount -= count;
        memmove(&g_host.Pending[0], &g_host.Pending[count], g_host.PendingCount * sizeof(g_host.Pending[0]));
        g_host.Reads += count != 0;
        *countOut = count;
    }
    if (g_host.PendingCount != 0) {
        HostPost();
    }
    pthread_mutex_unlock(HOST_LOCK);
    return status;
}

oserr_t
OSNotificationQueuePost(OSHandle_t* handle, unsigned int flags)
{
    oserr_t status = OS_EOK;

    pthread_mutex_lock(HOST_LOCK);
    if (HostTakeFailure(&g_host.FailPost)) {
        status = OS_EUNKNOWN;
    }
    else if (handle->ID != HOST_REGISTRATION || !(flags & IOSETIN) || g_host.Registration != HOST_OBJECT_LIVE) {
        status = OS_ENOENT;
    }
    else {
        HostPost();
    }
    pthread_mutex_unlock(HOST_LOCK);
    return status;
}

oserr_t
OSHandlesFind(uuid_t id, struct OSHandle* handle)
{
    if (id != HOST_QUEUE || g_host.Queue != HOST_OBJECT_LIVE) {
        return OS_ENOENT;
    }
    *handle = (OSHandle_t) { .ID = id, .Type = OSHANDLE_HQUEUE };
    return OS_EOK;
}

/** Closes a handle of the server, or its registration. */
static oserr_t
HostRelease(OSHandle_t* handle)
{
    oserr_t status = OS_EOK;

    pthread_mutex_lock(HOST_LOCK);
    if (HostTakeFailure(&g_host.FailRelease)) {
        status = OS_EBUSY;
    }
    else if (handle->ID == HOST_REGISTRATION && g_host.Registration == HOST_OBJECT_LIVE) {
        // the job would go on with a registration that is gone
        CHECK(!g_host.Waiting);
        g_host.Registration = HOST_OBJECT_CLOSED;
        g_host.PendingCount = 0;
        for (uint32_t i = 0; i < g_host.HandleCount; i++) {
            if (g_host.Handles[i].State != HOST_RESOURCE_NONE) {
                g_host.Handles[i].State = HOST_RESOURCE_FREED;
            }
        }
    }
    else if (HostCloseHandle(handle->ID, HOST_SERVER)) {
        status = OS_ENOENT;
    }
    if (status == OS_EOK) {
        memset(handle, 0, sizeof(*handle));
    }
    pthread_mutex_unlock(HOST_LOCK);
    return status;
}

int
ioset(int flags)
{
    CHECK(flags == 0 && g_host.Queue != HOST_OBJECT_LIVE);
    if (HostTakeFailure(&g_host.FailQueue)) {
        errno = ENOMEM;
        return -1;
    }
    g_host.Queue = HOST_OBJECT_LIVE;
    return HOST_DESCRIPTOR;
}

uuid_t
GetNativeHandle(int descriptor)
{
#ifdef HOST_FIND_RING
    if (descriptor != HOST_DESCRIPTOR) {
        return HOST_FIND_RING(descriptor);
    }
#endif
    if (HostTakeFailure(&g_host.FailLookup)) {
        return UUID_INVALID;
    }
    return descriptor == HOST_DESCRIPTOR && g_host.Queue == HOST_OBJECT_LIVE ? HOST_QUEUE : UUID_INVALID;
}

/** The runner renames close in the file of the server. */
int
server_close(int descriptor)
{
    CHECK(descriptor == HOST_DESCRIPTOR && g_host.Queue == HOST_OBJECT_LIVE);
    CHECK(g_host.Registration != HOST_OBJECT_LIVE);
    g_host.Queue = HOST_OBJECT_CLOSED;
    return 0;
}

int
ioset_wait(int descriptor, struct ioset_event* events, int maxEvents, const struct timespec* until)
{
    CHECK(HOST_LOCKS_HELD == 0 && maxEvents >= 1 && until == NULL);
    pthread_mutex_lock(HOST_LOCK);
    CHECK(descriptor == HOST_DESCRIPTOR && g_host.Queue == HOST_OBJECT_LIVE &&
        g_host.Registration == HOST_OBJECT_LIVE);
    if (HostTakeFailure(&g_host.FailWaits)) {
        pthread_mutex_unlock(HOST_LOCK);
        errno = EIO;
        return -1;
    }

    g_host.Waiting = 1;
    pthread_cond_broadcast(HOST_CHANGED);
    while (!g_host.Posted || g_host.Held) {
        HOST_WAIT();
    }
    g_host.Waiting = 0;
    g_host.Posted = 0;
    pthread_mutex_unlock(HOST_LOCK);
    events[0].events = IOSETIN;
    events[0].data.handle = HOST_REGISTRATION;
    return 1;
}

#endif //!__SESSION_HOST_H__
