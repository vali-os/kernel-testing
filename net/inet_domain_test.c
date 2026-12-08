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
 * Host test of the Internet domain of the socket manager
 * (services/netd/sockets/domains/internet.c) on the fake layer of
 * inet_layer_fake.c. It checks what each hook posts, the deferred replies of
 * bind and connect, the peer of a connected socket, the steps of a close
 * until the stack releases the socket, the addresses and SO_ERROR.
 * testing/socket_manager_test.py builds and runs it.
 */

#ifndef INET_DOMAIN_SOURCE
#define INET_DOMAIN_SOURCE "../../services/netd/sockets/domains/internet.c"
#endif
#include INET_DOMAIN_SOURCE
#include "inet_layer_fake.h"
#include <errno.h>
#include <stdio.h>

#define CHECK(condition) do { \
    if (!(condition)) { \
        printf("line %d: %s\n", __LINE__, #condition); \
        abort(); \
    } \
} while (0)

#define MAX_POSTS   16
#define MAX_REPLIES 16

// One reply that the domain sent, and to which kind of request.
enum TestReplyKind {
    TEST_REPLY_BIND,
    TEST_REPLY_CONNECT
};

typedef struct TestReply {
    enum TestReplyKind Kind;
    oserr_t            Status;
} TestReply_t;

typedef struct TestPost {
    uuid_t       Handle;
    unsigned int Events;
} TestPost_t;

static NetInet_t                 g_layer;
static TestPost_t                g_posts[MAX_POSTS];
static unsigned int              g_postCount;
static TestReply_t               g_replies[MAX_REPLIES];
static unsigned int              g_replyCount;
static uuid_t                    g_destroyed[4];
static unsigned int              g_destroyCount;
static struct OSSocketSendState  g_sendStates[4];

void
OSSysLogWrite(
    _In_ enum OSSysLogLevel level,
    _In_ const char*        format,
    ...)
{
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
    _In_ oserr_t                status)
{
    CHECK(message != NULL);
    return __Reply(TEST_REPLY_BIND, status);
}

int
sys_socket_connect_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                status)
{
    CHECK(message != NULL);
    return __Reply(TEST_REPLY_CONNECT, status);
}

// The manager destroys a socket that its domain says is released. The test
// only records the handle, and frees the socket itself.
oserr_t
NetworkManagerSocketShutdown(
    _In_ uuid_t handle,
    _In_ int    options)
{
    CHECK(options == SYS_CLOSE_OPTIONS_DESTROY && g_destroyCount < 4);
    g_destroyed[g_destroyCount++] = handle;
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    return handle->Payload;
}

/**
 * Helpers.
 */

static void
__ClearRecords(void)
{
    g_postCount = 0;
    g_replyCount = 0;
    g_destroyCount = 0;
}

// Makes a socket of the Internet domain with the handle ID id, without
// opening it in the stack.
static void
__MakeSocket(
    _In_ Socket_t* socket,
    _In_ uuid_t    id,
    _In_ int       type,
    _In_ int       protocol)
{
    memset(socket, 0, sizeof(*socket));
    socket->DomainType = AF_INET;
    socket->Type = type;
    socket->Protocol = protocol;
    socket->Handle.ID = id;
    socket->Send.SHM.Payload = &g_sendStates[id % 4];
    socket->Send.Stream = (streambuffer_t*)(uintptr_t)0x1000;
    socket->Send.Capacity = 512;
    socket->Receive.Stream = (streambuffer_t*)(uintptr_t)0x2000;
    socket->Receive.Capacity = 768;
    atomic_init(&g_sendStates[id % 4].Peer, UUID_INVALID);
    CHECK(DomainInternetCreate(AF_INET, &socket->Domain) == OS_EOK);
}

static void
__OpenSocket(
    _In_ Socket_t* socket,
    _In_ uuid_t    id)
{
    __MakeSocket(socket, id, SOCK_DGRAM, 0);
    CHECK(socket->Domain->Ops.AddressAllocate(socket) == OS_EOK);
}

static struct sockaddr
__Address(
    _In_ uint8_t  last,
    _In_ uint16_t port)
{
    struct sockaddr address = { .sa_len = sizeof(struct sockaddr), .sa_family = AF_INET };

    address.sa_data[0] = (char)(port >> 8);
    address.sa_data[1] = (char)(port & 0xFF);
    address.sa_data[2] = 10;
    address.sa_data[5] = (char)last;
    return address;
}

