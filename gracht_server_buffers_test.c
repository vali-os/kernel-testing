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
 * Host test for the message buffers and the state of a gracht server
 * (librt/libgracht/runtime/server.c), and for its jobs on Vali (dispatch_vali.c). With
 * HOST_WORKERS, the server has the worker threads of the host build (dispatch_generic.c),
 * and only the cases about its creation are listed.
 *
 * Both are the production code. They are included here, so that a case can look at the
 * pools and at the lock of the stream pools. The runner names another copy of one of
 * them for a mutation. The link and the scheduler are models. A job waits in a list
 * until a case runs it.
 *
 * malloc, calloc, realloc and free are wrapped. A case can make an allocation fail,
 * the memory that is still allocated is counted, and every free changes errno.
 * pthread_mutex_lock is wrapped to count how often the lock of the stream pools is
 * taken. The atomic operations on the state are wrapped as well. A case can run code
 * after the state was read or before it is exchanged, as another thread could.
 *
 * The calls that make and end a thread, a lock and an event set are wrapped too. The case
 * about a failed creation counts them.
 *
 * Run without arguments to list the cases, or with the name of one to run it.
 */

#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include "gatomic.h"
#include "logging.h"

// The log of the server goes to the test, which counts the lines.
static void __TestLog(const char* format, ...) __attribute__((format(printf, 1, 2)));
#undef GRERROR
#define GRERROR(...) __TestLog(__VA_ARGS__)

// Runs once in the gap of the next operation on the state.
static void (*g_gap)(void);
static int    g_stateReads;

static void
__RunGap(void)
{
    void (*function)(void) = g_gap;

    if (function != NULL) {
        g_gap = NULL;
        function();
    }
}

#undef atomic_load
#define atomic_load(object)                                                  \
    ({                                                                       \
        __auto_type value = __c11_atomic_load(object, __ATOMIC_SEQ_CST);     \
        g_stateReads++;                                                      \
        __RunGap();                                                          \
        value;                                                               \
    })
#undef atomic_compare_exchange_strong
#define atomic_compare_exchange_strong(object, expected, desired)            \
    ({                                                                       \
        __RunGap();                                                          \
        __c11_atomic_compare_exchange_strong(object, expected, desired,      \
            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);                             \
    })

#ifndef SERVER_SOURCE
#define SERVER_SOURCE "../librt/libgracht/runtime/server.c"
#endif
#include SERVER_SOURCE
#ifndef DISPATCH_SOURCE
#ifdef HOST_WORKERS
#define DISPATCH_SOURCE "../librt/libgracht/runtime/dispatch_generic.c"
#else
#define DISPATCH_SOURCE "../librt/libgracht/runtime/dispatch_vali.c"
#endif
#endif
#include <os/usched/job.h>
#include DISPATCH_SOURCE

// What a server must have. This does not use the constant of the server on purpose.
#define __SEND_BUFFERS   8
#define __STREAM_BUFFERS 3
#define __WORKERS        2
#define __RECV_BUFFERS   (__WORKERS * 32)

// The rounds of the case with two threads.
#define __SHUTDOWN_ROUNDS 200

#define __MESSAGE_SIZE 256
#define __LINK_HANDLE  100
#define __LINK_DATA_SIZE 12
#define __GONE_LINK    101

// The client the server knows, and one it does not know.
#define __CLIENT       7
#define __OTHER_CLIENT 8

#define __PROTOCOL        5
#define __STREAM_PROTOCOL 6
#define __ACTION_ANSWER   1
#define __ACTION_SILENT   2

// The error a send of the link model fails with, and the one that free leaves behind.
#define __SEND_ERROR EPIPE
#define __FREE_ERROR EDOM

// An errno from before the call.
#define __OLD_ERROR ERANGE

