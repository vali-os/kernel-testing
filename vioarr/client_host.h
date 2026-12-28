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
 * The system below the window client and the Vioarr server in client_test.c: time, processes, the rings of
 * IPC, shared memory, and the handles and tokens of session_host.h. The link of gracht for Vali is the real
 * one. It calls ipsend and iprecv here.
 *
 * - A process is a thread with a security group of its own. When it ends, the kernel closes its handles and
 *   its ring, and unmaps its memory. A thread of the server has the group of the server.
 * - The time is a number. It moves only when every thread waits, and then to the next time that one of them
 *   waits for. So a busy host changes nothing, and a second of the test takes no second. If every thread
 *   waits and none of them for a time, the test hangs and is ended here.
 * - A ring takes 16 KiB. A message to a path that nobody has, or to a path whose ring is full, is refused, and
 *   so is one to a ring that is gone. Beyond a full ring the link has a queue for a handle, with a limit.
 * - The kernel puts the group and the ring of the sender on each message.
 * - Every client must take the handle of its session before it sends anything but open.
 */

#ifndef __CLIENT_HOST_H__
#define __CLIENT_HOST_H__

#include <gracht/link/vali.h>
#include <os/grants.h>
#include <os/memory.h>
#include <os/time.h>
#include <os/types/ipc.h>
#include <os/usched/job.h>

#define NEVER          UINT64_MAX
#define MILLISECONDS   1000ULL // the time is in microseconds
#define START_TIME     (1000ULL * MILLISECONDS)

#define RING_BYTES     0x4000U
#define QUEUE_BYTES    (32U * 1024U)
#define RING_HEADER    16U
#define FIRST_RING     100     // the descriptor of the first ring
#define FIRST_RING_ID  70001U
#define MOST_RINGS     8
#define MOST_MEMORIES  64
#define FIRST_MEMORY   300U

/** A thread that waits, until the condition holds or the time has come. */
struct Waiter {
    int          (*Condition)(void*);
    void*          Argument;
    uint64_t       Until;
    struct Waiter* Next;
};

struct Message {
    struct Message*     Next;
    IPCMessageContext_t Sender;
    unsigned int        Length;
    char                Data[];
};

/** Group is 0 when the ring is gone. */
struct Ring {
    uuid_t          Group;
    const char*     Path;
    struct Message* First;
    unsigned int    Bytes;
};

struct Attachment {
    uuid_t             Memory;
    uuid_t             Group;
    SHMHandle_t*       Handle;
    struct Attachment* Next;
};

struct Memory {
    int    File;
    size_t Size;
    int    References;
};

static struct {
    pthread_mutex_t    Lock;
    pthread_cond_t     Changed;
    uint64_t           Now;
    int                Threads;
    int                Waiting;
    struct Waiter*     Waiters;
    struct Ring        Rings[MOST_RINGS];
    int                RingCount;
    struct Memory      Memories[MOST_MEMORIES];
    int                MemoryCount;
    struct Attachment* Attachments;
} g_kernel = { .Lock = PTHREAD_MUTEX_INITIALIZER, .Changed = PTHREAD_COND_INITIALIZER, .Now = START_TIME };

// The security group of this thread.
static __thread uuid_t g_group;

static int HostIsPosted(void* argument);

// session_host.h uses the lock and the time of this file.
static void WaitUntil(int (*condition)(void*), void* argument, uint64_t until);
#define HOST_LOCKS_HELD      g_locksHeld
#define HOST_LOCK            (&g_kernel.Lock)
#define HOST_CHANGED         (&g_kernel.Changed)
#define HOST_WAIT()          WaitUntil(HostIsPosted, NULL, NEVER)
#define HOST_FIND_RING(ring) RingToHandle(ring)
static uuid_t RingToHandle(int descriptor);
#include "session_host.h"

static int
HostIsPosted(void* argument)
{
    (void)argument;
    return g_host.Posted && !g_host.Held;
}

static void LockKernel(void) { pthread_mutex_lock(&g_kernel.Lock); }
static void UnlockKernel(void) { pthread_mutex_unlock(&g_kernel.Lock); }

// ---------------------------------------------------------------------------------------------
// Time and threads