// A request with an empty payload. The domain defers a copy of it.
static struct gracht_message g_message = { .size = 0 };

static void
__CheckOnlyPost(
    _In_ uuid_t       handle,
    _In_ unsigned int events)
{
    CHECK(g_postCount == 1 && g_posts[0].Handle == handle && g_posts[0].Events == events);
}

/**
 * Tests.
 */

// Without the layer no Internet socket exists, and IPv6 is not supported.
// The layer is set once, and the hooks are given to it.
static void
TestLayer(void)
{
    SocketDomain_t* domain;

    CHECK(DomainInternetCreate(AF_INET, &domain) == OS_ENOTSUPPORTED);
    CHECK(DomainInternetSetLayer(NULL) == OS_EINVALPARAMS);
    FakeInetReset(&g_layer);
    CHECK(DomainInternetSetLayer(&g_layer) == OS_EOK);
    CHECK(g_layer.HooksSet && g_layer.Hooks.Notify != NULL && g_layer.Hooks.Released != NULL);
    CHECK(DomainInternetSetLayer(&g_layer) == OS_EEXISTS);
    CHECK(DomainInternetCreate(AF_INET6, &domain) == OS_EAFNOSUPPORT);
}

// The open hands the pipes with the capacities of netd, the handle ID as key
// and client 0 to the stack. Only UDP datagram sockets are opened, and a
// full socket table is reported as ENOBUFS.
static void
TestOpen(void)
{
    FakeInetSocket_t* fake;
    Socket_t          socket;

    __MakeSocket(&socket, 11, SOCK_STREAM, 0);
    CHECK(socket.Domain->Ops.AddressAllocate(&socket) == OS_ENOTSUPPORTED);
    socket.Domain->Ops.Destroy(socket.Domain);
    __MakeSocket(&socket, 11, SOCK_DGRAM, 6);
    CHECK(socket.Domain->Ops.AddressAllocate(&socket) == OS_ENOTSUPPORTED);
    socket.Domain->Ops.Destroy(socket.Domain);

    g_layer.OpenStatus = OS_EBUSY;
    __MakeSocket(&socket, 11, SOCK_DGRAM, 17);
    CHECK(socket.Domain->Ops.AddressAllocate(&socket) == OS_EBUFFER);
    g_layer.OpenStatus = OS_EOK;
    CHECK(FakeInetFind(&g_layer, 11) == NULL);

    // A socket that the stack never opened is freed at once.
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EOK);
    CHECK(socket.Domain->Ops.AddressAllocate(&socket) == OS_EOK);
    fake = FakeInetFind(&g_layer, 11);
    CHECK(fake != NULL && fake->Kind == NET_INET_SOCKET_DATAGRAM && fake->Client == 0);
    CHECK(fake->Send.Stream == socket.Send.Stream && fake->Send.Capacity == 512);
    CHECK(fake->Receive.Stream == socket.Receive.Stream && fake->Receive.Capacity == 768);

    __ClearRecords();
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EINPROGRESS);
    FakeInetRelease(&g_layer, fake);
    CHECK(__InternetEvents(&socket, IOSETSYN) == OS_EOK);
    CHECK(g_destroyCount == 1 && g_destroyed[0] == 11);
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EOK);
    socket.Domain->Ops.Destroy(socket.Domain);
}

// Each hook makes one post on the handle of its socket and nothing else.
static void
TestHooks(void)
{
    FakeInetSocket_t* fake;
    Socket_t          socket;

    __OpenSocket(&socket, 12);
    fake = FakeInetFind(&g_layer, 12);

    __ClearRecords();
    FakeInetReceive(&g_layer, fake);
    __CheckOnlyPost(12, IOSETIN);

    __ClearRecords();
    g_layer.Hooks.Notify(g_layer.Hooks.Context, 12, NET_INET_EVENT_RESULT);
    __CheckOnlyPost(12, IOSETCTL);

    // An event without a waiting request changes nothing.
    __ClearRecords();
    CHECK(__InternetEvents(&socket, IOSETCTL) == OS_EOK);
    CHECK(g_replyCount == 0 && g_postCount == 0);

    __ClearRecords();
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EINPROGRESS);
    FakeInetRelease(&g_layer, fake);
    __CheckOnlyPost(12, IOSETSYN);
    CHECK(g_destroyCount == 0);
    CHECK(__InternetEvents(&socket, IOSETSYN) == OS_EOK);
    CHECK(g_destroyCount == 1);
    socket.Domain->Ops.Destroy(socket.Domain);
}