#define CHECK(expression)                                          \
    do {                                                           \
        if (!(expression)) {                                       \
            printf("line %i: failed: %s\n", __LINE__, #expression); \
            fflush(stdout);                                        \
            _Exit(1);                                              \
        }                                                          \
    } while (0)

struct __Case {
    const char* Name;
    void      (*Run)(void);
};

// Where the buffer of a send comes from.
enum __BufferKind {
    __BUFFER_POOL,
    __BUFFER_ALLOCATED,
    __BUFFER_STREAM
};

// One way through a send. Status and Error are what the caller must see.
struct __SendPath {
    const char* Name;
    int       (*Send)(gracht_buffer_t* buffer, int isStream);
    int         IsFailedByLink;
    int         BufferError;
    uint32_t    Index;
    int         Status;
    int         Error;
};

// Allocations that succeed before one fails, or -1 when none fails.
static int        g_allocationsLeft = -1;
static atomic_int g_allocationCount;
static int        g_mallocCalls;
static atomic_int g_freeCalls;
static void*      g_watchedMemory;
static atomic_int g_watchedFrees;

// The first two mallocs of a creation: the server and its send pool. No worker may live
// when one of them is freed.
static void* g_creationMemory[2];
static int   g_creationCount = -1;

// Set while free does not change errno.
static int        g_isErrnoKept;

static int        g_threadCount;
static int        g_joinCount;
static int        g_lockCount;
static int        g_setError;

static gracht_server_t* g_server;
static int              g_streamLocks;
static int              g_logLines;

// The link model.
static struct gracht_link          g_link;
static struct gracht_server_client g_client;
static int                         g_isSendFailing;
static int                         g_sendCalls;
static int                         g_receiveError;
static uint32_t                    g_receiveSize;
static uint8_t                     g_receiveData[__MESSAGE_SIZE * 4];
static gracht_conn_t               g_receiveClient = __OTHER_CLIENT;
static uint32_t                    g_requestId;

// The message that was received last, until it was handled.
static struct gracht_message* g_receivedMessage;

// The last message that was sent, and the client it went to.
static uint8_t       g_sentData[GRACHT_MESSAGE_HEADER_SIZE + 8];
static gracht_conn_t g_sentClient;

// The jobs that wait.
struct __Job {
    usched_task_fn Entry;
    void*          Argument;
};

static struct __Job g_jobs[__RECV_BUFFERS];
static int          g_jobCount;
static int          g_isQueueFailing;
static int          g_queueCalls;

static int g_answers;

void* __real_malloc(size_t size);
void* __real_calloc(size_t count, size_t size);
void* __real_realloc(void* memory, size_t size);
void  __real_free(void* memory);
int   __real_pthread_mutex_lock(pthread_mutex_t* mutex);
int   __real_pthread_mutex_init(pthread_mutex_t* mutex, const pthread_mutexattr_t* attributes);
int   __real_pthread_mutex_destroy(pthread_mutex_t* mutex);
int   __real_pthread_create(pthread_t* thread, const pthread_attr_t* attributes,
                            void* (*function)(void*), void* argument);
int   __real_pthread_join(pthread_t thread, void** result);
int   __real_epoll_create1(int flags);

// malloc of Vali does not set errno when it fails, so the failures here do not either.
static int
__IsMemoryGone(void)
{
    if (g_allocationsLeft < 0) {
        return 0;
    }

    // Only one allocation fails, so that no later failure hides that it was missed.
    g_allocationsLeft--;
    return g_allocationsLeft < 0;
}

void*
__wrap_malloc(
    size_t size)
{
    void* memory;

    if (__IsMemoryGone()) {
        return NULL;
    }

    memory = __real_malloc(size);
    CHECK(memory != NULL);
    g_allocationCount++;
    g_mallocCalls++;
    if (g_creationCount >= 0 && g_creationCount < 2) {
        g_creationMemory[g_creationCount++] = memory;
    }
    return memory;
}

void*
__wrap_calloc(
    size_t count,
    size_t size)
{
    void* memory;

    if (__IsMemoryGone()) {
        return NULL;
    }

    memory = __real_calloc(count, size);
    CHECK(memory != NULL);
    g_allocationCount++;
    return memory;
}

void*
__wrap_realloc(
    void*  memory,
    size_t size)
{
    if (memory == NULL) {
        return __wrap_malloc(size);
    }
    return __real_realloc(memory, size);
}

void
__wrap_free(
    void* memory)
{
    if (memory != NULL) {
        CHECK(g_threadCount == g_joinCount || (memory != g_creationMemory[0] && memory != g_creationMemory[1]));
        g_allocationCount--;
        g_freeCalls++;
        g_watchedFrees += memory == g_watchedMemory;
    }
    __real_free(memory);
    if (!g_isErrnoKept) {
        errno = __FREE_ERROR;
    }
}

int
__wrap_pthread_mutex_lock(
    pthread_mutex_t* mutex)
{
#ifndef HOST_WORKERS
    if (g_server != NULL && mutex == &g_server->stream_pools_lock) {
        g_streamLocks++;
    }
#endif
    return __real_pthread_mutex_lock(mutex);
}

int
__wrap_pthread_mutex_init(
    pthread_mutex_t*           mutex,
    const pthread_mutexattr_t* attributes)
{
    g_lockCount++;
    return __real_pthread_mutex_init(mutex, attributes);
}

int
__wrap_pthread_mutex_destroy(
    pthread_mutex_t* mutex)
{
    // The memory of the lock is read, so that ASan finds a lock that was freed before. A
    // worker can take a lock of the server, so none may live by now.
    (void)*(volatile char*)mutex;
    CHECK(g_creationCount < 0 || g_threadCount == g_joinCount);
    g_lockCount--;
    return __real_pthread_mutex_destroy(mutex);
}

int
__wrap_pthread_create(
    pthread_t*            thread,
    const pthread_attr_t* attributes,
    void*               (*function)(void*),
    void*                 argument)
{
    g_threadCount++;
    return __real_pthread_create(thread, attributes, function, argument);
}

int
__wrap_pthread_join(
    pthread_t thread,
    void**    result)
{
    int status = __real_pthread_join(thread, result);

    g_joinCount++;
    return status;
}

int
__wrap_epoll_create1(
    int flags)
{
    if (g_setError != 0) {
        errno = g_setError;
        return -1;
    }
    return __real_epoll_create1(flags);
}

static void
__TestLog(
    const char* format, ...)
{
    va_list arguments;

    g_logLines++;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);

    // The last line of a failed creation changes errno, as a log can.
    if (strstr(format, "invalid configuration provided") != NULL) {
        errno = __FREE_ERROR;
    }
}

// control.c also holds the client side of the control protocol. A server never calls this.
void
gracht_control_error_invocation(
    gracht_client_t* client,
    const uint32_t   messageId,
    const int        errorCode)
{
    (void)client;
    (void)messageId;
    (void)errorCode;
    CHECK(!"gracht_control_error_invocation called");
}

// The scheduler model. A job waits in a list until a case runs it.
uuid_t
usched_job_queue(
    usched_task_fn entry,
    void*          argument)
{
    g_queueCalls++;
    if (g_isQueueFailing) {
        return UUID_INVALID;
    }

    CHECK(g_jobCount < __RECV_BUFFERS);
    g_jobs[g_jobCount++] = (struct __Job) { entry, argument };
    return (uuid_t)g_jobCount;
}

static void
__RunJobs(void)
{
    for (int i = 0; i < g_jobCount; i++) {
        g_receivedMessage = g_jobs[i].Argument;
        g_jobs[i].Entry(g_jobs[i].Argument, NULL);
    }
    g_jobCount        = 0;
    g_receivedMessage = NULL;
}

// Requires that a buffer is not the next free one of a pool.
static void
__CheckInUse(
    struct gracht_buffer_pool* pool,
    void*                      buffer)
{
    void* next = gracht_buffer_pool_acquire(pool);

    CHECK(next != buffer);
    if (next != NULL) {
        CHECK(gracht_buffer_pool_release(pool, next) == 1);
    }
}

static int
__SendResult(
    struct gracht_buffer* buffer)
{
    uint16_t protocol = __gracht_read_u16(&buffer->data[MSG_INDEX_SID]);

    // The buffer is still in use here, so it must not be free yet. ASan finds the
    // read when it was allocated and freed. The others must not be on the free list.
    CHECK(protocol == __PROTOCOL || protocol == SERVICE_GRACHT_CONTROL_ID);
    memcpy(&g_sentData[0], buffer->data, sizeof(g_sentData));
    __CheckInUse(g_server->send_pool, buffer->data);

    // The request is still in use until its answer or its error event was sent.
    if (g_receivedMessage != NULL && g_server->recv_pool != NULL) {
        __CheckInUse(g_server->recv_pool, g_receivedMessage);
    }

    g_sendCalls++;
    if (g_isSendFailing) {
        errno = __SEND_ERROR;
        return -1;
    }
    return 0;
}

static int
__LinkSend(
    struct gracht_link*    link,
    struct gracht_message* context,
    struct gracht_buffer*  buffer)
{
    (void)context;
    CHECK(link == &g_link);
    return __SendResult(buffer);
}

static int
__LinkSendClient(
    struct gracht_server_client* client,
    struct gracht_buffer*        buffer,
    unsigned int                 flags)
{
    (void)flags;
    CHECK(client == &g_client);
    g_sentClient = client->handle;
    return __SendResult(buffer);
}

static int
__LinkPeek(
    struct gracht_link* link,
    uint32_t*           lengthOut,
    uint16_t*           serviceOut,
    unsigned int        flags)
{
    (void)link;
    (void)flags;
    *lengthOut  = g_receiveSize;
    *serviceOut = __gracht_read_u16(&g_receiveData[MSG_INDEX_SID]);
    return 0;
}

