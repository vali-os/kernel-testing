// Run the real client, local domain and rings in one process. RPC and SHM
// shims model two client descriptors mapped onto the same service socket.
#ifndef SOCKET_CLIENT_SOURCE
#define SOCKET_CLIENT_SOURCE "../librt/libos/services/net.c"
#endif
#define Socket __ClientSocket
#include SOCKET_CLIENT_SOURCE
#undef Socket
#ifndef SOCKET_SERVER_SOURCE
#define SOCKET_SERVER_SOURCE "../services/netd/sockets/socket.c"
#endif
#include SOCKET_SERVER_SOURCE
#ifndef SOCKET_LOCAL_SOURCE
#define SOCKET_LOCAL_SOURCE "../services/netd/sockets/domains/local.c"
#endif
#include SOCKET_LOCAL_SOURCE
#include <ds/ds.h>
#include <stdio.h>
#include <stdlib.h>

// The test builds against the headers of Vali's C library, which has no
// pthread.h, and links against the host's. These are the two host calls the
// race check needs, with the glibc types (pthread_t is an unsigned long).
typedef unsigned long host_thread_t;
extern int pthread_create(host_thread_t* thread, const void* attributes,
    void* (*entry)(void*), void* argument);
extern int pthread_join(host_thread_t thread, void** result);

#define CHECK(condition) do { \
    if (!(condition)) { \
        printf("line %d: %s\n", __LINE__, #condition); \
        abort(); \
    } \
} while (0)

/**
 * Each fake SHM object tracks its backing allocation and attached clients.
 * Server and inherited client descriptors see the same bytes.
 */
struct __TestBuffer {
    void*        Data;
    size_t       Size;
    unsigned int References;
};

static struct __TestBuffer g_buffers[6];
static unsigned int       g_bufferCount;
static Socket_t           g_sockets[3];
static SocketDomain_t     g_domains[3];
static struct thread_storage g_tls;
static uuid_t             g_requestSocket;
static oserr_t            g_connectStatus;
static oserr_t            g_acceptStatus;
static unsigned int       g_rpcCount;
static unsigned int       g_creditPosts;

void*
dsalloc(
    _In_    size_t size)
{
    return malloc(size);
}

void
dsfree(
    _In_    void* memory)
{
    free(memory);
}

void
spinlock_init(
    _In_    spinlock_t* lock)
{
}

void
spinlock_acquire(
    _In_    spinlock_t* lock)
{
}

void
spinlock_release(
    _In_    spinlock_t* lock)
{
}

oserr_t
dswait(
    _In_    OSFutexParameters_t* parameters,
    _In_    OSAsyncContext_t*    context)
{
    abort();
}

void
dswake(
    _In_    OSFutexParameters_t* parameters)
{
}

int*
__errno(void)
{
    static int error;
    return &error;
}

struct thread_storage*
__tls_current(void)
{
    return &g_tls;
}

uuid_t
usched_notification_handle(void)
{
    return UUID_INVALID;
}

uuid_t
OSServiceGetNet(void)
{
    return 9;
}

gracht_client_t*
GetGrachtClient(void)
{
    return (gracht_client_t*)1;
}

oserr_t
MutexInitialize(
    _In_    Mutex_t* mutex,
    _In_    int      flags)
{
    return OS_EOK;
}

oserr_t
MutexLock(
    _In_    Mutex_t* mutex)
{
    return OS_EOK;
}

oserr_t
MutexUnlock(
    _In_    Mutex_t* mutex)
{
    return OS_EOK;
}

void
usched_mtx_lock(
    _In_    struct usched_mtx* mutex)
{
}

void
usched_mtx_unlock(
    _In_    struct usched_mtx* mutex)
{
}

void
OSSysLogWrite(
    _In_    enum OSSysLogLevel level,
    _In_    const char*        format,
    ...)
{
}

size_t
MemoryPageSize(void)
{
    return 4096;
}

oserr_t
SHMCreate(
    _In_    SHM_t*      configuration,
    _Out_   OSHandle_t* handle)
{
    struct __TestBuffer* buffer;

    CHECK(g_bufferCount < 6);
    buffer = &g_buffers[g_bufferCount++];
    buffer->Size = configuration->Size;
    buffer->Data = calloc(1, buffer->Size);
    CHECK(buffer->Data != NULL);
    buffer->References = 1;
    *handle = (OSHandle_t){ .ID = g_bufferCount, .Type = OSHANDLE_SHM, .Payload = buffer };
    return OS_EOK;
}

oserr_t
OSGrantTokenCreate(
    _In_    uuid_t                     id,
    _In_    const GrantTokenOptions_t* options,
    _Out_   GrantToken_t*              token)
{
    *token = (GrantToken_t){ .Version = GRANT_TOKEN_VERSION,
        .ControlHandleID = id, .ExportGlobalHandleID = id, .Options = *options };
    return OS_EOK;
}

oserr_t
OSGrantTokenRevoke(
    _In_    uuid_t control)
{
    return OS_EOK;
}

oserr_t
SHMAttachToken(
    _In_    const GrantToken_t* token,
    _Out_   OSHandle_t*         handle)
{
    uuid_t id = token->ExportGlobalHandleID;
    struct __TestBuffer* buffer;

    CHECK(id > 0 && id <= g_bufferCount);
    buffer = &g_buffers[id - 1];
    buffer->References++;
    *handle = (OSHandle_t){ .ID = id, .Type = OSHANDLE_SHM, .Payload = buffer };
    return OS_EOK;
}

size_t
SHMBufferCapacity(
    _In_    OSHandle_t* handle)
{
    return ((struct __TestBuffer*)handle->Payload)->Size;
}

void*
SHMBuffer(
    _In_    OSHandle_t* handle)
{
    return handle->Payload != NULL ? ((struct __TestBuffer*)handle->Payload)->Data : NULL;
}

