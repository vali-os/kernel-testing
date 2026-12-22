// Test how the socket, IPC and I/O set calls of libc use the handle of their
// descriptor while they wait. The calls, the descriptor table and close() are
// the production code. The functions of libos below them are replaced, and each
// of them stands for the wait.
//
// There are two kinds of calls:
// - A call that needs only the ID of the OS handle while it waits. It must give
//   its use back before the wait. A close on another thread then releases the OS
//   handle at once, which is what ends the wait in netd or the kernel.
// - A call that uses memory of the handle during or after the wait, such as a
//   ring. It must hold its use for the whole call. A close on another thread
//   then leaves the clean up to the end of the call.
//
// The replaced function plays the other thread: it closes the descriptor in the
// middle of the wait and checks that the clean up ran, or did not run. Every
// call is also closed right after it returned, on success and on each way it can
// fail. A use that was not given back then leaves the OS handle open, and a use
// that was given back twice is a use after free.

#include "libc_descriptor_support.inc"

#include <inet/local.h>
#include <inet/socket.h>
#include <internal/_tls.h>
#include <ioset.h>
#include <ipcontext.h>
#include <os/ipc.h>
#include <os/notification_queue.h>
#include <os/services/net.h>

#define CALL_THREADS 4
#define CALL_ROUNDS  500

#define HANDLE_ID   700
#define HANDLE_DATA 0x5553

static struct thread_storage g_tls;

struct thread_storage*
__tls_current(void)
{
    return &g_tls;
}

// What the replaced functions of libos do. g_closeIod is closed in the middle of
// the next wait when it is not -1. g_osStatus is the result of every wait.
static int         g_closeIod = -1;
static oserr_t     g_osStatus;
static _Atomic(int) g_waits;

static oserr_t
__NewHandle(OSHandle_t* handle)
{
    int* data = malloc(sizeof(int));

    CHECK(data != NULL);
    *data = HANDLE_DATA;
    *handle = (OSHandle_t) { .ID = HANDLE_ID, .Type = OSHANDLE_SOCKET, .Payload = data };
    return OS_EOK;
}

static void
__CloseDuringWait(int expectedReleases)
{
    int iod = g_closeIod;
    int before = atomic_load(&g_osReleases);

    if (iod == -1) {
        return;
    }
    g_closeIod = -1;
    CHECK(close(iod) == 0);
    CHECK(atomic_load(&g_osReleases) == before + expectedReleases);
}

// A wait that needs only the ID. The payload may be gone already.
static oserr_t
__WaitWithID(OSHandle_t* handle)
{
    atomic_fetch_add(&g_waits, 1);
    __CloseDuringWait(1);
    CHECK(handle->ID == HANDLE_ID && handle->Type == OSHANDLE_SOCKET);
    return g_osStatus;
}

// A wait that uses memory of the handle after it was woken. The memory is read
// before the clean up is checked, so a missing use is a use after free.
static oserr_t
__WaitWithMemory(OSHandle_t* handle)
{
    int iod = g_closeIod;
    int before = atomic_load(&g_osReleases);

    atomic_fetch_add(&g_waits, 1);
    if (iod != -1) {
        g_closeIod = -1;
        CHECK(close(iod) == 0);
    }
    CHECK(handle->ID == HANDLE_ID && *(int*)handle->Payload == HANDLE_DATA);
    if (iod != -1) {
        CHECK(atomic_load(&g_osReleases) == before);
    }
    return g_osStatus;
}

// socketpair opens its sockets itself, so the test learns their numbers from
// the array that it passed. g_failSocketOpen is the number of the open that
// fails.
static int   g_opens;
static int   g_failSocketOpen;
static int*  g_pairIods;
static int   g_closePairDuringWait;
static void (*g_onSecondOpen)(void);

oserr_t
OSSocketOpen(int domain, int type, int protocol, OSHandle_t* handleOut)
{
    (void)domain;
    (void)type;
    (void)protocol;
    g_opens++;
    if (g_opens == g_failSocketOpen) {
        return OS_EBUSY;
    }
    if (g_opens == 2 && g_onSecondOpen != NULL) {
        g_onSecondOpen();
    }
    return __NewHandle(handleOut);
}