static int
__LinkReceive(
    struct gracht_link*    link,
    struct gracht_message* message,
    unsigned int           flags)
{
    (void)link;
    (void)flags;

    if (g_receiveError != 0) {
        errno = g_receiveError;
        return -1;
    }

    // The server gives the room of the payload in index. A link can put the message
    // behind data of its own.
    CHECK(__LINK_DATA_SIZE + g_receiveSize <= message->index);
    memset(&message->payload[0], 0xA5, __LINK_DATA_SIZE);
    memcpy(&message->payload[__LINK_DATA_SIZE], g_receiveData, g_receiveSize);
    g_receivedMessage = message;
    message->link   = __LINK_HANDLE;
    message->client = g_receiveClient;
    message->index  = __LINK_DATA_SIZE;
    message->size   = __LINK_DATA_SIZE + g_receiveSize;
    return 0;
}

static int
__LinkCreateClient(
    struct gracht_link*           link,
    struct gracht_message*        message,
    struct gracht_server_client** clientOut)
{
    (void)link;
    g_client.handle = message->client;
    *clientOut      = &g_client;
    return 0;
}

static int
__LinkDestroyClient(
    struct gracht_server_client* client,
    gracht_handle_t              setHandle)
{
    (void)client;
    (void)setHandle;
    return 0;
}

static gracht_conn_t
__LinkSetup(
    struct gracht_link* link,
    gracht_handle_t     setHandle)
{
    (void)link;
    (void)setHandle;
    return __LINK_HANDLE;
}

static void
__LinkDestroy(
    struct gracht_link* link,
    gracht_handle_t     setHandle)
{
    (void)link;
    (void)setHandle;
}

static void
__FillHeader(
    gracht_buffer_t* buffer)
{
    // Every byte is written, so that a buffer that is too small is found.
    memset(buffer->data, 0, buffer->limit);
    __gracht_write_u16(&buffer->data[MSG_INDEX_SID], __PROTOCOL);
    buffer->index = GRACHT_MESSAGE_HEADER_SIZE;
}

static void
__HandleAnswer(
    struct gracht_message* message,
    gracht_buffer_t*       input)
{
    gracht_buffer_t buffer;

    (void)input;
    CHECK(gracht_server_get_buffer(message->server, &buffer) == 0);
    __FillHeader(&buffer);
    CHECK(gracht_server_respond(message, &buffer) == 0);
    g_answers++;
}

static void
__HandleSilent(
    struct gracht_message* message,
    gracht_buffer_t*       input)
{
    (void)message;
    (void)input;
    g_answers++;
}

static gracht_protocol_function_t g_functions[] = {
    { __ACTION_ANSWER, __HandleAnswer },
    { __ACTION_SILENT, __HandleSilent }
};

static gracht_protocol_t g_protocol       = GRACHT_PROTOCOL_INIT(__PROTOCOL, "test", 2, g_functions);
static gracht_protocol_t g_streamProtocol =
    GRACHT_PROTOCOL_INIT_FLAGS(__STREAM_PROTOCOL, "stream", GRACHT_PROTOCOL_FLAG_STREAM, 2, g_functions);

static void
__GetConfiguration(
    gracht_server_configuration_t* config,
    int                            workers)
{
    gracht_server_configuration_init(config);
    gracht_server_configuration_set_num_workers(config, workers);
    gracht_server_configuration_set_max_msg_size(config, __MESSAGE_SIZE);
    gracht_server_configuration_set_stream_buffer_size(config, __MESSAGE_SIZE, __STREAM_BUFFERS);
}

// Creates a server with the link model and one client that gets every event.
static void
__StartServer(
    int workers)
{
    gracht_server_configuration_t config;
    struct gracht_message         message = { .link = __LINK_HANDLE, .client = __CLIENT };

    g_link.type                      = gracht_link_packet_based;
    g_link.ops.server.setup          = __LinkSetup;
    g_link.ops.server.destroy        = __LinkDestroy;
    g_link.ops.server.peek           = __LinkPeek;
    g_link.ops.server.recv           = __LinkReceive;
    g_link.ops.server.send           = __LinkSend;
    g_link.ops.server.create_client  = __LinkCreateClient;
    g_link.ops.server.destroy_client = __LinkDestroyClient;
    g_link.ops.server.send_client    = __LinkSendClient;

    __GetConfiguration(&config, workers);
    CHECK(gracht_server_create(&config, &g_server) == 0);
    CHECK(gracht_server_add_link(g_server, &g_link) == 0);
    CHECK(gracht_server_register_protocol(g_server, &g_protocol) == 0);
    CHECK(gracht_server_register_protocol(g_server, &g_streamProtocol) == 0);
    message.server = g_server;
    CHECK(gracht_server_register_client(&message) == 0);
    g_client.subscriptions.mode = GRACHT_SUBSCRIPTION_ALL_BUT_LISTED;
}

// Shuts the server down. Nothing may stay allocated, and its descriptor is closed.
static void
__StopServer(void)
{
    gracht_server_t* server     = g_server;
    int              descriptor = server->set_handle;

    CHECK(fcntl(descriptor, F_GETFD) != -1);
    gracht_server_request_shutdown(server);
    g_server = NULL;
    CHECK(gracht_server_handle_event(server, __LINK_HANDLE, 0) == -1);
    CHECK(g_allocationCount == 0);
    CHECK(fcntl(descriptor, F_GETFD) == -1);
}

// Requires that the pool has count different free buffers, and leaves them there.
static void
__CheckFreeBuffers(
    struct gracht_buffer_pool* pool,
    int                        count)
{
    void* buffers[__RECV_BUFFERS];

    for (int i = 0; i < count; i++) {
        buffers[i] = gracht_buffer_pool_acquire(pool);
        CHECK(buffers[i] != NULL);
        for (int j = 0; j < i; j++) {
            CHECK(buffers[i] != buffers[j]);
        }
    }
    CHECK(gracht_buffer_pool_acquire(pool) == NULL);
    for (int i = count - 1; i >= 0; i--) {
        CHECK(gracht_buffer_pool_release(pool, buffers[i]) == 1);
    }
}

static struct gracht_buffer_pool*
__OnlyStreamPool(
    struct gracht_stream_pool_registry* registry)
{
    CHECK(registry->count == 1);
    return registry->entries[0].pool;
}

// The request that an answer belongs to. A handler that answers later keeps a copy.
static struct gracht_message*
__Request(
    gracht_conn_t client,
    gracht_conn_t link)
{
    static _Alignas(16) uint8_t memory[sizeof(struct gracht_message) + GRACHT_MESSAGE_HEADER_SIZE];
    struct gracht_message*      message = (struct gracht_message*)&memory[0];

    message->server = g_server;
    message->client = client;
    message->link   = link;
    message->index  = 0;
    message->size   = GRACHT_MESSAGE_HEADER_SIZE;
    return message;
}