oserr_t
SHMMap(
    _In_    OSHandle_t*  handle,
    _In_    size_t       offset,
    _In_    size_t       length,
    _In_    unsigned int access)
{
    CHECK(offset == 0 && length == SHMBufferCapacity(handle));
    return OS_EOK;
}

void
OSHandleDestroy(
    _InOut_ OSHandle_t* handle)
{
    struct __TestBuffer* buffer = handle->Payload;

    CHECK(handle->Type == OSHANDLE_SHM && buffer->References != 0);
    if (--buffer->References == 0) {
        free(buffer->Data);
        buffer->Data = NULL;
    }
    memset(handle, 0, sizeof(*handle));
}

oserr_t
SHMRelease(
    _InOut_ OSHandle_t* handle)
{
    OSHandleDestroy(handle);
    return OS_EOK;
}

oserr_t
OSHandleWrap(
    _In_    uuid_t            id,
    _In_    enum OSHandleType type,
    _In_    void*             payload,
    _In_    bool              owned,
    _Out_   OSHandle_t*       handle)
{
    *handle = (OSHandle_t){ .ID = id, .Type = type, .Payload = payload };
    return OS_EOK;
}

// The numbers of the system calls this fixture answers, taken from the
// generated wrappers in <internal/_syscalls.h>, so the dispatch follows
// syscalls.table. While the constants are defined, syscallN gives only its
// number.
#define syscall1(number, ...) (number)
enum __TestSyscall {
    __SC_HANDLE_DESTROY = Syscall_HandleDestroy(0)
};
#undef syscall1

SCTYPE
syscall1(
    _In_    SCTYPE function,
    _In_    SCTYPE id)
{
    CHECK(function == __SC_HANDLE_DESTROY);
    return OS_EOK;
}

oserr_t
OSNotificationQueuePost(
    _In_    OSHandle_t*  handle,
    _In_    unsigned int flags)
{
    if (flags & IOSETCREDIT) {
        g_creditPosts++;
    }
    return OS_EOK;
}

int
gracht_client_await(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _In_    unsigned int                   flags)
{
    return 0;
}

int
gracht_client_get_status(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context)
{
    return GRACHT_MESSAGE_COMPLETED;
}

int
gracht_client_abandon(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context)
{
    abort();
}

Socket_t*
NetworkManagerSocketGetUnsafe(
    _In_    uuid_t id)
{
    return id >= 1 && id <= 3 ? &g_sockets[id - 1] : NULL;
}

int
sys_socket_acquire(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _In_    const uuid_t                   id)
{
    CHECK(NetworkManagerSocketGetUnsafe(id) != NULL);
    g_requestSocket = id;
    g_rpcCount++;
    return 0;
}

int
sys_socket_acquire_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status,
    _Out_   struct sys_socket_info*        info)
{
    Socket_t* socket = NetworkManagerSocketGetUnsafe(g_requestSocket);

    *info = (struct sys_socket_info){ .domain = socket->DomainType, .type = socket->Type };
    CHECK(__ToSysSHMTransfer(&socket->Receive.Transfer, &info->recv_buffer) == OS_EOK);
    CHECK(__ToSysSHMTransfer(&socket->Send.Transfer, &info->send_buffer) == OS_EOK);
    *status = OS_EOK;
    return 0;
}

int
sys_socket_connect(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _In_    const uuid_t                   id,
    _In_    const uint8_t*                 address,
    _In_    const uint32_t                 length)
{
    g_rpcCount++;
    g_connectStatus = DomainLocalConnect(NULL, NetworkManagerSocketGetUnsafe(id),
                                         (const struct sockaddr*)address);
    return 0;
}

int
sys_socket_connect_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status)
{
    *status = g_connectStatus;
    return 0;
}

// No test accepts a connection, so no socket reference is imported.
SCTYPE
syscall3(
    _In_    SCTYPE function,
    _In_    SCTYPE token,
    _In_    SCTYPE memorySpace,
    _In_    SCTYPE id)
{
    abort();
}

int
sys_socket_listen(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _In_    const uuid_t                   id,
    _In_    const int                      count)
{
    g_rpcCount++;
    return 0;
}

int
sys_socket_listen_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status)
{
    *status = OS_EOK;
    return 0;
}

int
sys_socket_accept(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _In_    const uuid_t                   id)
{
    CHECK(NetworkManagerSocketGetUnsafe(id) != NULL);
    g_rpcCount++;
    return 0;
}

int
sys_socket_accept_result(
    _In_    gracht_client_t*               client,
    _In_    struct gracht_message_context* context,
    _Out_   oserr_t*                       status,
    _Out_   uint8_t*                       address,
    _InOut_ uint32_t*                      length,
    _Out_   struct sys_grant_token*        reference,
    _Out_   struct sys_socket_info*        info)
{
    CHECK(g_acceptStatus != OS_EOK);
    *status = g_acceptStatus;
    return 0;
}

int
sys_socket_bind_response(
    _In_    struct gracht_message* message,
    _In_    oserr_t                status)
{
    abort();
}

int
sys_socket_connect_response(
    _In_    struct gracht_message* message,
    _In_    oserr_t                status)
{
    g_connectStatus = status;
    return 0;
}

// Stream accept paths are linked through DomainLocalConnect but are not used
// by these datagram tests. Abort if a test unexpectedly enters one.
int
sys_socket_accept_response(
    _In_    struct gracht_message*  message,
    _In_    oserr_t                 status,
    _In_    uint8_t*                address,
    _In_    uint32_t                length,
    _In_    struct sys_grant_token* token,
    _In_    struct sys_socket_info* info)
{
    abort();
}

void
gracht_server_defer_message(
    _In_    struct gracht_message* message,
    _In_    struct gracht_message* deferred)
{
    abort();
}

oserr_t
NetworkManagerSocketCreate(
    _In_    int                      domain,
    _In_    int                      type,
    _In_    int                      protocol,
    _In_    uuid_t*                  id,
    _In_    struct sys_shm_transfer* receive,
    _In_    struct sys_shm_transfer* send)
{
    abort();
}