/** Moves the time if nobody can go on without that. */
static void
AdvanceTime(void)
{
    uint64_t next = NEVER;

    if (g_kernel.Waiting != g_kernel.Threads) {
        return;
    }
    for (struct Waiter* i = g_kernel.Waiters; i != NULL; i = i->Next) {
        if (i->Until <= g_kernel.Now || (i->Condition != NULL && i->Condition(i->Argument))) {
            return;
        }
        next = i->Until < next ? i->Until : next;
    }
    if (next == NEVER) {
        Fail("every thread waits, and none of them for a time");
    }
    g_kernel.Now = next;
    pthread_cond_broadcast(&g_kernel.Changed);
}

/** Waits with the lock held. */
static void
WaitUntil(int (*condition)(void*), void* argument, uint64_t until)
{
    struct Waiter  waiter = { condition, argument, until, g_kernel.Waiters };
    struct Waiter** link;

    CHECK(g_locksHeld == 0);
    g_kernel.Waiters = &waiter;
    g_kernel.Waiting++;
    while (g_kernel.Now < until && (condition == NULL || !condition(argument))) {
        AdvanceTime();
        if (g_kernel.Now < until) {
            pthread_cond_wait(&g_kernel.Changed, &g_kernel.Lock);
        }
    }
    g_kernel.Waiting--;
    for (link = &g_kernel.Waiters; *link != &waiter; link = &(*link)->Next) { }
    *link = waiter.Next;
}

static void
Sleep(uint64_t microseconds)
{
    LockKernel();
    WaitUntil(NULL, NULL, g_kernel.Now + microseconds);
    UnlockKernel();
}

struct Start {
    uuid_t Group;
    void (*Entry)(void*);
    void*  Argument;
};

/** A thread that is gone can be the last one that did not wait. */
static void
LeaveThreads(void)
{
    LockKernel();
    g_kernel.Threads--;
    pthread_cond_broadcast(&g_kernel.Changed);
    UnlockKernel();
}

static void*
RunThread(void* argument)
{
    struct Start start = *(struct Start*)argument;

    free(argument);
    g_group = start.Group;
    start.Entry(start.Argument);
    LeaveThreads();
    return NULL;
}

static pthread_t
StartThread(uuid_t group, void (*entry)(void*), void* argument)
{
    struct Start* start = malloc(sizeof(*start));
    pthread_t     thread;

    CHECK(start != NULL);
    *start = (struct Start) { group, entry, argument };
    LockKernel();
    g_kernel.Threads++;
    UnlockKernel();
    CHECK(pthread_create(&thread, NULL, RunThread, start) == 0);
    return thread;
}

int
usched_job_sleep_us(uint64_t microseconds)
{
    CHECK(microseconds != 0);
    Sleep(microseconds);
    return 0;
}

oserr_t
OSGetTime(enum OSTimeSource source, OSTimestamp_t* time)
{
    CHECK(source == OSTimeSource_MONOTONIC);
    LockKernel();
    time->Seconds = (int64_t)(g_kernel.Now / 1000000U);
    time->Nanoseconds = (int64_t)(g_kernel.Now % 1000000U) * 1000;
    UnlockKernel();
    return OS_EOK;
}

/** The deadlines of gracht. The runner renames timespec_get in its files. */
int
kernel_timespec_get(struct timespec* time, int base)
{
    LockKernel();
    time->tv_sec = (time_t)(g_kernel.Now / 1000000U);
    time->tv_nsec = (long)(g_kernel.Now % 1000000U) * 1000;
    UnlockKernel();
    return base;
}

// ---------------------------------------------------------------------------------------------
// IPC

static struct Ring*
FindRing(int descriptor)
{
    CHECK(descriptor >= FIRST_RING && descriptor < FIRST_RING + g_kernel.RingCount);
    return &g_kernel.Rings[descriptor - FIRST_RING];
}

static uuid_t
RingToHandle(int descriptor)
{
    return FIRST_RING_ID + (uuid_t)(descriptor - FIRST_RING);
}

int
ipcontext(unsigned int length, IPCAddress_t* address)
{
    int index;

    CHECK(length == RING_BYTES);
    LockKernel();
    index = g_kernel.RingCount++;
    CHECK(index < MOST_RINGS);
    g_kernel.Rings[index] = (struct Ring) { .Group = g_group };
    if (address != NULL) {
        CHECK(address->Type == IPC_ADDRESS_PATH && g_group == HOST_SERVER);
        g_kernel.Rings[index].Path = address->Data.Path;
    }
    UnlockKernel();
    return FIRST_RING + index;
}