static int
__Respond(
    struct gracht_message* request,
    gracht_buffer_t*       buffer,
    int                    isStream)
{
    return isStream ? gracht_server_respond_stream(request, buffer) : gracht_server_respond(request, buffer);
}

static int
__AnswerClient(
    gracht_buffer_t* buffer,
    int              isStream)
{
    return __Respond(__Request(__CLIENT, __LINK_HANDLE), buffer, isStream);
}

static int
__AnswerLink(
    gracht_buffer_t* buffer,
    int              isStream)
{
    return __Respond(__Request(__OTHER_CLIENT, __LINK_HANDLE), buffer, isStream);
}

static int
__AnswerGoneLink(
    gracht_buffer_t* buffer,
    int              isStream)
{
    return __Respond(__Request(__OTHER_CLIENT, __GONE_LINK), buffer, isStream);
}

static int
__SendEventTo(
    gracht_conn_t    client,
    gracht_buffer_t* buffer,
    int              isStream)
{
    return isStream ? gracht_server_send_stream_event(g_server, client, buffer, 0) :
        gracht_server_send_event(g_server, client, buffer, 0);
}

static int
__SendEvent(
    gracht_buffer_t* buffer,
    int              isStream)
{
    return __SendEventTo(__CLIENT, buffer, isStream);
}

static int
__SendEventToOther(
    gracht_buffer_t* buffer,
    int              isStream)
{
    return __SendEventTo(__OTHER_CLIENT, buffer, isStream);
}

static int
__Broadcast(
    gracht_buffer_t* buffer,
    int              isStream)
{
    return isStream ? gracht_server_broadcast_stream_event(g_server, buffer, 0) :
        gracht_server_broadcast_event(g_server, buffer, 0);
}

#define __GOOD  GRACHT_MESSAGE_HEADER_SIZE
#define __SHORT (GRACHT_MESSAGE_HEADER_SIZE - 1)
#define __LONG  UINT32_MAX

static const struct __SendPath g_paths[] = {
    { "answer to a client",            __AnswerClient,     0, 0,       __GOOD,  0,  __OLD_ERROR },
    { "answer to a client fails",      __AnswerClient,     1, 0,       __GOOD,  -1, __SEND_ERROR },
    // The lookup of the client leaves its own errno.
    { "answer over the link",          __AnswerLink,       0, 0,       __GOOD,  0,  ENOENT },
    { "answer over the link fails",    __AnswerLink,       1, 0,       __GOOD,  -1, __SEND_ERROR },
    { "answer without a link",         __AnswerGoneLink,   0, 0,       __GOOD,  -1, ENODEV },
    { "answer with an error",          __AnswerClient,     0, ENOBUFS, __GOOD,  -1, ENOBUFS },
    { "answer without a header",       __AnswerClient,     0, 0,       __SHORT, -1, EMSGSIZE },
    { "answer past the limit",         __AnswerClient,     0, 0,       __LONG,  -1, EMSGSIZE },
    { "event",                         __SendEvent,        0, 0,       __GOOD,  0,  __OLD_ERROR },
    { "event fails",                   __SendEvent,        1, 0,       __GOOD,  -1, __SEND_ERROR },
    { "event to an unknown client",    __SendEventToOther, 0, 0,       __GOOD,  -1, ENOENT },
    { "event with an error",           __SendEvent,        0, ENOBUFS, __GOOD,  -1, ENOBUFS },
    { "event without a header",        __SendEvent,        0, 0,       __SHORT, -1, EMSGSIZE },
    { "event past the limit",          __SendEvent,        0, 0,       __LONG,  -1, EMSGSIZE },
    { "broadcast",                     __Broadcast,        0, 0,       __GOOD,  0,  __OLD_ERROR },
    { "broadcast with an error",       __Broadcast,        0, ENOBUFS, __GOOD,  -1, ENOBUFS },
    { "broadcast without a header",    __Broadcast,        0, 0,       __SHORT, -1, EMSGSIZE },
    { "broadcast past the limit",      __Broadcast,        0, 0,       __LONG,  -1, EMSGSIZE },
    // A broadcast does not report the clients it could not reach. errno is left as the send set it.
    { "broadcast to a failing client", __Broadcast,        1, 0,       __GOOD,  0,  __SEND_ERROR }
};

// Takes every buffer of the send pool.
static void
__HoldSendBuffers(
    gracht_buffer_t* buffers)
{
    int mallocCalls = g_mallocCalls;

    for (int i = 0; i < __SEND_BUFFERS; i++) {
        CHECK(gracht_server_get_buffer(g_server, &buffers[i]) == 0);
        CHECK(gracht_buffer_pool_owns(g_server->send_pool, buffers[i].data));
        __FillHeader(&buffers[i]);
    }
    CHECK(g_mallocCalls == mallocCalls);
}

// Sends one buffer over a path. It must be returned to where it came from, once.
static void
__CheckPath(
    const struct __SendPath* path,
    enum __BufferKind        kind)
{
    gracht_buffer_t held[__SEND_BUFFERS];
    gracht_buffer_t buffer;
    int             allocations = g_allocationCount;
    int             freeCalls;
    int             sendCalls;
    int             streamLocks;

    printf("path: %s, buffer %i\n", path->Name, kind);
    if (kind == __BUFFER_ALLOCATED) {
        __HoldSendBuffers(held);
    }
    if (kind == __BUFFER_STREAM) {
        CHECK(gracht_server_get_stream_buffer(g_server, &buffer) == 0);
        allocations = g_allocationCount;
    } else {
        CHECK(gracht_server_get_buffer(g_server, &buffer) == 0);
    }
    CHECK(gracht_buffer_pool_owns(g_server->send_pool, buffer.data) == (kind == __BUFFER_POOL));

    __FillHeader(&buffer);
    buffer.index    = path->Index;
    buffer.error    = path->BufferError;
    g_isSendFailing = path->IsFailedByLink;
    g_watchedMemory = buffer.data;
    g_watchedFrees  = 0;
    freeCalls       = g_freeCalls;
    sendCalls       = g_sendCalls;
    streamLocks     = g_streamLocks;
    errno           = __OLD_ERROR;
    CHECK(path->Send(&buffer, kind == __BUFFER_STREAM) == path->Status);
    CHECK(errno == path->Error);
    CHECK(g_sendCalls - sendCalls == (path->Status == 0 || path->IsFailedByLink));
    CHECK(g_streamLocks - streamLocks == (kind == __BUFFER_STREAM));
    CHECK(g_watchedFrees == (kind == __BUFFER_ALLOCATED));
    CHECK(g_freeCalls - freeCalls == g_watchedFrees);
    g_watchedMemory = NULL;
    g_isSendFailing = 0;