// A bind is answered when the stack has run it, once, with its status. A
// second request waits for the first. A refusal of the stack comes back at
// once, and the caller answers it.
static void
TestBind(void)
{
    struct sockaddr   address = __Address(15, 5000);
    FakeInetSocket_t* fake;
    Socket_t          socket;

    __OpenSocket(&socket, 13);
    fake = FakeInetFind(&g_layer, 13);

    g_layer.SubmitStatus = OS_EAFNOSUPPORT;
    CHECK(socket.Domain->Ops.Bind(&g_message, &socket, &address) == OS_EAFNOSUPPORT);
    g_layer.SubmitStatus = OS_EOK;

    __ClearRecords();
    CHECK(socket.Domain->Ops.Bind(&g_message, &socket, &address) == OS_EOK);
    CHECK(fake->Waiting && memcmp(&fake->LastAddress, &address, sizeof(address)) == 0);
    CHECK(socket.Domain->Ops.Bind(&g_message, &socket, &address) == OS_EBUSY);
    CHECK(socket.Domain->Ops.Connect(&g_message, &socket, &address) == OS_EBUSY);
    CHECK(g_replyCount == 0);

    FakeInetFinish(&g_layer, fake, OS_EOK);
    __CheckOnlyPost(13, IOSETCTL);
    CHECK(__InternetEvents(&socket, IOSETCTL) == OS_EOK);
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_BIND && g_replies[0].Status == OS_EOK);
    CHECK(socket.Configuration.Bound == 1);

    // The event again finds nothing to answer.
    CHECK(__InternetEvents(&socket, IOSETCTL) == OS_EOK);
    CHECK(g_replyCount == 1);

    // A failed bind keeps the socket unbound.
    socket.Configuration.Bound = 0;
    CHECK(socket.Domain->Ops.Bind(&g_message, &socket, &address) == OS_EOK);
    FakeInetFinish(&g_layer, fake, OS_EADDRINUSE);
    CHECK(__InternetEvents(&socket, IOSETCTL) == OS_EOK);
    CHECK(g_replyCount == 2 && g_replies[1].Status == OS_EADDRINUSE && socket.Configuration.Bound == 0);

    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EINPROGRESS);
    FakeInetRelease(&g_layer, fake);
    CHECK(__InternetEvents(&socket, IOSETSYN) == OS_EOK);
    socket.Domain->Ops.Destroy(socket.Domain);
}

// Only a successful connect publishes a peer, the handle ID of the socket,
// so a client send without an address is accepted. A result with the ID of
// another request is still answered, as a failure.
static void
TestConnect(void)
{
    struct sockaddr   address = __Address(2, 9000);
    FakeInetSocket_t* fake;
    Socket_t          socket;
    uint64_t          requestId;

    __OpenSocket(&socket, 14);
    fake = FakeInetFind(&g_layer, 14);
    __ClearRecords();

    socket.Configuration.Connecting = 1;
    CHECK(socket.Domain->Ops.Connect(&g_message, &socket, &address) == OS_EOK);
    FakeInetFinish(&g_layer, fake, OS_ENETUNREACH);
    CHECK(__InternetEvents(&socket, IOSETCTL) == OS_EOK);
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_CONNECT && g_replies[0].Status == OS_ENETUNREACH);
    CHECK(socket.Configuration.Connecting == 0 && socket.Configuration.Connected == 0);
    CHECK(atomic_load(&g_sendStates[14 % 4].Peer) == UUID_INVALID);

    socket.Configuration.Connecting = 1;
    CHECK(socket.Domain->Ops.Connect(&g_message, &socket, &address) == OS_EOK);
    FakeInetFinish(&g_layer, fake, OS_EOK);
    CHECK(__InternetEvents(&socket, IOSETCTL) == OS_EOK);
    CHECK(g_replyCount == 2 && g_replies[1].Status == OS_EOK);
    CHECK(socket.Configuration.Connecting == 0 && socket.Configuration.Connected == 1);
    CHECK(atomic_load(&g_sendStates[14 % 4].Peer) == 14);

    CHECK(socket.Domain->Ops.Connect(&g_message, &socket, &address) == OS_EOK);
    requestId = fake->RequestId;
    fake->RequestId = requestId + 7;
    FakeInetFinish(&g_layer, fake, OS_EOK);
    CHECK(__InternetEvents(&socket, IOSETCTL) == OS_EOK);
    CHECK(g_replyCount == 3 && g_replies[2].Status == OS_EUNKNOWN);

    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EINPROGRESS);
    FakeInetRelease(&g_layer, fake);
    CHECK(__InternetEvents(&socket, IOSETSYN) == OS_EOK);
    socket.Domain->Ops.Destroy(socket.Domain);
}

