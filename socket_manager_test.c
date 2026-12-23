/**
 * Copyright, Philip Meulengracht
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
 *
 * Host test of the socket manager of netd (services/netd/sockets/manager.c)
 * with socket.c, every domain and the fake Internet socket layer of
 * testing/net/inet_layer_fake.c. The socket monitor is not started. The test
 * hands I/O set events to the manager the way the monitor does, with the
 * execution lock taken by the code under test.
 *
 * It checks the I/O set subscription of each domain, the order of the socket
 * set and the open in the stack, the events of Internet sockets, a destroy
 * that waits until the stack releases the socket, the bind replies of both
 * domains, and that sockets of two domains are not paired.
 * testing/socket_manager_test.py builds and runs it.
 */

#ifndef SOCKET_MANAGER_SOURCE
#define SOCKET_MANAGER_SOURCE "../services/netd/sockets/manager.c"
#endif
#include SOCKET_MANAGER_SOURCE
#include "net/inet_layer_fake.h"
#include <ds/ds.h>
#include <inet/internet.h>
#include <internal/_socket.h>
#include <stdio.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        printf("line %d: %s\n", __LINE__, #condition); \
        abort(); \
    } \
} while (0)

#define MAX_SUBSCRIPTIONS 16
#define MAX_POSTS         16
#define MAX_REPLIES       16

// One handle in the socket set, as the kernel keeps it.
typedef struct TestSubscription {
    uuid_t       Handle;
    unsigned int Events;
    bool         Active;
} TestSubscription_t;

typedef struct TestPost {
    uuid_t       Handle;
    unsigned int Events;
} TestPost_t;

enum TestReplyKind {
    TEST_REPLY_BIND,
    TEST_REPLY_CONNECT,
    TEST_REPLY_ACCEPT
};

typedef struct TestReply {
    enum TestReplyKind Kind;
    oserr_t            Status;
} TestReply_t;

static NetInet_t                      g_layer;
static TestSubscription_t             g_subscriptions[MAX_SUBSCRIPTIONS];
static unsigned int                   g_subscriptionCount;
static oserr_t                        g_addStatus = OS_EOK;
static TestPost_t                     g_posts[MAX_POSTS];
static unsigned int                   g_postCount;
static TestReply_t                    g_replies[MAX_REPLIES];
static unsigned int                   g_replyCount;
static unsigned int                   g_liveBuffers;
static uuid_t                         g_nextHandle = 100;
static int                            g_errno;
static struct gracht_security_context g_caller = { .source = GRACHT_SECURITY_KERNEL, .principal = 1 };

/**
 * The C library, libds and logging.
 */

int*
__errno(void)
{
    return &g_errno;
}

void*
dsalloc(
    _In_ size_t size)
{
    return malloc(size);
}

void
dsfree(
    _In_ void* memory)
{
    free(memory);
}

void
spinlock_init(
    _In_ spinlock_t* lock)
{
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
}

oserr_t
dswait(
    _In_ OSFutexParameters_t* parameters,
    _In_ OSAsyncContext_t*    context)
{
    abort();
}

void
dswake(
    _In_ OSFutexParameters_t* parameters)
{
}

void
usched_mtx_init(
    _In_ struct usched_mtx* mutex,
    _In_ int                type)
{
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
}

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
}

/**
 * Handles, shared memory and grants.
 */

size_t
MemoryPageSize(void)
{
    return 4096;
}

oserr_t
OSHandleCreate(
    _In_  OSHandle_t* registration,
    _In_  uint32_t    accessMask,
    _Out_ OSHandle_t* resourceOut)
{
    *resourceOut = (OSHandle_t) { .ID = g_nextHandle++, .Type = OSHANDLE_NULL };
    return OS_EOK;
}

oserr_t
OSHandleValidate(
    _In_  OSHandle_t* registration,
    _In_  uint64_t    callerGroupID,
    _In_  uuid_t      referenceID,
    _In_  uint32_t    requiredAccess,
    _Out_ uuid_t*     resourceIDOut)
{
    *resourceIDOut = referenceID;
    return OS_EOK;
}

