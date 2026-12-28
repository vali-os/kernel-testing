// The kernel that testing/useraccess_cost_test.py gives to the part cost of useraccess.c.
//
// Each call answers what the real one answers for the same arguments and the same state. The
// comment at a call names the function that decides it. The runner checks that the text it was
// read from is still there (ANSWERS). There is one thread, so a call that would sleep in the
// kernel without a deadline ends the test.
#ifndef __USERACCESS_COST_HOST_H__
#define __USERACCESS_COST_HOST_H__

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <os/osdefs.h> // The real numbers of the answers

#define HOST_PAGE     4096U
#define HOST_HANDLES  8
#define HOST_AREAS    8
#define HOST_MESSAGES 64
#define HOST_THREAD   78 // The ID of a thread is never UUID_INVALID

// What the header of a ring, of a packet and of a message take away from the ring.
#define HOST_RING_HEADER    40U
#define HOST_MESSAGE_HEADER 24U

typedef struct { int64_t Seconds, Nanoseconds; } OSTimestamp_t;
typedef struct { uuid_t ID; } OSHandle_t;
typedef struct { char Bytes[64]; } OSMemoryDescriptor_t;
typedef struct { _Atomic(int)* Futex0; int Expected0, Flags; OSTimestamp_t* Deadline; } OSFutexParameters_t;
typedef struct { const char* Name; } OSThreadParameters_t;
typedef struct { uuid_t ID; } IPCAddress_t;
typedef struct { uuid_t Sender; } IPCMessageContext_t;
struct ioset_event { unsigned int events; };
struct ServiceStartupOptions { int Value; };
typedef void (*__sa_handler_t)(int);

#define _In_
#define _Out_
#define _CRT_UNUSED(x) (void)(x)
#define IPC_ADDRESS_HANDLE_INIT(handle) { (handle) }
#define NSEC_PER_SEC 1000000000LL
enum { MEMORY_COMMIT = 1, MEMORY_CLEAN = 2, MEMORY_READ = 0x100, MEMORY_WRITE = 0x200, IPC_DONTWAIT = 1,
       IOSETIN = 1, IOSET_ADD = 1, FUTEX_FLAG_WAKE = 1, FUTEX_FLAG_WAIT = 2, FUTEX_FLAG_PRIVATE = 32,
       OSTimeSource_MONOTONIC = 0 };
#define NOTICE(format, ...) printf(format "\n", ##__VA_ARGS__)
#define ERROR(format, ...) printf(format "\n", ##__VA_ARGS__)

enum HostKind { HOST_NONE, HOST_RING, HOST_SET };

struct HostHandle {
    enum HostKind Kind;
    size_t        Capacity;                // of a ring
    size_t        Used;
    unsigned int  Lengths[HOST_MESSAGES];  // the messages in a ring, the oldest first
    int           Count;
    uuid_t        Set;                     // the set that the handle was added to
    unsigned int  Events;                  // that the set has not handed out yet
};

struct HostArea {
    uint8_t* Start;
    size_t   Length;
};

static struct HostHandle g_hostHandles[HOST_HANDLES]; // The ID is the index, and 0 is no handle
static struct HostArea   g_hostAreas[HOST_AREAS];
static int64_t           g_hostNow = NSEC_PER_SEC;

static oserr_t
HostStop(
    const char* reason)
{
    printf("HOST %s\n", reason);
    fflush(stdout);
    _exit(3);
}

static int
HostHasPassed(
    const OSTimestamp_t* deadline)
{
    return deadline->Seconds * NSEC_PER_SEC + deadline->Nanoseconds <= g_hostNow;
}

static struct HostHandle*
HostFind(
    uuid_t        id,
    enum HostKind kind)
{
    return id < HOST_HANDLES && g_hostHandles[id].Kind == kind ? &g_hostHandles[id] : NULL;
}

static oserr_t
HostCreate(
    enum HostKind kind,
    size_t        capacity,
    OSHandle_t*   handleOut)
{
    for (uuid_t id = 1; id < HOST_HANDLES; id++) {
        if (g_hostHandles[id].Kind == HOST_NONE) {
            g_hostHandles[id] = (struct HostHandle) { .Kind = kind, .Capacity = capacity };
            handleOut->ID = id;
            return OS_EOK;
        }
    }
    return HostStop("has too few handles");
}

// ScThreadGetCurrentId, kernel/api/threads.c.
#define Syscall_ThreadId() HOST_THREAD

// ScSystemTime, kernel/api/time.c: OS_EOK for this clock.
static oserr_t
OSGetTime(
    int            source,
    OSTimestamp_t* timeOut)
{
    if (source != OSTimeSource_MONOTONIC) {
        return HostStop("has only the monotonic clock");
    }
    g_hostNow += 1000;
    timeOut->Seconds = g_hostNow / NSEC_PER_SEC;
    timeOut->Nanoseconds = g_hostNow % NSEC_PER_SEC;
    return OS_EOK;
}