// The program is one that does not take the handle and does not know it.
static int g_importSkipped;

/** Whether the process has the handle of a session. */
static int
HasSessionHandle(uuid_t group)
{
    for (uint32_t i = 0; i < g_host.HandleCount; i++) {
        if (g_host.Handles[i].Group == group) {
            return 1;
        }
    }
    return 0;
}

static struct Ring*
FindReceiver(const IPCAddress_t* address)
{
    for (int i = 0; i < g_kernel.RingCount; i++) {
        struct Ring* ring = &g_kernel.Rings[i];
        if (ring->Group != 0 && (address->Type == IPC_ADDRESS_HANDLE ?
            address->Data.GlobalHandleID == FIRST_RING_ID + (uuid_t)i :
            ring->Path != NULL && strcmp(ring->Path, address->Data.Path) == 0)) {
            return ring;
        }
    }
    return NULL;
}

static int
Send(int descriptor, const IPCAddress_t* address, const void* data, unsigned int length, unsigned int room)
{
    struct Message*  message = calloc(1, sizeof(*message) + length);
    struct Message** link;
    struct Ring*     ring;
    uint16_t         service;
    int              error = 0;

    CHECK(message != NULL && length >= GRACHT_MESSAGE_HEADER_SIZE);
    memcpy(&service, (const char*)data + 8, sizeof(service));
    LockKernel();
    CHECK(FindRing(descriptor)->Group == g_group);
    ring = FindReceiver(address);
    if (ring == NULL) {
        error = ENOENT;
    }
    else if (ring->Bytes + length + RING_HEADER > room) {
        error = room == RING_BYTES ? EBUSY : ENOBUFS;
    }
    else {
        if (ring->Group == HOST_SERVER && !g_importSkipped && !HasSessionHandle(g_group) &&
            (service != SERVICE_WM_CORE_ID || ((const char*)data)[10] != SERVICE_WM_CORE_OPEN_ID)) {
            Fail("process %u calls %u without the handle of its session", g_group, service);
        }
        message->Sender = (IPCMessageContext_t) {
            .SenderGroupGlobalHandleID = g_group, .SenderGlobalHandleID = RingToHandle(descriptor)
        };
        message->Length = length;
        memcpy(&message->Data[0], data, length);
        for (link = &ring->First; *link != NULL; link = &(*link)->Next) { }
        *link = message;
        ring->Bytes += length + RING_HEADER;
        pthread_cond_broadcast(&g_kernel.Changed);
    }
    UnlockKernel();
    if (error) {
        free(message);
        errno = error;
        return -1;
    }
    return 0;
}

int
ipsend(int descriptor, IPCAddress_t* address, const void* data, unsigned int length, const struct timespec* deadline)
{
    CHECK(deadline == NULL);
    return Send(descriptor, address, data, length, RING_BYTES);
}

// The send queues of the link (queue.c). A message that waits there comes after the ones in the ring.

int
gracht_vali_has_queue(struct gracht_link_vali* link, const IPCAddress_t* address)
{
    (void)link; (void)address;
    return 0;
}

int
gracht_vali_queue_send(struct gracht_link_vali* link, IPCAddress_t* address, const void* data, unsigned int length)
{
    if (address->Type != IPC_ADDRESS_HANDLE) {
        errno = EBUSY;
        return -1;
    }
    return Send(gracht_link_get_handle((struct gracht_link*)link), address, data, length, RING_BYTES + QUEUE_BYTES);
}

void gracht_vali_queue_close(struct gracht_link_vali* link) { (void)link; }

static int
HasMessage(void* ring)
{
    return ((struct Ring*)ring)->First != NULL;
}

int
iprecv(int descriptor, void* buffer, unsigned int length, int flags, const struct timespec* deadline,
    IPCMessageContext_t* sender)
{
    struct Ring*    ring;
    struct Message* message;
    uint64_t        until = NEVER;
    int             count;

    LockKernel();
    ring = FindRing(descriptor);
    CHECK(ring->Group == g_group);
    if (!(flags & IPC_DONTWAIT)) {
        if (deadline != NULL) {
            until = (uint64_t)deadline->tv_sec * 1000000U + (uint64_t)deadline->tv_nsec / 1000U;
        }
        WaitUntil(HasMessage, ring, until);
    }

    message = ring->First;
    if (message == NULL) {
        UnlockKernel();
        errno = flags & IPC_DONTWAIT ? ENODATA : ETIME;
        return -1;
    }
    CHECK(message->Length <= length);
    ring->First = message->Next;
    ring->Bytes -= message->Length + RING_HEADER;
    UnlockKernel();

    count = (int)message->Length;
    *sender = message->Sender;
    memcpy(buffer, &message->Data[0], message->Length);
    free(message);
    return count;
}