    if (kind == __BUFFER_ALLOCATED) {
        for (int i = 0; i < __SEND_BUFFERS; i++) {
            CHECK(__AnswerClient(&held[i], 0) == 0);
        }
    }
    __CheckFreeBuffers(g_server->send_pool, __SEND_BUFFERS);
    if (kind == __BUFFER_STREAM) {
        __CheckFreeBuffers(__OnlyStreamPool(&g_server->stream_send_pools), __STREAM_BUFFERS);
    }
    CHECK(g_allocationCount == allocations);
    CHECK(g_logLines == 0);
}

// Every way through a send, with a buffer of each kind.
static void
__TestPaths(void)
{
    __StartServer(__WORKERS);
    for (size_t i = 0; i < sizeof(g_paths) / sizeof(g_paths[0]); i++) {
        __CheckPath(&g_paths[i], __BUFFER_POOL);
        __CheckPath(&g_paths[i], __BUFFER_ALLOCATED);
        __CheckPath(&g_paths[i], __BUFFER_STREAM);
    }
    __StopServer();
}

// Nine buffers are in use at once. The ninth is allocated, and has the same size.
static void
__TestNinthBuffer(void)
{
    gracht_buffer_t buffers[__SEND_BUFFERS + 1];
    int             allocations;

    __StartServer(__WORKERS);
    allocations = g_allocationCount;
    for (int i = 0; i <= __SEND_BUFFERS; i++) {
        memset(&buffers[i], 0xA5, sizeof(buffers[i]));
        CHECK(gracht_server_get_buffer(g_server, &buffers[i]) == 0);
        CHECK(buffers[i].index == 0);
        CHECK(buffers[i].limit == __MESSAGE_SIZE + 512);
        CHECK(buffers[i].error == 0);
        CHECK(g_allocationCount == allocations + (i == __SEND_BUFFERS));
        memset(buffers[i].data, i + 1, buffers[i].limit);
    }
    for (int i = 0; i <= __SEND_BUFFERS; i++) {
        for (uint32_t j = 0; j < buffers[i].limit; j++) {
            CHECK(buffers[i].data[j] == i + 1);
        }
    }

    g_watchedMemory = buffers[__SEND_BUFFERS].data;
    for (int i = 0; i <= __SEND_BUFFERS; i++) {
        const struct __SendPath* path = &g_paths[i * 2];

        __FillHeader(&buffers[i]);
        buffers[i].index = path->Index;
        buffers[i].error = path->BufferError;
        g_isSendFailing  = path->IsFailedByLink;
        CHECK(path->Send(&buffers[i], 0) == path->Status);
    }
    CHECK(g_watchedFrees == 1);
    CHECK(g_allocationCount == allocations);
    __CheckFreeBuffers(g_server->send_pool, __SEND_BUFFERS);
    __StopServer();
}

// Without memory for a ninth buffer the call fails, and the others stay good.
static void
__TestNoNinthBuffer(void)
{
    gracht_buffer_t held[__SEND_BUFFERS];
    gracht_buffer_t buffer;

    __StartServer(__WORKERS);
    __HoldSendBuffers(held);
    g_allocationsLeft = 0;
    errno             = 0;
    CHECK(gracht_server_get_buffer(g_server, &buffer) == -1 && errno == ENOMEM);
    for (int i = 0; i < __SEND_BUFFERS; i++) {
        CHECK(__AnswerClient(&held[i], 0) == 0);
    }
    __CheckFreeBuffers(g_server->send_pool, __SEND_BUFFERS);
    __StopServer();
}

// An address inside a send buffer is logged. It is not freed and not returned.
static void
__TestInsideBuffer(void)
{
    gracht_buffer_t buffer;
    gracht_buffer_t inside;
    int             freeCalls;

    __StartServer(__WORKERS);
    CHECK(gracht_server_get_buffer(g_server, &buffer) == 0);
    inside        = buffer;
    inside.data  += 64;
    inside.limit -= 64;
    __FillHeader(&inside);
    freeCalls     = g_freeCalls;
    errno         = __OLD_ERROR;
    CHECK(__AnswerClient(&inside, 0) == 0);
    CHECK(errno == __OLD_ERROR);
    CHECK(g_logLines == 1);
    CHECK(g_freeCalls == freeCalls);
    __CheckFreeBuffers(g_server->send_pool, __SEND_BUFFERS - 1);
    __FillHeader(&buffer);
    CHECK(__AnswerClient(&buffer, 0) == 0);
    __CheckFreeBuffers(g_server->send_pool, __SEND_BUFFERS);
    __StopServer();
}

// Puts a request with length bytes in the link and lets the server handle it.
static int
__Receive(
    uint16_t protocol,
    uint8_t  action,
    uint32_t length)
{
    int status;

    memset(g_receiveData, 0, sizeof(g_receiveData));
    __gracht_write_u32(&g_receiveData[MSG_INDEX_ID], ++g_requestId);
    __gracht_write_u32(&g_receiveData[MSG_INDEX_LEN], length);
    __gracht_write_u16(&g_receiveData[MSG_INDEX_SID], protocol);
    g_receiveData[MSG_INDEX_AID] = action;
    g_receiveSize                = length;
    status                       = gracht_server_handle_event(g_server, __LINK_HANDLE, GRACHT_AIO_EVENT_IN);
    __RunJobs();
    return status;
}

// Lets the server handle one message, and requires how often it takes the lock of the
// stream pools. A stream message takes it once for its buffer and once to return it.
static void
__CheckMessage(
    uint16_t protocol,
    uint8_t  action,
    uint32_t length,
    int      answers,
    int      locks)
{
    int streamLocks = g_streamLocks;
    int answersNow  = g_answers;

    CHECK(__Receive(protocol, action, length) == 0);
    CHECK(g_answers - answersNow == answers);
    CHECK(g_streamLocks - streamLocks == locks);
}

// Requires that every buffer of a server with workers is free.
static void
__CheckWorkerServer(void)
{
    __CheckFreeBuffers(g_server->recv_pool, __RECV_BUFFERS);
    __CheckFreeBuffers(g_server->send_pool, __SEND_BUFFERS);
    if (g_server->stream_recv_pools.count != 0) {
        __CheckFreeBuffers(__OnlyStreamPool(&g_server->stream_recv_pools), __STREAM_BUFFERS);
    }
}