oserr_t
NetworkManagerSocketExport(
    _In_    const struct gracht_message* message,
    _In_    uuid_t                       id,
    _In_    struct sys_grant_token*      reference,
    _In_    struct sys_socket_info*      info)
{
    abort();
}

oserr_t
NetworkManagerSocketShutdown(
    _In_    uuid_t id,
    _In_    int    options)
{
    abort();
}

oserr_t
NetworkManagerSocketPair(
    _In_    uuid_t first,
    _In_    uuid_t second)
{
    abort();
}

void
NetworkManagerSocketWaitForCredit(
    _In_    Socket_t* sender,
    _In_    Socket_t* receiver)
{
    // The queued packet stays in netd until the test supplies receive credit.
}

static void
__CreateSockets(void)
{
    Socket_t* socket;
    int       i;

    for (i = 0; i < 3; i++) {
        socket = &g_sockets[i];
        socket->Domain = &g_domains[i];
        socket->DomainType = AF_LOCAL;
        socket->Type = SOCK_DGRAM;
        socket->Handle.ID = i + 1;
        RB_LEAF_INIT(&socket->Header, socket->Handle.ID, socket);
        CHECK(DomainLocalAllocateAddress(socket) == OS_EOK);
        CHECK(CreateSocketPipe(&socket->Receive, false) == OS_EOK);
        CHECK(CreateSocketPipe(&socket->Send, true) == OS_EOK);
    }
}

static struct sockaddr_lc
__Address(
    _In_    uuid_t id)
{
    struct sockaddr_lc address = { 0 };

    CHECK(DomainLocalGetAddress(NetworkManagerSocketGetUnsafe(id), SYS_ADDRESS_TYPE_THIS,
                               (struct sockaddr*)&address) == OS_EOK);
    return address;
}

static void
__Connect(
    _In_    OSHandle_t* handle,
    _In_    uuid_t      peer)
{
    struct sockaddr_lc address = __Address(peer);

    CHECK(OSSocketConnect(handle, (struct sockaddr*)&address, sizeof(address)) == OS_EOK);
}

static void
__Send(
    _In_    OSHandle_t*         handle,
    _In_    struct sockaddr_lc* address,
    _In_    const char*         text)
{
    struct iovec iov = { .iov_base = (void*)text, .iov_len = strlen(text) + 1 };
    const struct msghdr message = { .msg_name = address,
        .msg_namelen = address != NULL ? sizeof(*address) : 0, .msg_iov = &iov, .msg_iovlen = 1 };
    unsigned int rpcCount = g_rpcCount;
    size_t       count = 0;

    CHECK(OSSocketSend(handle, &message, MSG_DONTWAIT, &count) == OS_EOK);
    CHECK(count == iov.iov_len && g_rpcCount == rpcCount);
    CHECK(message.msg_name == address);
    CHECK(message.msg_namelen == (address != NULL ? sizeof(*address) : 0));
}

static void
__Flush(
    _In_    uuid_t id)
{
    CHECK(DomainLocalSend(NetworkManagerSocketGetUnsafe(id)) == OS_EOK);
}

static void
__Receive(
    _In_    OSHandle_t* handle,
    _In_    uuid_t      source,
    _In_    const char* text,
    _In_    socklen_t   capacity)
{
    unsigned char* address = malloc(capacity + 1);
    struct sockaddr_lc expected = __Address(source);
    char          payload[64] = { 0 };
    struct iovec  iov = { .iov_base = payload, .iov_len = sizeof(payload) };
    struct msghdr message = { .msg_name = address, .msg_namelen = capacity,
        .msg_iov = &iov, .msg_iovlen = 1 };
    unsigned int  rpcCount = g_rpcCount;
    size_t        count = 0;

    CHECK(address != NULL);
    memset(address, 0xa5, capacity + 1);
    CHECK(OSSocketRecv(handle, &message, MSG_DONTWAIT, &count) == OS_EOK);
    CHECK(g_rpcCount == rpcCount && count == strlen(text) + 1);
    CHECK(strcmp(payload, text) == 0);
    CHECK(message.msg_namelen == sizeof(expected));
    CHECK(memcmp(address, &expected, MIN(capacity, sizeof(expected))) == 0);
    CHECK(address[capacity] == 0xa5);
    free(address);
}

static void
__TestInheritedReconnect(
    _In_    OSHandle_t* parent,
    _In_    OSHandle_t* child,
    _In_    OSHandle_t* a,
    _In_    OSHandle_t* b)
{
    OSHandle_t earlyChild;
    struct sockaddr_lc explicitAddress = __Address(2);
    struct sockaddr_lc missing = { .slc_len = sizeof(missing), .slc_family = AF_LOCAL,
        .slc_addr = "missing" };

    CHECK(OSSocketAcquire(parent->ID, &earlyChild) == OS_EOK);
    __Connect(parent, 2);
    __Send(&earlyChild, NULL, "connected after inheritance");
    __Flush(1);
    __Receive(a, 1, "connected after inheritance", sizeof(struct sockaddr_lc));
    CHECK(__SocketRelease(&earlyChild) == OS_EOK);
    __SocketDestroy(&earlyChild);
    CHECK(OSSocketAcquire(parent->ID, child) == OS_EOK);
    __Send(child, NULL, "inherited");
    __Flush(1);
    __Receive(a, 1, "inherited", sizeof(struct sockaddr_lc));

    // The packet stays in the ring until after the shared peer changes.
    __Send(parent, NULL, "before reconnect");
    __Connect(child, 3);
    __Send(parent, NULL, "after reconnect");
    __Flush(1);
    __Receive(a, 1, "before reconnect", sizeof(struct sockaddr_lc));
    __Receive(b, 1, "after reconnect", sizeof(struct sockaddr_lc));

    __Send(parent, &explicitAddress, "explicit");
    __Send(parent, NULL, "still connected");
    __Flush(1);
    __Receive(a, 1, "explicit", sizeof(struct sockaddr_lc));
    __Receive(b, 1, "still connected", sizeof(struct sockaddr_lc));

    CHECK(OSSocketConnect(child, (struct sockaddr*)&missing, sizeof(missing)) == OS_EHOSTUNREACHABLE);
    __Send(parent, NULL, "failed reconnect");
    __Flush(1);
    __Receive(b, 1, "failed reconnect", sizeof(struct sockaddr_lc));
}