oserr_t
OSSocketPair(OSHandle_t* sock0, OSHandle_t* sock1)
{
    atomic_fetch_add(&g_waits, 1);
    if (g_closePairDuringWait) {
        g_closeIod = g_pairIods[0];
        __CloseDuringWait(1);
        g_closeIod = g_pairIods[1];
        __CloseDuringWait(1);
    }
    CHECK(sock0->ID == HANDLE_ID && sock1->ID == HANDLE_ID);
    return g_osStatus;
}

oserr_t
OSSocketAccept(OSHandle_t* handle, struct sockaddr* address, socklen_t* addressLength, OSHandle_t* handleOut)
{
    oserr_t oserr = __WaitWithID(handle);

    (void)address;
    (void)addressLength;
    return oserr == OS_EOK ? __NewHandle(handleOut) : oserr;
}

oserr_t
OSSocketBind(OSHandle_t* handle, const struct sockaddr* address, socklen_t length)
{
    (void)address;
    (void)length;
    return __WaitWithID(handle);
}

oserr_t
OSSocketConnect(OSHandle_t* handle, const struct sockaddr* address, socklen_t length)
{
    (void)address;
    (void)length;
    return __WaitWithID(handle);
}

oserr_t
OSSocketAddress(OSHandle_t* handle, int type, struct sockaddr* address, socklen_t length)
{
    (void)type;
    (void)address;
    (void)length;
    return __WaitWithID(handle);
}

oserr_t
OSSocketSetOption(OSHandle_t* handle, int protocol, int option, const void* data, socklen_t length)
{
    (void)protocol;
    (void)option;
    (void)data;
    (void)length;
    return __WaitWithID(handle);
}

oserr_t
OSSocketOption(OSHandle_t* handle, int protocol, int option, void* data, socklen_t* length)
{
    (void)protocol;
    (void)option;
    (void)data;
    (void)length;
    return __WaitWithID(handle);
}

oserr_t
OSSocketShutdown(OSHandle_t* handle, enum OSocketShutdownType type)
{
    (void)type;
    return __WaitWithID(handle);
}

oserr_t
IPCContextSend(OSHandle_t* handle, IPCAddress_t* address, const void* data, unsigned int length,
               OSTimestamp_t* deadline, OSAsyncContext_t* asyncContext)
{
    (void)address;
    (void)data;
    (void)length;
    (void)deadline;
    (void)asyncContext;
    return __WaitWithID(handle);
}

oserr_t
OSNotificationQueueWait(OSHandle_t* setHandle, struct ioset_event* events, int maxEvents, int pollEvents,
                        OSTimestamp_t* deadline, int* numEventsOut, OSAsyncContext_t* asyncContext)
{
    (void)events;
    (void)maxEvents;
    (void)deadline;
    (void)asyncContext;
    *numEventsOut = pollEvents;
    return __WaitWithID(setHandle);
}

// ioset_wait asks the level-triggered entries of a set for their data. Every
// socket has one byte.
oserr_t
OSSocketRecvPipe(OSHandle_t* handle, streambuffer_t** pipeOut)
{
    (void)handle;
    *pipeOut = NULL;
    return OS_EOK;
}

void
streambuffer_get_bytes_available_in(streambuffer_t* stream, size_t* bytesAvailable)
{
    (void)stream;
    *bytesAvailable = 1;
}

oserr_t
OSSocketListen(OSHandle_t* handle, int queueSize)
{
    (void)queueSize;
    return __WaitWithMemory(handle);
}

oserr_t
OSSocketSend(OSHandle_t* handle, const struct msghdr* message, int flags, size_t* count)
{
    (void)message;
    (void)flags;
    *count = 0;
    return __WaitWithMemory(handle);
}

oserr_t
OSSocketRecv(OSHandle_t* handle, struct msghdr* message, int flags, size_t* count)
{
    (void)message;
    (void)flags;
    *count = 0;
    return __WaitWithMemory(handle);
}

// Set when a message without bytes arrives, which iprecv reports as ENODATA.
static int g_emptyMessage;

oserr_t
IPCContextRecv(OSHandle_t* handle, void* buffer, unsigned int length, int flags,
               OSTimestamp_t* deadline, OSAsyncContext_t* asyncContext,
               IPCMessageContext_t* context, size_t* count)
{
    (void)buffer;
    (void)length;
    (void)flags;
    (void)deadline;
    (void)asyncContext;
    (void)context;
    *count = g_emptyMessage ? 0 : 1;
    return __WaitWithMemory(handle);
}

oserr_t
IPCContextCreate(size_t length, IPCAddress_t* address, OSHandle_t* handleOut)
{
    (void)length;
    (void)address;
    return __NewHandle(handleOut);
}