// A server with workers takes the lock of the stream pools for stream messages only.
static void
__TestWorkerMessages(void)
{
    int allocations;
    int mallocCalls;
    int freeCalls;

    __StartServer(__WORKERS);
    allocations = g_allocationCount;
    mallocCalls = g_mallocCalls;
    freeCalls   = g_freeCalls;

    // More messages than buffers, so that a lost one is found. No message needs an
    // allocation.
    for (int i = 0; i < __RECV_BUFFERS + 1; i++) {
        __CheckMessage(__PROTOCOL, __ACTION_ANSWER, GRACHT_MESSAGE_HEADER_SIZE, 1, 0);
        __CheckMessage(__PROTOCOL, __ACTION_SILENT, __MESSAGE_SIZE, 1, 0);
    }

    // A message without a header goes to no worker, and one for the control protocol
    // is handled at once. The protocol of an empty message is 0.
    __CheckMessage(__PROTOCOL, __ACTION_SILENT, GRACHT_MESSAGE_HEADER_SIZE - 1, 0, 0);
    __CheckMessage(0, SERVICE_GRACHT_CONTROL_UNSUBSCRIBE_ID, GRACHT_MESSAGE_HEADER_SIZE + 2, 0, 0);
    __CheckWorkerServer();

    // The receive of a normal message fails.
    g_streamLocks  = 0;
    g_receiveError = ENODATA;
    CHECK(__Receive(__PROTOCOL, __ACTION_SILENT, GRACHT_MESSAGE_HEADER_SIZE) == -1 && errno == ENODATA);
    CHECK(g_streamLocks == 0);
    g_receiveError = 0;
    CHECK(g_allocationCount == allocations && g_freeCalls == freeCalls && g_mallocCalls == mallocCalls);
    __CheckWorkerServer();

    // Stream messages, one that is received and one that is not.
    for (int i = 0; i < __STREAM_BUFFERS + 1; i++) {
        __CheckMessage(__STREAM_PROTOCOL, __ACTION_ANSWER, __MESSAGE_SIZE, 1, 2);
        g_streamLocks  = 0;
        g_receiveError = ENODATA;
        CHECK(__Receive(__STREAM_PROTOCOL, __ACTION_SILENT, __MESSAGE_SIZE) == -1 && errno == ENODATA);
        CHECK(g_streamLocks == 2);
        g_receiveError = 0;
    }
    __CheckWorkerServer();
    CHECK(g_freeCalls == freeCalls);
    CHECK(g_logLines == 0);
    __StopServer();
}

// Every receive buffer waits for a worker. The next message has no room until then.
static void
__TestFullReceivePool(void)
{
    __StartServer(__WORKERS);
    g_receiveSize = GRACHT_MESSAGE_HEADER_SIZE;
    memset(g_receiveData, 0, sizeof(g_receiveData));
    __gracht_write_u32(&g_receiveData[MSG_INDEX_LEN], GRACHT_MESSAGE_HEADER_SIZE);
    __gracht_write_u16(&g_receiveData[MSG_INDEX_SID], __PROTOCOL);
    g_receiveData[MSG_INDEX_AID] = __ACTION_ANSWER;
    for (int i = 0; i < __RECV_BUFFERS; i++) {
        CHECK(gracht_server_handle_event(g_server, __LINK_HANDLE, GRACHT_AIO_EVENT_IN) == 0);
    }
    CHECK(gracht_server_handle_event(g_server, __LINK_HANDLE, GRACHT_AIO_EVENT_IN) == -1 && errno == ENOMEM);
    __RunJobs();
    CHECK(g_answers == __RECV_BUFFERS);
    CHECK(g_streamLocks == 0);
    __CheckWorkerServer();
    __StopServer();
}

// A server without workers has one receive buffer, which belongs to no pool.
static void
__TestSingleMessages(void)
{
    int freeCalls;

    __StartServer(0);
    CHECK(g_server->recv_pool == NULL && g_server->recv_buffer != NULL);
    freeCalls = g_freeCalls;
    server_cleanup_message(g_server, g_server->recv_buffer);
    CHECK(g_streamLocks == 0);
    for (int i = 0; i < 3; i++) {
        __CheckMessage(__PROTOCOL, __ACTION_ANSWER, GRACHT_MESSAGE_HEADER_SIZE, 1, 0);
        g_receiveError = ENODATA;
        CHECK(__Receive(__PROTOCOL, __ACTION_SILENT, GRACHT_MESSAGE_HEADER_SIZE) == -1);
        CHECK(g_streamLocks == 0);
        g_receiveError = 0;
    }
    for (int i = 0; i < __STREAM_BUFFERS + 1; i++) {
        __CheckMessage(__STREAM_PROTOCOL, __ACTION_SILENT, __MESSAGE_SIZE, 1, 2);
        g_receiveError = ENODATA;
        CHECK(__Receive(__STREAM_PROTOCOL, __ACTION_SILENT, __MESSAGE_SIZE) == -1);
        g_receiveError = 0;
        g_streamLocks  = 0;
    }
    __CheckFreeBuffers(__OnlyStreamPool(&g_server->stream_recv_pools), __STREAM_BUFFERS);
    CHECK(g_freeCalls == freeCalls);
    CHECK(g_logLines == 0);
    __StopServer();
}

// A message of nobody is logged, and is neither freed nor put into a pool.
static void
__TestForeignMessage(void)
{
    static struct gracht_message message;
    int                          freeCalls;

    for (int workers = 0; workers <= __WORKERS; workers += __WORKERS) {
        __StartServer(workers);
        freeCalls  = g_freeCalls;
        g_logLines = 0;
        server_cleanup_message(g_server, &message);
        CHECK(g_logLines == 1);
        server_cleanup_message(g_server, NULL);
        server_cleanup_message(NULL, &message);
        CHECK(g_logLines == 1);
        CHECK(g_freeCalls == freeCalls);
        if (workers != 0) {
            __CheckWorkerServer();
        }
        __StopServer();
    }
}

// No job can be queued. The client gets one error event for its request, and the
// message goes back to its pool.
static void
__CheckFailedJob(
    uint16_t protocol,
    int      errorLines)
{
    int answers    = g_answers;
    int sendCalls  = g_sendCalls;
    int queueCalls = g_queueCalls;
    int logLines   = g_logLines;

    memset(&g_sentData[0], 0, sizeof(g_sentData));
    CHECK(__Receive(protocol, __ACTION_ANSWER, __MESSAGE_SIZE) == 0);
    CHECK(g_queueCalls == queueCalls + 1);
    CHECK(g_answers == answers);
    CHECK(g_logLines == logLines + errorLines);
    if (g_receiveClient != __CLIENT) {
        CHECK(g_sendCalls == sendCalls);
        return;
    }

    CHECK(g_sendCalls == sendCalls + 1);
    CHECK(g_sentClient == __CLIENT);
    CHECK(__gracht_read_u16(&g_sentData[MSG_INDEX_SID]) == SERVICE_GRACHT_CONTROL_ID);
    CHECK(g_sentData[MSG_INDEX_AID] == SERVICE_GRACHT_CONTROL_EVENT_ERROR_ID);
    CHECK(g_sentData[MSG_INDEX_FLG] == MESSAGE_FLAG_EVENT);
    CHECK(__gracht_read_u32(&g_sentData[GRACHT_MESSAGE_HEADER_SIZE]) == g_requestId);
    CHECK(__gracht_read_u32(&g_sentData[GRACHT_MESSAGE_HEADER_SIZE + 4]) == ENOMEM);
}