static void
__TestEmptyDatagram(
    _In_    OSHandle_t* parent,
    _In_    OSHandle_t* a)
{
    struct sockaddr_lc destination = __Address(1);
    struct sockaddr_lc source = { 0 };
    struct sockaddr_lc expected = __Address(2);
    char payload[32] = { 0 };
    struct iovec iov = { .iov_base = payload, .iov_len = sizeof(payload) };
    const struct msghdr outgoing = { .msg_name = &destination, .msg_namelen = sizeof(destination) };
    struct msghdr incoming = { .msg_name = &source, .msg_namelen = sizeof(source) };
    size_t count = 1;
    unsigned int rpcCount = g_rpcCount;

    CHECK(OSSocketSend(a, &outgoing, MSG_DONTWAIT, &count) == OS_EOK && count == 0);
    __Flush(2);
    CHECK(OSSocketRecv(parent, &incoming, MSG_DONTWAIT, &count) == OS_EOK && count == 0);
    CHECK(incoming.msg_namelen == sizeof(source));
    CHECK(memcmp(&source, &expected, sizeof(source)) == 0);

    // A NULL address discards the packet's address without shifting payload.
    __Send(a, &destination, "discard address");
    __Flush(2);
    incoming.msg_name = NULL;
    incoming.msg_iov = &iov;
    incoming.msg_iovlen = 1;
    CHECK(OSSocketRecv(parent, &incoming, MSG_DONTWAIT, &count) == OS_EOK);
    CHECK(incoming.msg_namelen == 0);
    CHECK(strcmp(payload, "discard address") == 0 && count == sizeof("discard address"));
    CHECK(g_rpcCount == rpcCount);
}

static void
__TestStreamPair(void)
{
    OSHandle_t sender;
    OSHandle_t receiver;
    unsigned char address[2] = { 0xa5, 0xa5 };
    char payload[16] = { 0 };
    struct iovec iov = { .iov_base = payload, .iov_len = sizeof(payload) };
    struct msghdr message = { .msg_name = address, .msg_namelen = sizeof(address),
        .msg_iov = &iov, .msg_iovlen = 1 };
    size_t count = 0;
    unsigned int rpcCount;

    g_sockets[0].Type = SOCK_STREAM;
    g_sockets[1].Type = SOCK_STREAM;
    CHECK(OSSocketAcquire(1, &sender) == OS_EOK);
    CHECK(OSSocketAcquire(2, &receiver) == OS_EOK);
    CHECK(DomainLocalPair(&g_sockets[0], &g_sockets[1]) == OS_EOK);
    __Send(&sender, NULL, "stream");
    __Flush(1);
    rpcCount = g_rpcCount;
    CHECK(OSSocketRecv(&receiver, &message, MSG_DONTWAIT, &count) == OS_EOK);
    CHECK(count == 7 && strcmp(payload, "stream") == 0);
    CHECK(message.msg_namelen == 0 && address[0] == 0xa5 && address[1] == 0xa5);
    CHECK(g_rpcCount == rpcCount);
    CHECK(__SocketRelease(&sender) == OS_EOK);
    __SocketDestroy(&sender);
    CHECK(__SocketRelease(&receiver) == OS_EOK);
    __SocketDestroy(&receiver);
}

// A non-blocking stream send into a nearly full send pipe writes what fits of
// the first iovec and stops there. After the pipe has room again, the rest is
// sent and every byte is in the pipe once and in order.
static void
__TestShortStreamSend(void)
{
    streambuffer_t*           stream = g_sockets[0].Send.Stream;
    streambuffer_rw_options_t drain = { .flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL };
    size_t                    room = 5;
    size_t                    fillLength;
    uint8_t*                  fill;
    uint8_t*                  output;
    struct iovec              parts[3] = {
        { .iov_base = "abcdefgh", .iov_len = 8 },
        { .iov_base = "XYZ", .iov_len = 3 },
        { .iov_base = "12", .iov_len = 2 }
    };
    struct msghdr             outgoing = { .msg_iov = parts, .msg_iovlen = 3 };
    OSHandle_t                sender;
    size_t                    available;
    size_t                    count = 0;

    g_sockets[0].Type = SOCK_STREAM;
    CHECK(OSSocketAcquire(1, &sender) == OS_EOK);

    // Empty the pipe, then fill it up to the room the test wants.
    fillLength = stream->capacity - room;
    fill = malloc(stream->capacity);
    output = malloc(stream->capacity + 16);
    CHECK(fill != NULL && output != NULL);
    while (streambuffer_stream_in(stream, output, stream->capacity, &drain) != 0) {
    }
    memset(fill, '.', fillLength);
    CHECK(streambuffer_stream_out(stream, fill, fillLength, &drain) == fillLength);

    CHECK(OSSocketSend(&sender, &outgoing, MSG_DONTWAIT, &count) == OS_EOK && count == room);
    streambuffer_get_bytes_available_in(stream, &available);
    CHECK(available == fillLength + room);
    CHECK(streambuffer_stream_in(stream, output, fillLength, &drain) == fillLength);
    CHECK(memcmp(output, fill, fillLength) == 0);

    // The pipe now holds "abcde" only. Send what was left: "fgh", "XYZ", "12".
    parts[0].iov_base = (char*)parts[0].iov_base + room;
    parts[0].iov_len -= room;
    count = 0;
    CHECK(OSSocketSend(&sender, &outgoing, MSG_DONTWAIT, &count) == OS_EOK && count == 8);
    streambuffer_get_bytes_available_in(stream, &available);
    CHECK(available == 13);
    CHECK(streambuffer_stream_in(stream, output, 13, &drain) == 13);
    CHECK(memcmp(output, "abcdefghXYZ12", 13) == 0);

    free(fill);
    free(output);
    CHECK(__SocketRelease(&sender) == OS_EOK);
    __SocketDestroy(&sender);
}