oserr_t
OSNotificationQueueCreate(unsigned int flags, OSHandle_t* handleOut)
{
    (void)flags;
    return __NewHandle(handleOut);
}

// ioset_ctrl uses two handles. The one that is not under test only has to stay.
static int g_checkSet;

oserr_t
OSNotificationQueueCtrl(OSHandle_t* setHandle, int operation, OSHandle_t* handle, struct ioset_event* event)
{
    (void)operation;
    (void)event;
    CHECK(setHandle->ID == HANDLE_ID && handle->ID == HANDLE_ID);
    return __WaitWithMemory(g_checkSet ? setHandle : handle);
}

// Closes a descriptor and checks that the clean up ran before close returned,
// which it only does when nobody has a use on the handle.
static void
__CloseAndCheck(int iod)
{
    int before = atomic_load(&g_osReleases);

    CHECK(atomic_load(&stdio_handle_get(iod)->Uses) == 1);
    CHECK(close(iod) == 0);
    CHECK(atomic_load(&g_osReleases) == before + 1);
    CHECK(stdio_handle_get(iod) == NULL);
}

/**
 * The calls. Each gets the descriptor under test and returns what the call
 * returned. g_otherIod is an open I/O set or event for ioset_ctrl.
 */

static int                     g_otherIod;
static struct sockaddr_storage g_address;
static char                    g_buffer[8];

static int
__CallAccept(int iod)
{
    int accepted = accept(iod, NULL, NULL);

    // The accepted socket is a descriptor of its own. It can have the same number
    // when the listening one was closed during the wait.
    if (accepted >= 0) {
        __CloseAndCheck(accepted);
        return 0;
    }
    return accepted;
}

static int __CallBind(int iod) { return bind(iod, (struct sockaddr*)&g_address, sizeof(g_address)); }
static int __CallConnect(int iod) { return connect(iod, (struct sockaddr*)&g_address, sizeof(g_address)); }
static int __CallListen(int iod) { return listen(iod, 1); }
static int __CallShutdown(int iod) { return shutdown(iod, SHUT_RDWR); }
static int __CallSend(int iod) { return (int)send(iod, g_buffer, sizeof(g_buffer), 0); }
static int __CallRecv(int iod) { return (int)recv(iod, g_buffer, sizeof(g_buffer), 0); }

static int
__CallPeerName(int iod)
{
    socklen_t length = sizeof(g_address);
    return getpeername(iod, (struct sockaddr*)&g_address, &length);
}

static int
__CallSockName(int iod)
{
    socklen_t length = sizeof(g_address);
    return getsockname(iod, (struct sockaddr*)&g_address, &length);
}

static int
__CallGetOption(int iod)
{
    socklen_t length = sizeof(g_buffer);
    return getsockopt(iod, SOL_SOCKET, SO_TYPE, g_buffer, &length);
}

static int
__CallSetOption(int iod)
{
    return setsockopt(iod, SOL_SOCKET, SO_TYPE, g_buffer, sizeof(int));
}

static int
__CallIpSend(int iod)
{
    IPCAddress_t target = { 0 };
    return ipsend(iod, &target, g_buffer, sizeof(g_buffer), NULL);
}

static int
__CallIpRecv(int iod)
{
    IPCMessageContext_t context;
    int                 count = iprecv(iod, g_buffer, sizeof(g_buffer), 0, NULL, &context);
    return count > 0 ? 0 : count;
}

static int
__CallIOSetWait(int iod)
{
    struct ioset_event events[2];
    return ioset_wait(iod, events, 2, NULL);
}

// Adds the other descriptor to the set under test.
static int
__CallControlSet(int iod)
{
    struct ioset_event event = { .events = IOSETIN };
    g_checkSet = 1;
    return ioset_ctrl(iod, IOSET_ADD, g_otherIod, &event);
}

// Adds the descriptor under test to the other set.
static int
__CallControlMember(int iod)
{
    struct ioset_event event = { .events = IOSETIN };
    g_checkSet = 0;
    return ioset_ctrl(g_otherIod, IOSET_ADD, iod, &event);
}

struct __Call {
    const char*  Name;
    unsigned int Signature;
    int        (*Call)(int iod);
};