// A close answers a waiting request with ECONNABORTED and keeps the socket
// until the stack releases it, whatever events come before that. Only then
// is the manager asked to destroy it.
static void
TestClose(void)
{
    struct sockaddr   address = __Address(2, 9000);
    FakeInetSocket_t* fake;
    Socket_t          socket;

    __OpenSocket(&socket, 15);
    fake = FakeInetFind(&g_layer, 15);
    __ClearRecords();

    CHECK(socket.Domain->Ops.Connect(&g_message, &socket, &address) == OS_EOK);
    FakeInetFinish(&g_layer, fake, OS_EOK);
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EINPROGRESS);
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_CONNECT && g_replies[0].Status == OS_ECONNABORTED);
    CHECK(fake->CloseCalls == 1 && fake->State == FAKE_INET_CLOSED);

    // The result of the stack, a send and a second destroy change nothing.
    CHECK(__InternetEvents(&socket, IOSETCTL | IOSETOUT) == OS_EOK);
    CHECK(g_replyCount == 1 && fake->SendReadyCalls == 0);
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EINPROGRESS);
    CHECK(fake->CloseCalls == 1 && g_destroyCount == 0);

    FakeInetRelease(&g_layer, fake);
    CHECK(__InternetEvents(&socket, IOSETSYN) == OS_EOK);
    CHECK(g_destroyCount == 1 && g_destroyed[0] == 15);
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EOK);
    socket.Domain->Ops.Destroy(socket.Domain);

    // A stack that released the socket already refuses the close. The domain
    // still waits for IOSETSYN.
    __OpenSocket(&socket, 16);
    fake = FakeInetFind(&g_layer, 16);
    __ClearRecords();
    g_layer.CloseStatus = OS_ENOENT;
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EINPROGRESS);
    g_layer.CloseStatus = OS_EOK;
    FakeInetRelease(&g_layer, fake);
    CHECK(__InternetEvents(&socket, IOSETSYN) == OS_EOK);
    CHECK(g_destroyCount == 1 && g_destroyed[0] == 16);
    socket.Domain->Ops.Destroy(socket.Domain);
}

// The stack releases an open socket when it stops, which only tests do. A
// waiting request is answered, the manager is not asked to destroy the
// socket, and its final cleanup frees it at once.
static void
TestReleasedWhileOpen(void)
{
    struct sockaddr   address = __Address(15, 5001);
    FakeInetSocket_t* fake;
    Socket_t          socket;

    __OpenSocket(&socket, 17);
    fake = FakeInetFind(&g_layer, 17);
    __ClearRecords();
    CHECK(socket.Domain->Ops.Bind(&g_message, &socket, &address) == OS_EOK);
    FakeInetRelease(&g_layer, fake);
    CHECK(__InternetEvents(&socket, IOSETSYN | IOSETOUT) == OS_EOK);
    CHECK(g_replyCount == 1 && g_replies[0].Kind == TEST_REPLY_BIND && g_replies[0].Status == OS_ECONNABORTED);
    CHECK(g_destroyCount == 0);
    CHECK(socket.Domain->Ops.Bind(&g_message, &socket, &address) == OS_ENOTCONNECTED);
    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EOK);
    socket.Domain->Ops.Destroy(socket.Domain);
}