// A client sends a pattern with non-blocking stream sends of three iovecs and
// sends again from the count it got back. A reader takes bytes from the send
// pipe at the same time, as netd does. When a send is cut in the first iovec
// and the reader makes room before the next iovec is written, bytes of that
// iovec must not follow the cut, or the reader sees a hole in the pattern. The
// pipe is made 8 bytes small so it stays nearly full.
#define SHORT_SEND_BYTES 300000

static streambuffer_t* g_shortSendStream;
static uint8_t         g_shortSendPattern[SHORT_SEND_BYTES];

static void*
__ShortSendReader(
    _In_ void* argument)
{
    streambuffer_rw_options_t drain = { .flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL };
    uint8_t                   buffer[3];
    size_t                    received = 0;
    size_t                    count;
    (void)argument;

    while (received < SHORT_SEND_BYTES) {
        count = streambuffer_stream_in(g_shortSendStream, buffer, sizeof(buffer), &drain);
        CHECK(count <= SHORT_SEND_BYTES - received);
        CHECK(memcmp(buffer, g_shortSendPattern + received, count) == 0);
        received += count;
    }
    return NULL;
}

static void
__TestShortStreamSendRace(void)
{
    streambuffer_t* stream = g_sockets[0].Send.Stream;
    size_t          capacity = stream->capacity;
    unsigned int    options = atomic_load(&stream->options);
    static const size_t lengths[3] = { 2, 3, 4 };
    struct iovec    parts[3];
    struct msghdr   outgoing = { .msg_iov = parts, .msg_iovlen = 3 };
    OSHandle_t      sender;
    host_thread_t   reader;
    size_t          offset = 0;
    size_t          position;
    size_t          count;
    int             i;

    for (position = 0; position < SHORT_SEND_BYTES; position++) {
        g_shortSendPattern[position] = (uint8_t)(position * 31 + 7);
    }
    g_sockets[0].Type = SOCK_STREAM;
    CHECK(OSSocketAcquire(1, &sender) == OS_EOK);
    streambuffer_construct(stream, 8, options);
    g_shortSendStream = stream;
    CHECK(pthread_create(&reader, NULL, __ShortSendReader, NULL) == 0);

    while (offset < SHORT_SEND_BYTES) {
        position = offset;
        for (i = 0; i < 3; i++) {
            parts[i].iov_base = g_shortSendPattern + position;
            parts[i].iov_len = lengths[i] < SHORT_SEND_BYTES - position ? lengths[i] : SHORT_SEND_BYTES - position;
            position += parts[i].iov_len;
        }
        count = 0;
        CHECK(OSSocketSend(&sender, &outgoing, MSG_DONTWAIT, &count) == OS_EOK);
        offset += count;
    }
    CHECK(pthread_join(reader, NULL) == 0);

    streambuffer_construct(stream, capacity, options);
    CHECK(__SocketRelease(&sender) == OS_EOK);
    __SocketDestroy(&sender);
}

static void
__TestReceiveAddresses(
    _In_    OSHandle_t* parent,
    _In_    OSHandle_t* child,
    _In_    OSHandle_t* a)
{
    struct sockaddr_lc destination = __Address(1);
    const socklen_t capacities[] = { 0, 1, 2, sizeof(struct sockaddr_lc) - 1,
        sizeof(struct sockaddr_lc), sizeof(struct sockaddr_storage) };
    size_t i;

    // Queue a packet from A, then reconnect to B before receiving it.
    __Connect(parent, 2);
    __Send(a, &destination, "old peer");
    __Flush(2);
    __Connect(child, 3);
    __Receive(parent, 2, "old peer", sizeof(struct sockaddr_lc));

    for (i = 0; i < sizeof(capacities) / sizeof(capacities[0]); i++) {
        __Send(a, &destination, "short address");
        __Flush(2);
        __Receive(child, 2, "short address", capacities[i]);
    }
}

// netd reads a send pipe and writes a receive pipe from one thread, so only
// the client side of each pipe is marked as having several threads.
static void
__TestPipeOptions(void)
{
    int i;

    for (i = 0; i < 3; i++) {
        CHECK(g_sockets[i].Send.Stream->options == (STREAMBUFFER_GLOBAL | STREAMBUFFER_MULTIPLE_WRITERS));
        CHECK(g_sockets[i].Receive.Stream->options == (STREAMBUFFER_GLOBAL | STREAMBUFFER_MULTIPLE_READERS));
    }
}

// Writes one datagram into the receive pipe of a socket, as the stack worker
// does for an Internet socket.
static void
__WriteReceived(
    _In_    Socket_t*   socket,
    _In_    const char* text)
{
    struct packethdr          header = { .payloadlen = (int)strlen(text) + 1 };
    streambuffer_packet_ctx_t packet;
    size_t                    length = sizeof(header) + (size_t)header.payloadlen;

    CHECK(streambuffer_write_packet_start(socket->Receive.Stream, length,
        &(streambuffer_rw_options_t){ .flags = STREAMBUFFER_NO_BLOCK }, &packet) == length);
    streambuffer_write_packet_data(&header, sizeof(header), &packet);
    streambuffer_write_packet_data((void*)text, (size_t)header.payloadlen, &packet);
    streambuffer_write_packet_end(&packet);
}