// The first ten need only the ID of their OS handle, the others use its memory.
static const struct __Call g_calls[] = {
    { "accept",            NET_SIGNATURE,   __CallAccept },
    { "bind",              NET_SIGNATURE,   __CallBind },
    { "connect",           NET_SIGNATURE,   __CallConnect },
    { "getpeername",       NET_SIGNATURE,   __CallPeerName },
    { "getsockname",       NET_SIGNATURE,   __CallSockName },
    { "getsockopt",        NET_SIGNATURE,   __CallGetOption },
    { "setsockopt",        NET_SIGNATURE,   __CallSetOption },
    { "shutdown",          NET_SIGNATURE,   __CallShutdown },
    { "ipsend",            IPC_SIGNATURE,   __CallIpSend },
    { "ioset_wait",        IOSET_SIGNATURE, __CallIOSetWait },
    { "listen",            NET_SIGNATURE,   __CallListen },
    { "sendmsg",           NET_SIGNATURE,   __CallSend },
    { "recvmsg",           NET_SIGNATURE,   __CallRecv },
    { "iprecv",            IPC_SIGNATURE,   __CallIpRecv },
    { "ioset_ctrl set",    IOSET_SIGNATURE, __CallControlSet },
    { "ioset_ctrl member", NET_SIGNATURE,   __CallControlMember }
};
#define CALL_COUNT (sizeof(g_calls) / sizeof(g_calls[0]))

// Opens a descriptor of the given kind with its real creator.
static int
__Open(unsigned int signature)
{
    int iod;

    switch (signature) {
        case IPC_SIGNATURE: iod = ipcontext(0x1000, NULL); break;
        case IOSET_SIGNATURE: iod = ioset(0); break;
        default: iod = socket(AF_LOCAL, SOCK_STREAM, 0); break;
    }
    CHECK(iod >= 0);
    return iod;
}

// Runs one call with the given result of the wait. The descriptor is closed in
// the middle of the wait, or right after the call.
static void
__CheckCall(const struct __Call* call, oserr_t status, int duringWait)
{
    int iod = __Open(call->Signature);
    int releases;
    int waits = atomic_load(&g_waits);

    g_otherIod = __Open(IOSET_SIGNATURE);
    releases = atomic_load(&g_osReleases);
    g_osStatus = status;
    g_closeIod = duringWait ? iod : -1;
    g_errno = 0;
    if (status == OS_EOK) {
        CHECK(call->Call(iod) == 0);
    } else {
        CHECK(call->Call(iod) == -1 && g_errno == EBUSY);
    }
    CHECK(atomic_load(&g_waits) == waits + 1);

    if (duringWait) {
        // accept also opened and closed the new socket.
        CHECK(stdio_handle_get(iod) == NULL);
        CHECK(atomic_load(&g_osReleases) == releases + 1 + (call->Call == __CallAccept && status == OS_EOK));
    } else {
        __CloseAndCheck(iod);
    }
    __CloseAndCheck(g_otherIod);
}

// Runs a call that must fail before it waits, and closes the descriptor.
static void
__CheckRefused(int iod, int result, int expectedErrno, int waits)
{
    CHECK(result == -1 && g_errno == expectedErrno);
    CHECK(atomic_load(&g_waits) == waits);
    __CloseAndCheck(iod);
}

#define REFUSED(signature, call, expectedErrno) do {                    \
        int iod = __Open(signature);                                    \
        int waits = atomic_load(&g_waits);                              \
        int result;                                                     \
        g_errno = 0;                                                    \
        result = (int)(call);                                           \
        __CheckRefused(iod, result, expectedErrno, waits);              \
    } while (0)