// A send event marks the socket once in the stack. Addresses and SO_ERROR
// come from the stack, the error as an errno value.
static void
TestSendAddressesAndErrors(void)
{
    struct sockaddr   address;
    FakeInetSocket_t* fake;
    Socket_t          socket;
    socklen_t         length = 0;
    int               value = -1;

    __OpenSocket(&socket, 18);
    fake = FakeInetFind(&g_layer, 18);

    CHECK(__InternetEvents(&socket, IOSETOUT) == OS_EOK);
    CHECK(fake->SendReadyCalls == 1);

    fake->Local = __Address(15, 40000);
    CHECK(socket.Domain->Ops.GetAddress(&socket, SYS_ADDRESS_TYPE_THIS, &address) == OS_EOK);
    CHECK(memcmp(&address, &fake->Local, sizeof(address)) == 0);
    CHECK(socket.Domain->Ops.GetAddress(&socket, SYS_ADDRESS_TYPE_PEER, &address) == OS_ENOTCONNECTED);
    fake->Peer = __Address(2, 9000);
    fake->HasPeer = 1;
    CHECK(socket.Domain->Ops.GetAddress(&socket, SYS_ADDRESS_TYPE_PEER, &address) == OS_EOK);
    CHECK(memcmp(&address, &fake->Peer, sizeof(address)) == 0);
    CHECK(socket.Domain->Ops.GetAddress(&socket, 7, &address) == OS_EINVALPARAMS);

    fake->LastError = OS_EMSGSIZE;
    CHECK(socket.Domain->Ops.GetOption(&socket, SOL_SOCKET, SO_ERROR, &value, &length) == OS_EOK);
    CHECK(value == EMSGSIZE && length == sizeof(int));
    CHECK(socket.Domain->Ops.GetOption(&socket, SOL_SOCKET, SO_ERROR, &value, &length) == OS_EOK);
    CHECK(value == 0);
    CHECK(socket.Domain->Ops.GetOption(&socket, SOL_SOCKET, SO_TYPE, &value, &length) == OS_ENOTSUPPORTED);
    CHECK(socket.Domain->Ops.GetOption(&socket, 0, SO_ERROR, &value, &length) == OS_ENOTSUPPORTED);

    // SO_BROADCAST: off for a new socket, set by any nonzero int and read
    // back as 1, and cleared by zero. A short value or another option is
    // refused, and the layer is not called for them.
    CHECK(socket.Domain->Ops.SetOption != NULL);
    CHECK(socket.Domain->Ops.GetOption(&socket, SOL_SOCKET, SO_BROADCAST, &value, &length) == OS_EOK);
    CHECK(value == 0 && length == sizeof(int));
    value = 7;
    CHECK(socket.Domain->Ops.SetOption(&socket, SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)) == OS_EOK);
    CHECK(fake->Broadcast == NET_INET_BROADCAST_ALLOWED && fake->BroadcastCalls == 1);
    value = 0;
    CHECK(socket.Domain->Ops.GetOption(&socket, SOL_SOCKET, SO_BROADCAST, &value, &length) == OS_EOK);
    CHECK(value == 1 && length == sizeof(int));
    CHECK(socket.Domain->Ops.SetOption(&socket, SOL_SOCKET, SO_BROADCAST, &value, 2) == OS_EINVALPARAMS);
    CHECK(socket.Domain->Ops.SetOption(&socket, SOL_SOCKET, SO_BROADCAST, NULL, sizeof(value)) == OS_EINVALPARAMS);
    CHECK(socket.Domain->Ops.SetOption(&socket, SOL_SOCKET, SO_ERROR, &value, sizeof(value)) == OS_ENOTSUPPORTED);
    CHECK(socket.Domain->Ops.SetOption(&socket, 0, SO_BROADCAST, &value, sizeof(value)) == OS_ENOTSUPPORTED);
    CHECK(fake->BroadcastCalls == 1);
    value = 0;
    CHECK(socket.Domain->Ops.SetOption(&socket, SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)) == OS_EOK);
    CHECK(fake->Broadcast == NET_INET_BROADCAST_DENIED && fake->BroadcastCalls == 2);

    CHECK(socket.Domain->Ops.Accept(&g_message, &socket) == OS_ENOTSUPPORTED);
    CHECK(socket.Domain->Ops.Pair(&socket, &socket) == OS_ENOTSUPPORTED);
    CHECK(socket.Domain->Ops.Send(&socket) == OS_ENOTSUPPORTED);

    CHECK(socket.Domain->Ops.Disconnect(&socket) == OS_EINPROGRESS);
    FakeInetRelease(&g_layer, fake);
    CHECK(__InternetEvents(&socket, IOSETSYN) == OS_EOK);
    socket.Domain->Ops.Destroy(socket.Domain);
}

int
main(void)
{
    TestLayer();
    TestOpen();
    TestHooks();
    TestBind();
    TestConnect();
    TestClose();
    TestReleasedWhileOpen();
    TestSendAddressesAndErrors();
    puts("Internet domain: hooks, deferred replies, peers, close and release, addresses and errors passed");
    return 0;
}