// FutexWait, kernel/sync/futex.c: OS_EINTERRUPTED when the word has another value. The value is
// looked at first, so a deadline that has passed changes nothing.
static oserr_t
HostFutexWait(
    const OSFutexParameters_t* parameters)
{
    if (*parameters->Futex0 != parameters->Expected0) {
        return OS_EINTERRUPTED;
    }
    if (parameters->Deadline == NULL || !HostHasPassed(parameters->Deadline)) {
        return HostStop("sleeps on a word that nobody wakes");
    }
    return OS_ETIMEOUT;
}
#define Syscall_FutexWait(context, parameters) HostFutexWait(parameters)

// __FutexWake, kernel/sync/futex.c: OS_ENOENT when nobody waits. With one thread nobody ever does.
#define Syscall_FutexWake(parameters) ((void)(parameters), (oserr_t)OS_ENOENT)

// ScSHMCreate behind IPCContextCreate, librt/libos/ipc.c.
static oserr_t
IPCContextCreate(
    size_t        size,
    IPCAddress_t* address,
    OSHandle_t*   handleOut)
{
    (void)address;
    return size <= HOST_RING_HEADER ? OS_EINVALPARAMS : HostCreate(HOST_RING, size - HOST_RING_HEADER, handleOut);
}

// __ReservePacket and IpcContextSendMultiple, kernel/ipc.c: OS_EOK when the ring has room, and the
// deadline is not looked at then. Without room OS_EBUSY, or OS_ETIMEOUT when a deadline has passed.
static oserr_t
IPCContextSend(
    OSHandle_t*          handle,
    IPCAddress_t*        address,
    const void*          data,
    unsigned int         length,
    const OSTimestamp_t* deadline,
    void*                context)
{
    struct HostHandle* ring = HostFind(address->ID, HOST_RING);

    (void)context;
    if (data == NULL || length == 0 || ring == NULL || HostFind(handle->ID, HOST_RING) == NULL) {
        return HostStop("got a message without a ring or without data");
    }
    if (ring->Count == HOST_MESSAGES || ring->Used + length + HOST_MESSAGE_HEADER > ring->Capacity) {
        if (deadline == NULL) {
            return OS_EBUSY;
        }
        return HostHasPassed(deadline) ? OS_ETIMEOUT : HostStop("sleeps on a full ring");
    }
    ring->Lengths[ring->Count++] = length;
    ring->Used += length + HOST_MESSAGE_HEADER;
    return OS_EOK;
}

// IPCContextRecv, librt/libos/ipc.c: OS_EOK with and without a message. The length tells which.
static oserr_t
IPCContextRecv(
    OSHandle_t*          handle,
    void*                buffer,
    unsigned int         length,
    int                  flags,
    const OSTimestamp_t* deadline,
    void*                async,
    IPCMessageContext_t* contextOut,
    size_t*              receivedOut)
{
    struct HostHandle* ring = HostFind(handle->ID, HOST_RING);

    (void)buffer;
    (void)deadline;
    (void)async;
    (void)contextOut;
    *receivedOut = 0;
    if (ring == NULL || (ring->Count == 0 && !(flags & IPC_DONTWAIT))) {
        return HostStop("sleeps on an empty ring");
    }
    if (ring->Count != 0) {
        *receivedOut = ring->Lengths[0] < length ? ring->Lengths[0] : length;
        ring->Used -= ring->Lengths[0] + HOST_MESSAGE_HEADER;
        ring->Count--;
        memmove(&ring->Lengths[0], &ring->Lengths[1], ring->Count * sizeof(ring->Lengths[0]));
    }
    return OS_EOK;
}

#define OSNotificationQueueCreate(flags, handle) HostCreate(HOST_SET, 0, handle)

static oserr_t
OSNotificationQueueCtrl(
    OSHandle_t*         set,
    int                 operation,
    OSHandle_t*         handle,
    struct ioset_event* event)
{
    if (operation != IOSET_ADD || event->events != IOSETIN || HostFind(set->ID, HOST_SET) == NULL) {
        return HostStop("knows no such change of a set");
    }
    g_hostHandles[handle->ID].Set = set->ID;
    return OS_EOK;
}

// MarkHandle, kernel/handles/set.c: OS_ENOENT for a handle that is in no set, and OS_EOK else, also
// when the event was reported before.
static oserr_t
OSNotificationQueuePost(
    OSHandle_t*  handle,
    unsigned int flags)
{
    if (g_hostHandles[handle->ID].Set == 0) {
        return OS_ENOENT;
    }
    g_hostHandles[handle->ID].Events |= flags;
    return OS_EOK;
}