// A read returns credit to netd for a local socket, whose sender may wait for
// room. An Internet socket has nobody waiting, so its reads post nothing.
static void
__TestCreditByDomain(void)
{
    OSHandle_t    local;
    OSHandle_t    internet;
    char          payload[16] = { 0 };
    struct iovec  iov = { .iov_base = payload, .iov_len = sizeof(payload) };
    struct msghdr message = { .msg_iov = &iov, .msg_iovlen = 1 };
    unsigned int  posts;
    size_t        count = 0;

    CHECK(OSSocketAcquire(2, &local) == OS_EOK);
    __WriteReceived(&g_sockets[1], "local");
    posts = g_creditPosts;
    CHECK(OSSocketRecv(&local, &message, MSG_DONTWAIT, &count) == OS_EOK);
    CHECK(count == sizeof("local") && strcmp(payload, "local") == 0);
    CHECK(g_creditPosts == posts + 1);

    g_sockets[2].DomainType = AF_INET;
    CHECK(OSSocketAcquire(3, &internet) == OS_EOK);
    g_sockets[2].DomainType = AF_LOCAL;
    __WriteReceived(&g_sockets[2], "internet");
    posts = g_creditPosts;
    CHECK(OSSocketRecv(&internet, &message, MSG_DONTWAIT, &count) == OS_EOK);
    CHECK(count == sizeof("internet") && strcmp(payload, "internet") == 0);
    CHECK(g_creditPosts == posts);

    CHECK(__SocketRelease(&local) == OS_EOK);
    __SocketDestroy(&local);
    CHECK(__SocketRelease(&internet) == OS_EOK);
    __SocketDestroy(&internet);
}

// accept() of libc passes a copy of the handle, and another thread can free the
// local state of the socket during the call. So OSSocketAccept may use the ID
// and the type of the handle only, and it returns the answer of netd. A listen
// of a datagram socket never reaches netd, so no such socket can accept.
static void
__TestAcceptUsesOnlyID(void)
{
    OSHandle_t   handle;
    OSHandle_t   copy;
    OSHandle_t   accepted;
    unsigned int rpcCount;

    CHECK(OSSocketAcquire(1, &handle) == OS_EOK);
    rpcCount = g_rpcCount;
    CHECK(OSSocketListen(&handle, 1) == OS_ENOTSUPPORTED && g_rpcCount == rpcCount);

    copy = handle;
    copy.Payload = NULL;
    g_acceptStatus = OS_ENOTSUPPORTED;
    CHECK(OSSocketAccept(&copy, NULL, NULL, &accepted) == OS_ENOTSUPPORTED && g_rpcCount == rpcCount + 1);
    g_acceptStatus = OS_ECONNABORTED;
    CHECK(OSSocketAccept(&copy, NULL, NULL, &accepted) == OS_ECONNABORTED && g_rpcCount == rpcCount + 2);

    CHECK(__SocketRelease(&handle) == OS_EOK);
    __SocketDestroy(&handle);
}

// Reads and ends every packet in a pipe.
static void
__DrainPipe(
    _In_    streambuffer_t* stream)
{
    streambuffer_packet_ctx_t packet;

    while (streambuffer_read_packet_start(stream,
            &(streambuffer_rw_options_t){ .flags = STREAMBUFFER_NO_BLOCK }, &packet) != 0) {
        streambuffer_read_packet_end(&packet);
    }
}

// The destination of a packet comes from the client. A local socket only
// writes into the receive pipe of another local socket, since the stack
// worker is the only writer of an Internet socket's receive pipe. The packet
// is dropped, and the next one to a local socket arrives.
static void
__TestDestinationDomain(void)
{
    OSHandle_t handle;
    OSHandle_t target;
    size_t     available;

    CHECK(OSSocketAcquire(1, &handle) == OS_EOK);
    CHECK(OSSocketAcquire(3, &target) == OS_EOK);
    __Connect(&handle, 3);

    g_sockets[2].DomainType = AF_INET;
    __Send(&handle, NULL, "not local");
    __Flush(1);
    streambuffer_get_bytes_available_in(g_sockets[2].Receive.Stream, &available);
    CHECK(available == 0);
    g_sockets[2].DomainType = AF_LOCAL;

    __Send(&handle, NULL, "local");
    __Flush(1);
    __Receive(&target, 1, "local", sizeof(struct sockaddr_lc));

    CHECK(__SocketRelease(&handle) == OS_EOK);
    __SocketDestroy(&handle);
    CHECK(__SocketRelease(&target) == OS_EOK);
    __SocketDestroy(&target);
}

// Writes a packet with only zero bytes into a send pipe, as a client can.
static void
__WriteSendPacket(
    _In_    streambuffer_t* stream,
    _In_    size_t          length)
{
    static const uint8_t      zeros[1024];
    streambuffer_packet_ctx_t packet;
    size_t                    written;
    size_t                    chunk;

    CHECK(streambuffer_write_packet_start(stream, length,
        &(streambuffer_rw_options_t){ .flags = STREAMBUFFER_NO_BLOCK }, &packet) == length);
    for (written = 0; written < length; written += chunk) {
        chunk = MIN(length - written, sizeof(zeros));
        streambuffer_write_packet_data((void*)zeros, chunk, &packet);
    }
    streambuffer_write_packet_end(&packet);
}