oserr_t
OSHandleRelease(
    _In_ OSHandle_t* handle)
{
    return OS_EOK;
}

void
OSHandleDestroy(
    _InOut_ OSHandle_t* handle)
{
    if (handle->Type == OSHANDLE_SHM) {
        CHECK(g_liveBuffers > 0);
        g_liveBuffers--;
        free(handle->Payload);
    }
    memset(handle, 0, sizeof(*handle));
}

oserr_t
SHMCreate(
    _In_  SHM_t*      configuration,
    _Out_ OSHandle_t* handle)
{
    void* buffer = calloc(1, configuration->Size);

    CHECK(buffer != NULL);
    g_liveBuffers++;
    *handle = (OSHandle_t) { .ID = g_nextHandle++, .Type = OSHANDLE_SHM, .Payload = buffer };
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    return handle->Payload;
}

oserr_t
OSGrantTokenCreate(
    _In_  uuid_t                     id,
    _In_  const GrantTokenOptions_t* options,
    _Out_ GrantToken_t*              token)
{
    *token = (GrantToken_t) { .Version = GRANT_TOKEN_VERSION,
        .ControlHandleID = id, .ExportGlobalHandleID = id, .Options = *options };
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(
    _In_ uuid_t control)
{
    return OS_EOK;
}

/**
 * The socket set and the events posted on handles.
 */

static TestSubscription_t*
__FindSubscription(
    _In_ uuid_t handle)
{
    unsigned int i;

    for (i = 0; i < g_subscriptionCount; i++) {
        if (g_subscriptions[i].Active && g_subscriptions[i].Handle == handle) {
            return &g_subscriptions[i];
        }
    }
    return NULL;
}

oserr_t
OSNotificationQueueCtrl(
    _In_ OSHandle_t*         set,
    _In_ int                 op,
    _In_ OSHandle_t*         handle,
    _In_ struct ioset_event* event)
{
    TestSubscription_t* subscription = __FindSubscription(handle->ID);

    if (op == IOSET_ADD) {
        if (g_addStatus != OS_EOK) {
            return g_addStatus;
        }
        CHECK(subscription == NULL && g_subscriptionCount < MAX_SUBSCRIPTIONS);
        CHECK(event->data.handle == handle->ID);
        g_subscriptions[g_subscriptionCount++] = (TestSubscription_t) {
            .Handle = handle->ID, .Events = event->events, .Active = true };
        return OS_EOK;
    }
    CHECK(op == IOSET_DEL);
    if (subscription == NULL) {
        return OS_ENOENT;
    }
    subscription->Active = false;
    return OS_EOK;
}

oserr_t
OSNotificationQueuePost(
    _In_ OSHandle_t*  handle,
    _In_ unsigned int flags)
{
    CHECK(g_postCount < MAX_POSTS);
    g_posts[g_postCount++] = (TestPost_t) { .Handle = handle->ID, .Events = flags };
    return OS_EOK;
}

/**
 * Gracht.
 */

const struct gracht_security_context*
gracht_server_get_security_context(
    _In_ const struct gracht_message* request)
{
    return &g_caller;
}

void
gracht_server_defer_message(
    _In_ struct gracht_message* message,
    _In_ struct gracht_message* deferred)
{
    memcpy(deferred, message, GRACHT_MESSAGE_DEFERRABLE_SIZE(message));
}

static int
__Reply(
    _In_ enum TestReplyKind kind,
    _In_ oserr_t            status)
{
    CHECK(g_replyCount < MAX_REPLIES);
    g_replies[g_replyCount++] = (TestReply_t) { .Kind = kind, .Status = status };
    return 0;
}

int
sys_socket_bind_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result)
{
    return __Reply(TEST_REPLY_BIND, result);
}