// Every way a call can refuse its arguments.
static void
__TestRefusedCalls(void)
{
    IPCMessageContext_t context;
    struct ioset_event  event = { .events = IOSETIN };
    size_t              i;
    int                 iod;

    // The descriptor is of another kind. Any descriptor can be a member of a
    // set, so the last call has no such case.
    for (i = 0; i < CALL_COUNT - 1; i++) {
        const struct __Call* call = &g_calls[i];
        unsigned int         other = call->Signature == NET_SIGNATURE ? IPC_SIGNATURE : NET_SIGNATURE;

        g_otherIod = __Open(NET_SIGNATURE);
        REFUSED(other, call->Call(iod), call->Signature == IOSET_SIGNATURE ? EBADF : ENOTSOCK);
        __CloseAndCheck(g_otherIod);
    }

    REFUSED(NET_SIGNATURE, getpeername(iod, NULL, NULL), EINVAL);
    REFUSED(NET_SIGNATURE, getsockname(iod, NULL, NULL), EINVAL);
    REFUSED(NET_SIGNATURE, shutdown(iod, SHUT_RDWR + 1), EINVAL);
    REFUSED(NET_SIGNATURE, recvmsg(iod, NULL, 0), EINVAL);
    REFUSED(NET_SIGNATURE, sendmsg(iod, NULL, 0), EINVAL);
    REFUSED(IPC_SIGNATURE, iprecv(iod, NULL, 0, 0, NULL, &context), EINVAL);

    REFUSED(IOSET_SIGNATURE, ioset_ctrl(iod, IOSET_ADD, iod, NULL), EINVAL);
    REFUSED(IOSET_SIGNATURE, ioset_ctrl(iod, IOSET_MOD, iod, &event), ENOENT);
    REFUSED(IOSET_SIGNATURE, ioset_ctrl(iod, IOSET_DEL, iod, NULL), ENOENT);
    REFUSED(IOSET_SIGNATURE, ioset_ctrl(iod, 99, iod, &event), EINVAL);

    // One of the two descriptors is not open. The other gets its use back.
    REFUSED(IOSET_SIGNATURE, ioset_ctrl(iod, IOSET_ADD, 500, &event), EBADF);
    REFUSED(IOSET_SIGNATURE, ioset_ctrl(500, IOSET_ADD, iod, &event), EBADF);

    // A message without bytes is an error after the wait.
    g_emptyMessage = 1;
    g_osStatus = OS_EOK;
    iod = __Open(IPC_SIGNATURE);
    g_errno = 0;
    CHECK(__CallIpRecv(iod) == -1 && g_errno == ENODATA);
    __CloseAndCheck(iod);
    g_emptyMessage = 0;

    // netd refuses an accept on a socket that cannot listen, such as a datagram
    // socket, with OS_ENOTSUPPORTED (see socket_manager_test.c).
    g_osStatus = OS_ENOTSUPPORTED;
    iod = __Open(NET_SIGNATURE);
    g_errno = 0;
    CHECK(accept(iod, NULL, NULL) == -1 && g_errno == ENOTSUP);
    __CloseAndCheck(iod);
}

// Every operation of a set, with its entries, and a wait that polls an entry.
static void
__TestSetOperations(void)
{
    struct ioset_event event = { .events = IOSETIN | IOSETLVT };
    int                set = __Open(IOSET_SIGNATURE);
    int                member = __Open(NET_SIGNATURE);

    g_osStatus = OS_EOK;
    CHECK(ioset_ctrl(set, IOSET_ADD, member, &event) == 0);
    CHECK(ioset_ctrl(set, IOSET_MOD, member, &event) == 0);
    CHECK(__CallIOSetWait(set) == 1);
    CHECK(ioset_ctrl(set, IOSET_DEL, member, NULL) == 0);
    __CloseAndCheck(member);
    __CloseAndCheck(set);
}

static void
__CloseFirstOfPair(void)
{
    CHECK(close(g_pairIods[0]) == 0);
}

static void
__CloseSecondOfPair(void)
{
    CHECK(close(g_pairIods[1]) == 0);
}

// The second socket is about to be added to the table. The lock releases that
// follow are the one of that add, and those of the two lookups of socketpair.
static void
__CloseFirstBeforeLookup(void)
{
    g_hookLock = &g_stdioObjectsLock;
    g_hookSkips = 0;
    g_hook = __CloseFirstOfPair;
}

static void
__CloseSecondAfterFirstLookup(void)
{
    g_hookLock = &g_stdioObjectsLock;
    g_hookSkips = 1;
    g_hook = __CloseSecondOfPair;
}

// Runs socketpair and checks that every OS handle it opened is released, by the
// pair itself on failure and by close otherwise.
static void
__CheckPair(int expected, int expectedErrno)
{
    int iods[2];
    int releases = atomic_load(&g_osReleases);

    g_pairIods = iods;
    g_opens = 0;
    g_errno = 0;
    CHECK(socketpair(AF_LOCAL, SOCK_STREAM, 0, iods) == expected);
    CHECK(g_hook == NULL);
    if (expected == 0) {
        if (!g_closePairDuringWait) {
            __CloseAndCheck(iods[0]);
            __CloseAndCheck(iods[1]);
        }
    } else {
        CHECK(g_errno == expectedErrno);
    }
    CHECK(atomic_load(&g_osReleases) == releases + (g_failSocketOpen == 2 ? 1 : 2));
}