static void
CloseRing(struct Ring* ring)
{
    ring->Group = 0;
    while (ring->First != NULL) {
        struct Message* message = ring->First;
        ring->First = message->Next;
        free(message);
    }
}

/** The runner renames close in the files of the link. */
int
ring_close(int descriptor)
{
    LockKernel();
    CHECK(FindRing(descriptor)->Group == g_group);
    CloseRing(FindRing(descriptor));
    UnlockKernel();
    return 0;
}

int
ioset_ctrl(int set, int operation, int descriptor, struct ioset_event* event)
{
    (void)set; (void)operation; (void)descriptor; (void)event;
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Shared memory

static int g_memoryFails;
static int g_serverPools; // the attachments of the server

size_t MemoryPageSize(void) { return HOST_PAGE_SIZE; }

static struct Memory*
FindMemory(uuid_t id)
{
    CHECK(id >= FIRST_MEMORY && id < FIRST_MEMORY + (uuid_t)g_kernel.MemoryCount);
    return &g_kernel.Memories[id - FIRST_MEMORY];
}

static void
Attach(uuid_t id, size_t length, OSHandle_t* handleOut)
{
    struct Attachment* attachment = calloc(1, sizeof(*attachment));
    SHMHandle_t*       handle = calloc(1, sizeof(*handle));

    CHECK(attachment != NULL && handle != NULL);
    handle->ID = id;
    handle->Length = length;
    *attachment = (struct Attachment) { id, g_group, handle, g_kernel.Attachments };
    g_kernel.Attachments = attachment;
    FindMemory(id)->References++;
    *handleOut = (OSHandle_t) { .ID = id, .Type = OSHANDLE_SHM, .Payload = handle };
    if (g_group == HOST_SERVER) {
        g_serverPools++;
    }
}

static void
Map(SHMHandle_t* handle, int access)
{
    handle->Buffer = mmap(NULL, handle->Length, access, MAP_SHARED, FindMemory(handle->ID)->File, 0);
    CHECK(handle->Buffer != MAP_FAILED);
}

static void
Detach(struct Attachment** link)
{
    struct Attachment* attachment = *link;
    struct Memory*     memory = FindMemory(attachment->Memory);

    *link = attachment->Next;
    if (attachment->Handle->Buffer != NULL) {
        CHECK(munmap(attachment->Handle->Buffer, attachment->Handle->Length) == 0);
    }
    if (attachment->Group == HOST_SERVER) {
        g_serverPools--;
    }
    if (--memory->References == 0) {
        CHECK(close(memory->File) == 0);
    }
    free(attachment->Handle);
    free(attachment);
}

oserr_t
SHMCreate(SHM_t* shm, OSHandle_t* handleOut)
{
    char   name[32];
    uuid_t id;

    CHECK(shm->Flags == (SHM_COMMIT | SHM_CLEAN) && shm->Access == (SHM_ACCESS_READ | SHM_ACCESS_WRITE));
    CHECK(shm->Size != 0 && shm->Size % HOST_PAGE_SIZE == 0);
    if (g_memoryFails) {
        return OS_EOOM;
    }
    LockKernel();
    CHECK(g_kernel.MemoryCount < MOST_MEMORIES);
    id = FIRST_MEMORY + (uuid_t)g_kernel.MemoryCount++;
    snprintf(name, sizeof(name), "client-%u", id);
    *FindMemory(id) = (struct Memory) { memfd_create(name, 0), shm->Size, 0 };
    CHECK(FindMemory(id)->File >= 0 && ftruncate(FindMemory(id)->File, (off_t)shm->Size) == 0);
    Attach(id, shm->Size, handleOut);
    Map(handleOut->Payload, PROT_READ | PROT_WRITE);
    UnlockKernel();
    return OS_EOK;
}

oserr_t
SHMAttachToken(const GrantToken_t* token, OSHandle_t* handleOut)
{
    oserr_t status;
    uuid_t  id;

    LockKernel();
    status = HostTokenImport(token, &id);
    if (status == OS_EOK) {
        Attach(id, token->Options.Data.SHM.Length, handleOut);
    }
    UnlockKernel();
    return status;
}

oserr_t
SHMMap(OSHandle_t* handle, size_t offset, size_t length, unsigned int flags)
{
    // buffer_test.c checks the rules of a mapping
    CHECK(g_group == HOST_SERVER && offset == 0 && length == ((SHMHandle_t*)handle->Payload)->Length);
    CHECK(flags == (SHM_ACCESS_READ | SHM_ACCESS_COMMIT));
    LockKernel();
    Map(handle->Payload, PROT_READ);
    UnlockKernel();
    return OS_EOK;
}

void*  SHMBuffer(OSHandle_t* handle) { return ((SHMHandle_t*)handle->Payload)->Buffer; }
size_t SHMBufferLength(OSHandle_t* handle) { return ((SHMHandle_t*)handle->Payload)->Length; }

oserr_t
SHMRelease(OSHandle_t* handle)
{
    struct Attachment** link;

    LockKernel();
    for (link = &g_kernel.Attachments; *link != NULL && (*link)->Handle != handle->Payload; link = &(*link)->Next) { }
    CHECK(*link != NULL && (*link)->Group == g_group);
    Detach(link);
    UnlockKernel();
    memset(handle, 0, sizeof(*handle));
    return OS_EOK;
}

// ---------------------------------------------------------------------------------------------
// Handles and tokens

static int g_importFails;

oserr_t
OSGrantTokenCreate(uuid_t id, const GrantTokenOptions_t* options, GrantToken_t* tokenOut)
{
    oserr_t status;

    if (g_group == HOST_SERVER) {
        return HostHandleTokenCreate(id, options, tokenOut);
    }
    LockKernel();
    status = HostTokenCreate(id, FindMemory(id)->Size, options, tokenOut);
    UnlockKernel();
    return status;
}

oserr_t
OSGrantTokenRevoke(uuid_t control)
{
    return HostHandleTokenRevoke(control);
}

oserr_t
OSHandleImport(const GrantToken_t* token, OSHandle_t* handleOut)
{
    uuid_t  resource;
    oserr_t status;

    if (g_importFails) {
        return OS_ECANCELLED;
    }
    if (g_importSkipped) {
        *handleOut = (OSHandle_t) { .ID = HOST_RESOURCES + HOST_HANDLES, .Type = OSHANDLE_NULL };
        return OS_EOK;
    }
    LockKernel();
    status = HostTokenImportAs(token, GrantTokenResourceTypeProvider, g_group, &resource);
    if (status == OS_EOK) {
        *handleOut = (OSHandle_t) { .ID = HostAddHandle(resource, g_group), .Type = OSHANDLE_NULL };
        HostDropReference(resource); // the one of the token
    }
    UnlockKernel();
    return status;
}

oserr_t
OSHandleRelease(struct OSHandle* handle)
{
    int status;

    if (g_group == HOST_SERVER) {
        return HostRelease(handle);
    }
    LockKernel();
    status = HostCloseHandle(handle->ID, g_group);
    UnlockKernel();
    memset(handle, 0, sizeof(*handle));
    return status ? OS_ENOENT : OS_EOK;
}

int OsErrToErrNoCode(oserr_t status) { return status == OS_ECANCELLED ? ECANCELED : EINVAL; }

/** The process of this thread ends. The kernel takes back everything that it has. */
static void
EndProcess(void)
{
    LockKernel();
    for (int i = 0; i < g_kernel.RingCount; i++) {
        if (g_kernel.Rings[i].Group == g_group) {
            CloseRing(&g_kernel.Rings[i]);
        }
    }
    for (struct Attachment** link = &g_kernel.Attachments; *link != NULL;) {
        if ((*link)->Group == g_group) {
            Detach(link);
        }
        else {
            link = &(*link)->Next;
        }
    }
    for (uint32_t i = 0; i < g_host.HandleCount; i++) {
        (void)HostCloseHandle(HOST_RESOURCES + i, g_group);
    }
    UnlockKernel();
}

#endif //!__CLIENT_HOST_H__