static void
__TestFailedJobs(void)
{
    int mallocCalls;

    __StartServer(__WORKERS);
    mallocCalls      = g_mallocCalls;
    g_isQueueFailing = 1;
    g_receiveClient  = __CLIENT;
    for (int i = 0; i < __RECV_BUFFERS + 1; i++) {
        __CheckFailedJob(__PROTOCOL, 1);
    }
    CHECK(g_mallocCalls == mallocCalls);
    CHECK(g_streamLocks == 0);
    __CheckWorkerServer();
    for (int i = 0; i < __STREAM_BUFFERS + 1; i++) {
        __CheckFailedJob(__STREAM_PROTOCOL, 1);
    }
    __CheckWorkerServer();

    // The event does not reach the client. That is a second line, and the message
    // still goes back.
    g_isSendFailing = 1;
    __CheckFailedJob(__PROTOCOL, 2);
    g_isSendFailing = 0;
    g_receiveClient = __OTHER_CLIENT;
    __CheckFailedJob(__PROTOCOL, 2);
    __CheckWorkerServer();

    // The next message is handled again.
    g_isQueueFailing = 0;
    __CheckMessage(__PROTOCOL, __ACTION_ANSWER, GRACHT_MESSAGE_HEADER_SIZE, 1, 0);
    __CheckWorkerServer();
    __StopServer();
}

// What each function answers when the server does not run any more.
static void
__CheckRefused(void)
{
    static gracht_protocol_t protocol = GRACHT_PROTOCOL_INIT(9, "other", 2, g_functions);
    intptr_t                 state    = atomic_load(&g_server->state);

    errno = 0;
    gracht_server_request_shutdown(g_server);
    CHECK(errno == EPERM);
    errno = 0;
    CHECK(gracht_server_add_link(g_server, &g_link) == -1 && errno == EPERM);
    errno = 0;
    CHECK(gracht_server_register_protocol(g_server, &protocol) == -1 && errno == EPERM);
    errno = 0;
    gracht_server_unregister_protocol(g_server, &g_protocol);
    CHECK(errno == EPERM);
    errno = 0;
    CHECK(gracht_server_get_aio_handle(g_server) == GRACHT_HANDLE_INVALID && errno == EPERM);
    errno = 0;
    CHECK(gracht_server_main_loop(g_server) == -1 && errno == EPERM);
    CHECK(atomic_load(&g_server->state) == state);
}

static void
__TestStates(void)
{
    __StartServer(__WORKERS);
    CHECK(atomic_load(&g_server->state) == RUNNING);
    CHECK(gracht_server_get_aio_handle(g_server) == g_server->set_handle);
    CHECK(gracht_server_handle_event(g_server, __GONE_LINK, 0) == 0);

    errno = __OLD_ERROR;
    gracht_server_request_shutdown(g_server);
    CHECK(errno == __OLD_ERROR);
    CHECK(atomic_load(&g_server->state) == SHUTDOWN_REQUESTED);
    __CheckRefused();

    // The server is shut down by somebody else and not freed yet.
    atomic_store(&g_server->state, SHUTDOWN);
    __CheckRefused();
    errno = 0;
    CHECK(gracht_server_handle_event(g_server, __GONE_LINK, 0) == -1 && errno == EPIPE);
    errno = 0;
    CHECK(gracht_server_shutdown(g_server) == -1 && errno == EALREADY);
    CHECK(atomic_load(&g_server->state) == SHUTDOWN);

    // The first event after the request shuts the server down.
    atomic_store(&g_server->state, RUNNING);
    __StopServer();
}

static int g_gapErrno;

static void
__RequestInGap(void)
{
    errno = 0;
    gracht_server_request_shutdown(g_server);
    g_gapErrno = errno;
}

static void
__ShutdownInGap(void)
{
    atomic_store(&g_server->state, SHUTDOWN);
}

// Another thread changes the state between the look at it and the change.
static void
__TestStateGaps(void)
{
    // Only one of two requests succeeds.
    __StartServer(__WORKERS);
    g_gap = __RequestInGap;
    errno = 0;
    gracht_server_request_shutdown(g_server);
    CHECK(g_gap == NULL);
    CHECK((errno == EPERM) + (g_gapErrno == EPERM) == 1);
    CHECK(atomic_load(&g_server->state) == SHUTDOWN_REQUESTED);

    // A request does not bring back a server that was shut down.
    atomic_store(&g_server->state, RUNNING);
    g_gap = __ShutdownInGap;
    errno = 0;
    gracht_server_request_shutdown(g_server);
    CHECK(g_gap == NULL);
    CHECK(errno == EPERM);
    CHECK(atomic_load(&g_server->state) == SHUTDOWN);

    // Only one of two shutdowns frees the server.
    atomic_store(&g_server->state, SHUTDOWN_REQUESTED);
    g_gap = __ShutdownInGap;
    errno = 0;
    CHECK(gracht_server_shutdown(g_server) == -1 && errno == EALREADY);
    CHECK(g_gap == NULL);
    CHECK(gracht_server_handle_event(g_server, __GONE_LINK, 0) == -1);

    // The same for the event that finds the request.
    atomic_store(&g_server->state, SHUTDOWN_REQUESTED);
    g_gap = __ShutdownInGap;
    errno = 0;
    CHECK(gracht_server_handle_event(g_server, __GONE_LINK, 0) == -1 && errno == EPIPE);
    CHECK(g_gap == NULL);
    CHECK(atomic_load(&g_server->state) == SHUTDOWN);
    atomic_store(&g_server->state, RUNNING);
    __StopServer();
}

static void
__RequestNow(void)
{
    gracht_server_request_shutdown(g_server);
}

static int       g_wakePipe[2];
static pthread_t g_requestThread;

// Requests the shutdown, and then wakes the main loop. The server can be gone after
// the write.
static void*
__RequestThread(
    void* argument)
{
    gracht_server_request_shutdown(argument);
    CHECK(write(g_wakePipe[1], "", 1) == 1);
    return NULL;
}

// A handler can request the shutdown on the thread of the main loop. No event follows
// then, so the loop must end without looking for one.
static void
__TestMainLoopEnds(void)
{
    struct epoll_event event = { .events = EPOLLIN };
    int                reads;

    // This event is ready, so that a loop that looks for one does not hang here.
    CHECK(pipe(g_wakePipe) == 0);
    CHECK(write(g_wakePipe[1], "", 1) == 1);
    event.data.fd = g_wakePipe[0];
    __StartServer(__WORKERS);
    CHECK(epoll_ctl(g_server->set_handle, EPOLL_CTL_ADD, g_wakePipe[0], &event) == 0);
    g_gap = __RequestNow;
    reads = g_stateReads;
    CHECK(gracht_server_main_loop(g_server) == 0);
    g_server = NULL;
    CHECK(g_stateReads == reads + 2);
    CHECK(g_allocationCount == 0);
}