int
sys_socket_connect_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                result)
{
    return __Reply(TEST_REPLY_CONNECT, result);
}

// No test accepts a connection, so only a refused accept is answered.
int
sys_socket_accept_response(
    _In_ struct gracht_message*  message,
    _In_ oserr_t                 result,
    _In_ uint8_t*                address,
    _In_ uint32_t                addressCount,
    _In_ struct sys_grant_token* reference,
    _In_ struct sys_socket_info* info)
{
    CHECK(result != OS_EOK && addressCount == 0);
    return __Reply(TEST_REPLY_ACCEPT, result);
}

/**
 * Helpers.
 */

static struct gracht_message g_message = { .size = 0 };

static void
__ClearRecords(void)
{
    g_postCount = 0;
    g_replyCount = 0;
}

static oserr_t
__Create(
    _In_  int     domain,
    _In_  int     type,
    _Out_ uuid_t* handleOut)
{
    struct sys_shm_transfer receive;
    struct sys_shm_transfer send;

    return NetworkManagerSocketCreate(domain, type, 0, handleOut, &receive, &send);
}

// Hands events of a handle to the manager, as the socket monitor does.
static void
__Deliver(
    _In_ uuid_t       handle,
    _In_ unsigned int events)
{
    struct ioset_event event = { .events = events, .data.handle = handle };

    CHECK(mtx_lock(&g_socketExecution) == thrd_success);
    HandleSocketEventLocked(&event);
    mtx_unlock(&g_socketExecution);
}

// Hands the last post of the test to the manager, if the handle subscribed
// to its events.
static void
__DeliverLastPost(
    _In_ uuid_t       handle,
    _In_ unsigned int events)
{
    TestSubscription_t* subscription = __FindSubscription(handle);

    CHECK(g_postCount > 0);
    CHECK(g_posts[g_postCount - 1].Handle == handle && g_posts[g_postCount - 1].Events == events);
    CHECK(subscription != NULL && (subscription->Events & events) == events);
    __Deliver(handle, events);
}

static struct sockaddr_in
__InetAddress(
    _In_ uint8_t  last,
    _In_ uint16_t port)
{
    struct sockaddr_in address = { .sin_len = sizeof(address), .sin_family = AF_INET };

    address.sin_port = (uint16_t)((port >> 8) | (port << 8));
    address.sin_addr.s_addr = (uint32_t)(10 | (last << 24));
    return address;
}

/**
 * Tests.
 */

// A local socket subscribes to credit and is given its address. Without the
// layer an Internet socket is refused and leaves nothing behind.
static void
TestCreate(
    _Out_ uuid_t* localOut)
{
    struct sockaddr_lc  address = { 0 };
    TestSubscription_t* subscription;
    unsigned int        buffers = g_liveBuffers;
    uuid_t              handle;

    CHECK(__Create(AF_LOCAL, SOCK_DGRAM, localOut) == OS_EOK);
    subscription = __FindSubscription(*localOut);
    CHECK(subscription != NULL && subscription->Events == (IOSETOUT | IOSETCREDIT));
    CHECK(NetworkManagerSocketGetAddress(*localOut, SYS_ADDRESS_TYPE_THIS, (struct sockaddr*)&address) == OS_EOK);
    CHECK(strncmp(address.slc_addr, "/lc/", 4) == 0);

    CHECK(__Create(AF_INET, SOCK_DGRAM, &handle) == OS_ENOTSUPPORTED);
    CHECK(__Create(AF_INET6, SOCK_DGRAM, &handle) == OS_EAFNOSUPPORT);
    CHECK(__Create(AF_UNSPEC, SOCK_DGRAM, &handle) == OS_ENOTSUPPORTED);
    CHECK(__Create(AF_BLUETOOTH, SOCK_DGRAM, &handle) == OS_ENOTSUPPORTED);
    CHECK(g_liveBuffers == buffers + 2);

    FakeInetReset(&g_layer);
    CHECK(NetworkManagerSetInet(&g_layer) == OS_EOK);
    CHECK(NetworkManagerSetInet(&g_layer) == OS_EEXISTS);
}