// WaitForHandleSet, kernel/handles/set.c: OS_EOK with the events that are there. The deadline is
// only looked at when there is none.
static oserr_t
OSNotificationQueueWait(
    OSHandle_t*          set,
    struct ioset_event*  events,
    int                  maxEvents,
    int                  pollEvents,
    const OSTimestamp_t* deadline,
    int*                 countOut,
    void*                context)
{
    (void)context;
    *countOut = 0;
    if (maxEvents <= 0 || pollEvents != 0) {
        return OS_EINVALPARAMS;
    }
    for (int i = 1; i < HOST_HANDLES && *countOut < maxEvents; i++) {
        if (g_hostHandles[i].Set == set->ID && g_hostHandles[i].Events != 0) {
            events[(*countOut)++].events = g_hostHandles[i].Events;
            g_hostHandles[i].Events = 0;
        }
    }
    if (*countOut != 0) {
        return OS_EOK;
    }
    if (deadline == NULL || !HostHasPassed(deadline)) {
        return HostStop("sleeps on a set without events");
    }
    return OS_ETIMEOUT;
}

static struct HostArea*
HostFindArea(
    const void* address,
    size_t      length)
{
    for (int i = 0; i < HOST_AREAS; i++) {
        struct HostArea* area = &g_hostAreas[i];
        if (area->Start != NULL && (const uint8_t*)address >= area->Start &&
            (const uint8_t*)address + length <= area->Start + area->Length) {
            return area;
        }
    }
    return NULL;
}

// ScMemoryAllocate, kernel/api/memory.c.
static oserr_t
MemoryAllocate(
    void*        hint,
    size_t       length,
    unsigned int flags,
    void**       memoryOut)
{
    struct HostArea* area = &g_hostAreas[0];

    (void)hint;
    (void)flags;
    while (area->Start != NULL) {
        if (++area == &g_hostAreas[HOST_AREAS]) {
            return HostStop("has memory that the program does not give back");
        }
    }
    area->Start = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    area->Length = length;
    if (area->Start == MAP_FAILED) {
        return HostStop("has no memory");
    }
    *memoryOut = area->Start;
    return OS_EOK;
}

// MSAllocationFree, kernel/memory/space/allocations.c: OS_EOK when the whole allocation is free, and
// OS_EINCOMPLETE when pages of it are left. The part cost frees no parts, so those are not kept.
static oserr_t
MemoryFree(
    void*  memory,
    size_t length)
{
    struct HostArea* area = HostFindArea(memory, length);

    if (area == NULL) {
        return HostStop("got memory to free that is not allocated");
    }
    if (area->Length != length) {
        return OS_EINCOMPLETE;
    }
    munmap(memory, length);
    area->Start = NULL;
    return OS_EOK;
}

// ScMemoryQueryAttributes, kernel/api/memory.c: OS_EOK for pages of the program that it has touched.
static oserr_t
MemoryQueryAttributes(
    void*         memory,
    size_t        length,
    unsigned int* attributes)
{
    if (HostFindArea(memory, length) == NULL) {
        return HostStop("got a question about memory that is not allocated");
    }
    for (size_t i = 0; i < length / HOST_PAGE; i++) {
        attributes[i] = MEMORY_READ | MEMORY_WRITE | MEMORY_COMMIT;
    }
    return OS_EOK;
}

// Only other parts of the program use these.
#define MemoryQueryAllocation(memory, descriptor) HostStop("does not know MemoryQueryAllocation")
#define MemoryProtect(...) HostStop("does not know MemoryProtect")
#define ThreadsCreate(...) HostStop("does not know ThreadsCreate")
#define ThreadsJoin(...) HostStop("does not know ThreadsJoin")
#define ThreadsSignal(...) HostStop("does not know ThreadsSignal")
#define ThreadsYield() HostStop("does not know ThreadsYield")
#define ThreadsCurrentId() HOST_THREAD
#define Syscall_ThreadYield() 0       // The program only takes the numbers of these two
#define Syscall_ThreadSignal(...) 1
#define ThreadParametersInitialize(parameters) ((parameters)->Name = NULL)
#define usched_job_sleep_us(time) ((void)(time), 0)

static uuid_t
usched_job_queue(
    void (*function)(void*, void*),
    void*  argument)
{
    function(argument, NULL);
    return 1;
}

void ServiceInitialize(struct ServiceStartupOptions*);

int
main(void)
{
    ServiceInitialize(NULL);
    printf("HOST ends\n");
    return 0;
}

#endif // !__USERACCESS_COST_HOST_H__