static void
__StartRequestThread(void)
{
    CHECK(pthread_create(&g_requestThread, NULL, __RequestThread, g_server) == 0);
}

// One thread requests the shutdown while another one handles events. The thread starts
// after the first look at the state, as the main loop refuses to start after a request.
static void
__TestThreads(void)
{
    struct epoll_event event = { .events = EPOLLIN };
    gracht_server_t*   server;

    CHECK(pipe(g_wakePipe) == 0);
    for (int i = 0; i < __SHUTDOWN_ROUNDS; i++) {
        char byte;

        __StartServer(__WORKERS);
        server = g_server;
        if (i % 2 == 0) {
            event.data.fd = g_wakePipe[0];
            CHECK(epoll_ctl(server->set_handle, EPOLL_CTL_ADD, g_wakePipe[0], &event) == 0);
        }
        g_gap = __StartRequestThread;
        if (i % 2 == 0) {
            CHECK(gracht_server_main_loop(server) == 0);
        } else {
            while (gracht_server_handle_event(server, __GONE_LINK, 0) == 0) { }
            CHECK(errno == EPIPE);
        }
        CHECK(pthread_join(g_requestThread, NULL) == 0);
        CHECK(read(g_wakePipe[0], &byte, 1) == 1);
        g_server = NULL;
        CHECK(g_allocationCount == 0);
    }
}

// Requires that a creation fails with the errno of the step that failed, and that nothing
// is left of the server.
static void
__CheckCreateFails(
    int workers,
    int messageSize,
    int error)
{
    static char                   untouched;
    gracht_server_configuration_t config;
    gracht_server_t*              server = (gracht_server_t*)&untouched;
    int                           descriptor;

    // The lowest free descriptor shows whether the event set stayed open.
    descriptor = dup(0);
    CHECK(descriptor != -1);
    close(descriptor);

    printf("workers %i, message size %i, allocations %i\n", workers, messageSize, g_allocationsLeft);
    __GetConfiguration(&config, workers);
    gracht_server_configuration_set_max_msg_size(&config, messageSize);
    g_threadCount   = 0;
    g_joinCount     = 0;
    g_creationCount = 0;
    errno           = 0;
    CHECK(gracht_server_create(&config, &server) == -1);
    CHECK(errno == error);
    CHECK(server == (gracht_server_t*)&untouched);
    CHECK(g_allocationsLeft == -1);
    CHECK(g_allocationCount == 0);
    CHECK(g_threadCount == g_joinCount);
    CHECK(g_lockCount == 0);
    CHECK(fcntl(descriptor, F_GETFD) == -1);
    g_creationCount = -1;
    memset(&g_creationMemory[0], 0, sizeof(g_creationMemory));
}

// Each allocation of a creation fails once. The server, the send pool with its buffers and
// its links, the worker pool, and then the receive pool. Without workers the receive buffer
// takes the place of the last two.
static void
__TestCreateWithoutMemory(void)
{
#ifdef HOST_WORKERS
    // The worker pool has its record, its threads, its queue, and a record for each thread.
    // A thread that cannot be made gives EAGAIN.
    const int poolAllocations = 3 + __WORKERS;
#else
    const int poolAllocations = 1;
#endif

    for (int i = 0; i < 5; i++) {
        g_allocationsLeft = i;
        __CheckCreateFails(0, __MESSAGE_SIZE, ENOMEM);
    }
    for (int i = 0; i < 4 + poolAllocations + 3; i++) {
        // It is known that the worker pool of the host build sets errno before it frees what
        // it has made, when its second or its third allocation fails.
        g_isErrnoKept     = poolAllocations > 1 && (i == 5 || i == 6);
        g_allocationsLeft = i;
        if (poolAllocations == 1 && i == 4) {
            // It is known that dispatch_vali.c sets no errno when it has no memory.
            __CheckCreateFails(__WORKERS, __MESSAGE_SIZE, 0);
        } else if (i >= 4 + 3 && i < 4 + poolAllocations) {
            __CheckCreateFails(__WORKERS, __MESSAGE_SIZE, EAGAIN);
        } else {
            __CheckCreateFails(__WORKERS, __MESSAGE_SIZE, ENOMEM);
        }
    }

    // One allocation more is enough, so the numbers above cover all of them. The hash
    // tables come after the steps that can fail.
    __StartServer(__WORKERS);
    __StopServer();
    CHECK(g_lockCount == 0);
    CHECK(g_threadCount == g_joinCount);
}

// The other ways a creation can fail.
static void
__TestCreateFails(void)
{
    // There is no event set.
    g_setError = EMFILE;
    __CheckCreateFails(0, __MESSAGE_SIZE, EMFILE);
    __CheckCreateFails(__WORKERS, __MESSAGE_SIZE, EMFILE);
    g_setError = 0;

    // The buffers of the send pool do not fit in 32 bits.
    __CheckCreateFails(__WORKERS, 1 << 29, EOVERFLOW);

    // Those of the send pool do, and those of the receive pool do not. The workers run by
    // then.
    __CheckCreateFails(__WORKERS, 1 << 26, EOVERFLOW);
#ifdef HOST_WORKERS
    CHECK(g_threadCount == __WORKERS);
#endif
}

// A descriptor of the caller stays open when the creation fails.
static void
__TestCreateKeepsDescriptor(void)
{
    gracht_server_configuration_t config;
    gracht_server_t*              server     = NULL;
    int                           descriptor = dup(0);

    __GetConfiguration(&config, 0);
    gracht_server_configuration_set_aio_descriptor(&config, descriptor);
    g_allocationsLeft = 1;
    CHECK(gracht_server_create(&config, &server) == -1);
    CHECK(errno == ENOMEM);
    CHECK(server == NULL);
    CHECK(fcntl(descriptor, F_GETFD) != -1);
}

static const struct __Case g_cases[] = {
#ifndef HOST_WORKERS
    { "ninth-buffer",          __TestNinthBuffer },
    { "no-ninth-buffer",       __TestNoNinthBuffer },
    { "paths",                 __TestPaths },
    { "inside-buffer",         __TestInsideBuffer },
    { "worker-messages",       __TestWorkerMessages },
    { "full-receive-pool",     __TestFullReceivePool },
    { "single-messages",       __TestSingleMessages },
    { "foreign-message",       __TestForeignMessage },
    { "failed-jobs",           __TestFailedJobs },
    { "states",                __TestStates },
    { "state-gaps",            __TestStateGaps },
    { "main-loop-ends",        __TestMainLoopEnds },
    { "threads",               __TestThreads },
#endif
    { "create-without-memory", __TestCreateWithoutMemory },
    { "create-fails",          __TestCreateFails },
    { "create-descriptor",     __TestCreateKeepsDescriptor }
};

int
main(
    int    argc,
    char** argv)
{
    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            g_cases[i].Run();
            return 0;
        }
    }
    return argc < 2 ? 0 : 2;
}