// An Internet socket subscribes to the result and release events of the
// stack, and is opened in the stack with its handle as key. If the handle
// cannot join the set, nothing is opened in the stack. A refused socket is
// removed from the set and the tree again.
static void
TestCreateInternet(
    _Out_ uuid_t* handleOut)
{
    TestSubscription_t* subscription;
    unsigned int        buffers = g_liveBuffers;
    uuid_t              handle;
    int                 i;

    g_addStatus = OS_EOOM;
    CHECK(__Create(AF_INET, SOCK_DGRAM, &handle) == OS_EOOM);
    g_addStatus = OS_EOK;
    for (i = 0; i < FAKE_INET_SOCKETS; i++) {
        CHECK(g_layer.Sockets[i].State == FAKE_INET_FREE);
    }
    CHECK(g_liveBuffers == buffers);

    handle = g_nextHandle;
    CHECK(__Create(AF_INET, SOCK_STREAM, &handle) == OS_ENOTSUPPORTED);
    CHECK(NetworkManagerSocketGetUnsafe(handle) == NULL && __FindSubscription(handle) == NULL);
    CHECK(g_liveBuffers == buffers);

    CHECK(__Create(AF_INET, SOCK_DGRAM, handleOut) == OS_EOK);
    subscription = __FindSubscription(*handleOut);
    CHECK(subscription != NULL && subscription->Events == (IOSETOUT | IOSETCTL | IOSETSYN));
    CHECK(FakeInetFind(&g_layer, *handleOut) != NULL);
}

// The bind of a local socket is answered once by its domain, a failed one
// once by the handler. The bind of an Internet socket is answered once, when
// the monitor handles the result of the stack.
static void
TestBind(
    _In_ uuid_t local,
    _In_ uuid_t internet)
{
    struct sockaddr_lc address = { .slc_len = sizeof(address), .slc_family = AF_LOCAL, .slc_addr = "/test/bind" };
    struct sockaddr_in inetAddress = __InetAddress(15, 5000);
    FakeInetSocket_t*  fake = FakeInetFind(&g_layer, internet);

    __ClearRecords();
    sys_socket_bind_invocation(&g_message, local, (uint8_t*)&address, sizeof(address));
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_BIND && g_replies[0].Status == OS_EOK);
    CHECK(NetworkManagerSocketGetUnsafe(local)->Configuration.Bound == 1);
    sys_socket_bind_invocation(&g_message, local, (uint8_t*)&address, sizeof(address) - 1);
    CHECK(g_replyCount == 2 && g_replies[1].Status == OS_EINVALPARAMS);

    __ClearRecords();
    sys_socket_bind_invocation(&g_message, internet, (uint8_t*)&inetAddress, sizeof(inetAddress));
    CHECK(g_replyCount == 0 && fake->Waiting);
    FakeInetFinish(&g_layer, fake, OS_EOK);
    __DeliverLastPost(internet, IOSETCTL);
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_BIND && g_replies[0].Status == OS_EOK);
    CHECK(NetworkManagerSocketGetUnsafe(internet)->Configuration.Bound == 1);
}