// The clients can write the send pipe and its header. A bad packet length
// leaves the pipe as it is and reports no work, so the socket monitor does not
// run the socket again. A packet above the capacity that netd gave the pipe is
// dropped with an error, and the largest packet still arrives.
static void
__TestBadPacketLengths(void)
{
    const size_t       lengths[] = { SIZE_MAX, SIZE_MAX - 3, SIZE_MAX - sizeof(struct sockaddr_lc) };
    Socket_t*          socket = &g_sockets[0];
    streambuffer_t*    stream = socket->Send.Stream;
    struct sockaddr_lc destination = __Address(3);
    size_t             capacity = socket->Send.Capacity;
    size_t             largest = capacity - sizeof(size_t);
    uint8_t*           payload = calloc(1, capacity);
    struct iovec       iov = { .iov_base = payload };
    struct msghdr      message = { .msg_name = &destination, .msg_namelen = sizeof(destination),
        .msg_iov = &iov, .msg_iovlen = 1 };
    OSHandle_t         handle;
    OSHandle_t         target;
    size_t             available;
    size_t             count;
    size_t             i;

    CHECK(payload != NULL);
    CHECK(OSSocketAcquire(1, &handle) == OS_EOK);
    CHECK(OSSocketAcquire(3, &target) == OS_EOK);

    for (i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        streambuffer_construct(stream, capacity, STREAMBUFFER_GLOBAL | STREAMBUFFER_MULTIPLE_WRITERS);
        CHECK(streambuffer_stream_out(stream, (void*)&lengths[i], sizeof(lengths[i]),
            &(streambuffer_rw_options_t){ .flags = STREAMBUFFER_NO_BLOCK }) == sizeof(lengths[i]));
        __Flush(1);
        streambuffer_get_bytes_available_in(stream, &available);
        CHECK(available == sizeof(lengths[i]));
    }

    // The client raises the capacity in the shared header. The memory behind
    // the ring is larger than the ring, so the packet itself is in the mapping.
    streambuffer_construct(stream, capacity * 2, STREAMBUFFER_GLOBAL | STREAMBUFFER_MULTIPLE_WRITERS);
    __WriteSendPacket(stream, largest + 1);
    CHECK(DomainLocalSend(socket) == OS_EPROTOCOL);
    streambuffer_get_bytes_available_out(stream, &available);
    CHECK(available == capacity * 2);

    streambuffer_construct(stream, capacity, STREAMBUFFER_GLOBAL | STREAMBUFFER_MULTIPLE_WRITERS);
    iov.iov_len = largest - sizeof(struct packethdr) - sizeof(destination);
    CHECK(OSSocketSend(&handle, &message, MSG_DONTWAIT, &count) == OS_EOK && count == iov.iov_len);
    __Flush(1);
    CHECK(OSSocketRecv(&target, &message, MSG_DONTWAIT, &count) == OS_EOK && count == iov.iov_len);

    CHECK(__SocketRelease(&handle) == OS_EOK);
    __SocketDestroy(&handle);
    CHECK(__SocketRelease(&target) == OS_EOK);
    __SocketDestroy(&target);
    free(payload);
}

// A datagram made of several iovecs carries all of their bytes in order. An
// empty iovec in the middle adds nothing and does not end the copy.
static void
__TestGatheredSend(void)
{
    Socket_t*                 socket = &g_sockets[1];
    struct sockaddr_lc        destination = __Address(1);
    struct iovec              parts[3] = {
        { .iov_base = "abc", .iov_len = 3 },
        { .iov_base = "x", .iov_len = 0 },
        { .iov_base = "defg", .iov_len = 4 }
    };
    const struct msghdr       outgoing = { .msg_name = &destination, .msg_namelen = sizeof(destination),
        .msg_iov = parts, .msg_iovlen = 3 };
    struct packethdr          header;
    char                      payload[8] = { 0 };
    streambuffer_packet_ctx_t packet;
    OSHandle_t                handle;
    size_t                    count = 0;

    CHECK(OSSocketAcquire(2, &handle) == OS_EOK);
    CHECK(OSSocketSend(&handle, &outgoing, MSG_DONTWAIT, &count) == OS_EOK && count == 7);
    CHECK(streambuffer_read_packet_start(socket->Send.Stream,
        &(streambuffer_rw_options_t){ .flags = STREAMBUFFER_NO_BLOCK }, &packet) ==
        sizeof(header) + sizeof(destination) + 7);
    streambuffer_read_packet_data(&header, sizeof(header), &packet);
    CHECK(header.payloadlen == 7 && header.addresslen == sizeof(destination));
    packet._state += sizeof(destination);
    streambuffer_read_packet_data(payload, 7, &packet);
    streambuffer_read_packet_end(&packet);
    CHECK(memcmp(payload, "abcdefg", 7) == 0);
    CHECK(__SocketRelease(&handle) == OS_EOK);
    __SocketDestroy(&handle);
}