static void
__TestSocketPair(void)
{
    g_osStatus = OS_EOK;
    __CheckPair(0, 0);
    g_closePairDuringWait = 1;
    __CheckPair(0, 0);
    g_closePairDuringWait = 0;

    g_osStatus = OS_EBUSY;
    __CheckPair(-1, EBUSY);
    g_failSocketOpen = 2;
    __CheckPair(-1, EBUSY);
    g_failSocketOpen = 0;

    // Another thread closes one of the sockets before the pair is made.
    // socketpair logs that it could not close that one again.
    CHECK(g_errorLines == 0);
    g_osStatus = OS_EOK;
    g_onSecondOpen = __CloseFirstBeforeLookup;
    __CheckPair(-1, EBADF);
    g_onSecondOpen = __CloseSecondAfterFirstLookup;
    __CheckPair(-1, EBADF);
    g_onSecondOpen = NULL;
    CHECK(g_errorLines == 2);
    g_errorLines = 0;
}

// Several threads run a call on one descriptor while its owner closes it. Each
// call either works or fails because the descriptor is gone.
static const struct __Call* g_threadCall;
static int                  g_threadIod;
static _Atomic(int)         g_round;
static _Atomic(int)         g_finished;

static void*
__CallThread(void* argument)
{
    int round;

    (void)argument;
    for (round = 1; round <= CALL_ROUNDS; round++) {
        while (atomic_load(&g_round) < round) {
            sched_yield();
        }
        if (g_threadCall->Call(g_threadIod) != 0) {
            CHECK(g_errno == EBADF);
        }
        atomic_fetch_add(&g_finished, 1);
    }
    return NULL;
}

static void
__TestCallThreads(const struct __Call* call)
{
    unsigned long threads[CALL_THREADS];
    int           releases;
    int           round;
    int           i;

    g_threadCall = call;
    g_osStatus = OS_EOK;
    atomic_store(&g_round, 0);
    for (i = 0; i < CALL_THREADS; i++) {
        CHECK(pthread_create(&threads[i], NULL, __CallThread, NULL) == 0);
    }
    for (round = 1; round <= CALL_ROUNDS; round++) {
        g_threadIod = __Open(call->Signature);
        releases = atomic_load(&g_osReleases);
        atomic_store(&g_finished, 0);
        atomic_store(&g_round, round);
        CHECK(close(g_threadIod) == 0);
        while (atomic_load(&g_finished) < CALL_THREADS) {
            sched_yield();
        }
        CHECK(atomic_load(&g_osReleases) == releases + 1);
    }
    for (i = 0; i < CALL_THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
}

static const struct __Call*
__FindCall(const char* name)
{
    size_t i;

    for (i = 0; i < CALL_COUNT; i++) {
        if (strcmp(g_calls[i].Name, name) == 0) {
            return &g_calls[i];
        }
    }
    __Fail(__LINE__, "unknown call");
}

static void
__TestThreads(void)
{
    __TestCallThreads(__FindCall("getsockname"));
    __TestCallThreads(__FindCall("sendmsg"));
    __TestCallThreads(__FindCall("recvmsg"));
    __TestCallThreads(__FindCall("ioset_wait"));
}

// An argument leaves out the tests with real threads. A mutant runs that way, so
// it fails in every run or never.
int
main(int argc, char** argv)
{
    size_t i;

    (void)argv;
    CHECK(hashtable_construct(&g_stdioObjects, 0, sizeof(struct stdio_object_entry), stdio_hash, stdio_cmp) == 0);
    stdio_bitmap_initialize();

    for (i = 0; i < CALL_COUNT; i++) {
        __CheckCall(&g_calls[i], OS_EOK, 0);
        __CheckCall(&g_calls[i], OS_EBUSY, 0);
        __CheckCall(&g_calls[i], OS_EOK, 1);
        __CheckCall(&g_calls[i], OS_EBUSY, 1);
    }
    __TestRefusedCalls();
    __TestSetOperations();
    __TestSocketPair();
    if (argc > 1) {
        return 0;
    }
    __TestThreads();

    CHECK(g_stdioObjects.element_count == 0 && g_errorLines == 0);
    hashtable_destroy(&g_stdioObjects);
    free(g_stdioHandles);
    dprintf(1, "descriptor waits: %i calls closed after and during their wait, refused calls, pairs and threads passed\n",
            (int)CALL_COUNT);
    return 0;
}