// A connect is answered when the stack has run it, and publishes the peer
// first. Sends of an Internet socket go to the stack, not the send queue.
// Addresses and SO_ERROR come from the stack.
static void
TestConnectSendAndOptions(
    _In_ uuid_t local,
    _In_ uuid_t internet)
{
    struct sockaddr_in        address = __InetAddress(2, 9000);
    struct sockaddr_in        secondAddress = __InetAddress(3, 9001);
    struct sockaddr_storage   name = { 0 };
    FakeInetSocket_t*         fake = FakeInetFind(&g_layer, internet);
    Socket_t*                 socket = NetworkManagerSocketGetUnsafe(internet);
    struct OSSocketSendState* state = SHMBuffer(&socket->Send.SHM);
    char                      option[32] = { 0 };
    socklen_t                 length = 0;
    int                       value;

    __ClearRecords();
    sys_socket_connect_invocation(&g_message, internet, (uint8_t*)&address, sizeof(address));
    CHECK(g_replyCount == 0 && atomic_load(&state->Peer) == UUID_INVALID);
    CHECK(socket->Configuration.Connecting == 1 && fake->Waiting);

    // A second connect while the first is in progress must fail with
    // OS_EINPROGRESS and leave Connecting set so bind and listen still fail.
    CHECK(NetworkManagerSocketConnect(&g_message, internet, (const struct sockaddr*)&secondAddress) == OS_EINPROGRESS);
    CHECK(socket->Configuration.Connecting == 1 && fake->Waiting);
    CHECK(memcmp(&fake->LastAddress, &address, sizeof(address)) == 0);
    CHECK(NetworkManagerSocketBind(&g_message, internet, (const struct sockaddr*)&secondAddress) == OS_EINVALPARAMS);
    CHECK(NetworkManagerSocketListen(internet, 4) == OS_EINPROGRESS);

    FakeInetFinish(&g_layer, fake, OS_EOK);
    __DeliverLastPost(internet, IOSETCTL);
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_CONNECT && g_replies[0].Status == OS_EOK);
    CHECK(atomic_load(&state->Peer) == internet);
    CHECK(socket->Configuration.Connected == 1 && socket->Configuration.Connecting == 0);

    // Re-connecting a SOCK_DGRAM socket after completion succeeds.
    __ClearRecords();
    sys_socket_connect_invocation(&g_message, internet, (uint8_t*)&secondAddress, sizeof(secondAddress));
    CHECK(g_replyCount == 0 && socket->Configuration.Connecting == 1 && fake->Waiting);
    CHECK(memcmp(&fake->LastAddress, &secondAddress, sizeof(secondAddress)) == 0);
    FakeInetFinish(&g_layer, fake, OS_EOK);
    __DeliverLastPost(internet, IOSETCTL);
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_CONNECT && g_replies[0].Status == OS_EOK);
    CHECK(atomic_load(&state->Peer) == internet);
    CHECK(socket->Configuration.Connected == 1 && socket->Configuration.Connecting == 0);

    // A connected socket is bound already, so a bind is refused with EINVAL
    // by the handler and never reaches the stack.
    __ClearRecords();
    sys_socket_bind_invocation(&g_message, internet, (uint8_t*)&address, sizeof(address));
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_BIND && g_replies[0].Status == OS_EINVALPARAMS);
    CHECK(!fake->Waiting);

    __Deliver(internet, IOSETOUT);
    CHECK(fake->SendReadyCalls == 1 && g_runnable.Head == NULL);
    __Deliver(local, IOSETOUT);
    CHECK(g_runnable.Head == NetworkManagerSocketGetUnsafe(local));
    RemoveSocketWork(g_runnable.Head);

    fake->Local = *(struct sockaddr*)&address;
    CHECK(NetworkManagerSocketGetAddress(internet, SYS_ADDRESS_TYPE_THIS, (struct sockaddr*)&name) == OS_EOK);
    CHECK(memcmp(&name, &address, sizeof(address)) == 0);
    fake->LastError = OS_ENETUNREACH;
    CHECK(NetworkManagerSocketGetOption(internet, SOL_SOCKET, SO_ERROR, option, &length) == OS_EOK);
    memcpy(&value, option, sizeof(value));
    CHECK(length == sizeof(int) && value == ENETUNREACH);
    CHECK(NetworkManagerSocketGetOption(local, SOL_SOCKET, SO_ERROR, option, &length) == OS_ENOTSUPPORTED);

    // Setting an option goes to the domain of the socket. The local domain
    // has none, and the Internet domain takes SO_BROADCAST to the stack.
    value = 1;
    CHECK(NetworkManagerSocketSetOption(local, SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)) == OS_ENOTSUPPORTED);
    CHECK(NetworkManagerSocketSetOption(internet, SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)) == OS_EOK);
    CHECK(fake->Broadcast == NET_INET_BROADCAST_ALLOWED && fake->BroadcastCalls == 1);
    CHECK(NetworkManagerSocketGetOption(internet, SOL_SOCKET, SO_BROADCAST, option, &length) == OS_EOK);
    memcpy(&value, option, sizeof(value));
    CHECK(length == sizeof(int) && value == 1);
}