// Transfers on a datagram socket that cannot complete. A non-blocking receive
// on an empty pipe and a non-blocking send to a full pipe would block. A
// datagram larger than the pipe never fits. A disabled pipe, or a packet
// without a packethdr, is a broken pipe. None of them reports a byte count.
static void
__TestTransferErrors(void)
{
    Socket_t*                 socket = &g_sockets[1];
    struct sockaddr_lc        destination = __Address(1);
    char                      small[16] = { 0 };
    struct iovec              receiveIov = { .iov_base = small, .iov_len = sizeof(small) };
    struct msghdr             incoming = { .msg_iov = &receiveIov, .msg_iovlen = 1 };
    size_t                    capacity = socket->Send.Stream->capacity;
    size_t                    metaLength = sizeof(struct packethdr) + sizeof(destination);
    uint8_t*                  payload = calloc(1, capacity);
    struct iovec              sendIov = { .iov_base = payload };
    struct msghdr             outgoing = { .msg_name = &destination, .msg_namelen = sizeof(destination),
        .msg_iov = &sendIov, .msg_iovlen = 1 };
    streambuffer_packet_ctx_t packet;
    OSHandle_t                handle;
    unsigned int              posts;
    size_t                    count;
    int                       sent;

    CHECK(payload != NULL);
    CHECK(OSSocketAcquire(2, &handle) == OS_EOK);

    // An empty receive pipe.
    count = 99;
    CHECK(OSSocketRecv(&handle, &incoming, MSG_DONTWAIT, &count) == OS_EWOULDBLOCK && count == 99);

    // A packet shorter than a packethdr is taken out, and the read reports a
    // broken pipe. It still returns the credit.
    CHECK(streambuffer_write_packet_start(socket->Receive.Stream, 4,
        &(streambuffer_rw_options_t){ .flags = STREAMBUFFER_NO_BLOCK }, &packet) == 4);
    streambuffer_write_packet_data(small, 4, &packet);
    streambuffer_write_packet_end(&packet);
    posts = g_creditPosts;
    CHECK(OSSocketRecv(&handle, &incoming, MSG_DONTWAIT, &count) == OS_ELINKINVAL && count == 99);
    CHECK(g_creditPosts == posts + 1);
    CHECK(OSSocketRecv(&handle, &incoming, MSG_DONTWAIT, &count) == OS_EWOULDBLOCK);

    // OSSocketRecv and OSSocketSend refuse a disabled pipe before they start.
    // A pipe that is disabled while a blocking call runs reaches the
    // functions below them, which are called directly here.
    streambuffer_set_option(socket->Receive.Stream, STREAMBUFFER_DISABLED);
    CHECK(__RecvMessage(&handle, socket->Receive.Stream, &incoming,
        &(streambuffer_rw_options_t){ .flags = 0 }, &count) == OS_ELINKINVAL && count == 99);
    streambuffer_clear_option(socket->Receive.Stream, STREAMBUFFER_DISABLED);
    sendIov.iov_len = 4;
    streambuffer_set_option(socket->Send.Stream, STREAMBUFFER_DISABLED);
    CHECK(__SendPacket(&handle, socket->Send.Stream, &outgoing, 0,
        &(streambuffer_rw_options_t){ .flags = 0 }, &count) == OS_ELINKINVAL && count == 99);
    streambuffer_clear_option(socket->Send.Stream, STREAMBUFFER_DISABLED);

    // libds puts a size_t in front of each packet. One byte more than the
    // largest datagram never fits, whether the call may block or not. The
    // largest one fits an empty pipe.
    sendIov.iov_len = capacity - sizeof(size_t) - metaLength + 1;
    CHECK(OSSocketSend(&handle, &outgoing, 0, &count) == OS_EMSGSIZE && count == 99);
    CHECK(OSSocketSend(&handle, &outgoing, MSG_DONTWAIT, &count) == OS_EMSGSIZE && count == 99);
    sendIov.iov_len--;
    CHECK(OSSocketSend(&handle, &outgoing, MSG_DONTWAIT, &count) == OS_EOK && count == sendIov.iov_len);
    __DrainPipe(socket->Send.Stream);

    // Fill the send pipe. The next datagram would block.
    sendIov.iov_len = 1000;
    for (sent = 0; sent < 1000; sent++) {
        count = 99;
        if (OSSocketSend(&handle, &outgoing, MSG_DONTWAIT, &count) != OS_EOK) {
            break;
        }
        CHECK(count == sendIov.iov_len);
    }
    CHECK(sent > 0 && sent < 1000);
    CHECK(OSSocketSend(&handle, &outgoing, MSG_DONTWAIT, &count) == OS_EWOULDBLOCK && count == 99);
    __DrainPipe(socket->Send.Stream);

    CHECK(__SocketRelease(&handle) == OS_EOK);
    __SocketDestroy(&handle);
    free(payload);
}

static void
__TestPairAndDisconnect(
    _In_    OSHandle_t* parent,
    _In_    OSHandle_t* child,
    _In_    OSHandle_t* a)
{
    struct iovec iov = { .iov_base = "x", .iov_len = 1 };
    struct msghdr message = { .msg_iov = &iov, .msg_iovlen = 1 };
    unsigned int rpcCount;
    size_t       count = 0;

    CHECK(DomainLocalPair(&g_sockets[0], &g_sockets[1]) == OS_EOK);
    __Send(child, NULL, "paired");
    __Flush(1);
    __Receive(a, 1, "paired", 2);
    CHECK(DomainLocalDisconnect(&g_sockets[1]) == OS_EOK);
    rpcCount = g_rpcCount;
    CHECK(OSSocketSend(parent, &message, MSG_DONTWAIT, &count) == OS_ENOTCONNECTED);
    CHECK(OSSocketSend(child, &message, MSG_DONTWAIT, &count) == OS_ENOTCONNECTED);
    CHECK(g_rpcCount == rpcCount);
}

int
main(void)
{
    OSHandle_t parent;
    OSHandle_t child;
    OSHandle_t a;
    OSHandle_t b;
    struct msghdr message = { 0 };
    size_t count = 0;
    int i;

    __CreateSockets();
    __TestPipeOptions();
    CHECK(OSSocketAcquire(1, &parent) == OS_EOK);
    CHECK(OSSocketAcquire(2, &a) == OS_EOK);
    CHECK(OSSocketAcquire(3, &b) == OS_EOK);
    CHECK(OSSocketSend(&parent, &message, MSG_DONTWAIT, &count) == OS_ENOTCONNECTED);
    __TestInheritedReconnect(&parent, &child, &a, &b);
    __TestReceiveAddresses(&parent, &child, &a);
    __TestEmptyDatagram(&parent, &a);
    __TestPairAndDisconnect(&parent, &child, &a);
    CHECK(__SocketRelease(&parent) == OS_EOK);
    __SocketDestroy(&parent);
    CHECK(__SocketRelease(&child) == OS_EOK);
    __SocketDestroy(&child);
    CHECK(__SocketRelease(&a) == OS_EOK);
    __SocketDestroy(&a);
    CHECK(__SocketRelease(&b) == OS_EOK);
    __SocketDestroy(&b);
    __TestCreditByDomain();
    __TestAcceptUsesOnlyID();
    __TestTransferErrors();
    __TestGatheredSend();
    __TestDestinationDomain();
    __TestBadPacketLengths();
    __TestStreamPair();
    __TestShortStreamSend();
    __TestShortStreamSendRace();
    for (i = 0; i < 3; i++) {
        __SocketPipeDestroy(&g_sockets[i].Send);
        __SocketPipeDestroy(&g_sockets[i].Receive);
    }
    for (i = 0; i < 6; i++) {
        CHECK(g_buffers[i].References == 0);
    }
    puts("Socket I/O: inherited peers, reconnects, packet destinations, bounded addresses, pipe options, credit, transfer errors, gathered sends, short stream sends, local destinations and bad packet lengths passed");
    return 0;
}