// The domain of the first socket pairs both, so they must be of one domain.
static void
TestPair(
    _In_ uuid_t local,
    _In_ uuid_t internet)
{
    CHECK(NetworkManagerSocketPair(local, internet) == OS_EINVALPARAMS);
    CHECK(NetworkManagerSocketPair(internet, local) == OS_EINVALPARAMS);
    CHECK(NetworkManagerSocketGetUnsafe(local)->Configuration.Connected == 0);
}

// A socket accepts only after a listen, and OSSocketListen refuses a datagram
// socket. OSSocketAccept does not check the type itself, so netd has to refuse
// the accept, with the error that OSSocketAccept gave before.
static void
TestAcceptWithoutListen(
    _In_ uuid_t local,
    _In_ uuid_t internet)
{
    __ClearRecords();
    sys_socket_accept_invocation(&g_message, local);
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_ACCEPT && g_replies[0].Status == OS_ENOTSUPPORTED);
    sys_socket_accept_invocation(&g_message, internet);
    CHECK(g_replyCount == 2 && g_replies[1].Kind == TEST_REPLY_ACCEPT && g_replies[1].Status == OS_ENOTSUPPORTED);
}

// The final cleanup of an Internet socket closes it in the stack, and keeps
// the socket, its subscription and its pipes until the stack releases it.
// A local socket goes at once.
static void
TestDestroy(
    _In_ uuid_t local,
    _In_ uuid_t internet)
{
    FakeInetSocket_t* fake = FakeInetFind(&g_layer, internet);
    unsigned int      buffers = g_liveBuffers;

    __ClearRecords();
    CHECK(NetworkManagerSocketShutdown(internet, SYS_CLOSE_OPTIONS_DESTROY) == OS_EOK);
    CHECK(fake->State == FAKE_INET_CLOSED);
    CHECK(NetworkManagerSocketGetUnsafe(internet) != NULL && __FindSubscription(internet) != NULL);
    CHECK(g_liveBuffers == buffers);

    // Events of the closing socket change nothing.
    __Deliver(internet, IOSETOUT | IOSETCTL);
    CHECK(fake->SendReadyCalls == 1 && g_replyCount == 0);

    FakeInetRelease(&g_layer, fake);
    __DeliverLastPost(internet, IOSETSYN);
    CHECK(NetworkManagerSocketGetUnsafe(internet) == NULL && __FindSubscription(internet) == NULL);
    CHECK(g_liveBuffers == buffers - 2);

    CHECK(NetworkManagerSocketShutdown(local, SYS_CLOSE_OPTIONS_DESTROY) == OS_EOK);
    CHECK(NetworkManagerSocketGetUnsafe(local) == NULL && __FindSubscription(local) == NULL);
    CHECK(g_liveBuffers == buffers - 4);
}

int
main(void)
{
    uuid_t local;
    uuid_t internet;

    rb_tree_construct(&g_sockets);
    TestCreate(&local);
    TestCreateInternet(&internet);
    TestBind(local, internet);
    TestConnectSendAndOptions(local, internet);
    TestPair(local, internet);
    TestAcceptWithoutListen(local, internet);
    TestDestroy(local, internet);
    CHECK(g_liveBuffers == 0);
    puts("Socket manager: subscriptions, Internet events, waiting destroys, bind replies and pairs passed");
    return 0;
}
