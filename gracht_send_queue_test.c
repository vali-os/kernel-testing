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
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * The send queues of the Vali link of Gracht
 * (librt/libgracht/runtime/link/vali-ipc/queue.c). The link, the client, the
 * server and the generated code of testing/target/ringfull/ringfull.gr are the
 * real ones. The rings of the kernel, the clock, the jobs and the mutex below
 * them are models. A job is a thread that starts when the case says so. The
 * clock only moves when the case moves it.
 */

#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(value) do { if (!(value)) { printf("line %d: %s\n", __LINE__, #value); fflush(NULL); _exit(1); } } while (0)

static void* TestMalloc(size_t size);

// The file under test, so the cases can look at its table.
#ifndef QUEUE_SOURCE
#define QUEUE_SOURCE "../librt/libgracht/runtime/link/vali-ipc/queue.c"
#endif
#define malloc TestMalloc
#include QUEUE_SOURCE
#undef malloc

#include <internal/_utils.h>
#include <ioset.h>
#include <ipcontext.h>
#include <test_ringfull_service_client.h>
#include <test_ringfull_service_server.h>

// A ring of 16 KiB holds this many bytes. Each message costs 24 bytes on top of
// its own: 8 for its length and 16 for the context that the kernel adds.
#define RING_BYTES    16344
#define RING_OVERHEAD 24

// A message with one number takes 40 bytes in the ring, and 32 in a queue.
#define NUMBER_LENGTH   (GRACHT_MESSAGE_HEADER_SIZE + 4)
#define RING_CAPACITY   (RING_BYTES / (NUMBER_LENGTH + RING_OVERHEAD))
#define QUEUED_SIZE(length) (16 + (length))

#define MAX_RINGS     100
#define MAX_JOBS      64
#define MAX_REQUESTS  4000
#define SET_IOD       999
#define FIRST_IOD     10
#define FIRST_ID      5000
#define SECOND_NS     1000000000LL

struct Packet {
    struct Packet* Next;
    uuid_t         Sender;
    uint32_t       Length;
    char           Data[];
};

struct Ring {
    bool           Open;
    size_t         Used;
    struct Packet* First;
    struct Packet* Last;
};

struct PendingJob {
    usched_task_fn Entry;
    void*          Argument;
};

// g_kernelLock guards the rings, the clock and the jobs.
static pthread_mutex_t   g_kernelLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_kernelChanged = PTHREAD_COND_INITIALIZER;
static struct Ring       g_rings[MAX_RINGS];
static int               g_ringCount;
static int64_t           g_now = 1000 * SECOND_NS;
static int               g_waitingSenders;
static struct PendingJob g_pendingJobs[MAX_JOBS];
static int               g_pendingCount;
static int               g_runningJobs;
static bool              g_startJobsAtOnce;

static atomic_uint g_clockReads;
static atomic_uint g_lockCalls;
static atomic_uint g_sends;
static atomic_uint g_deadlineSends;
static atomic_int  g_failAllocations;
static bool        g_failJobs;
static void      (*g_whenJobFails)(void);

// The log lines, by what they are about.
static atomic_uint g_slowLines;
static atomic_uint g_endLines;
static atomic_uint g_noQueueLines;
static atomic_uint g_threadLines;
static atomic_uint g_otherLines;
static char        g_lastEndLine[256];
static pthread_mutex_t g_logLock = PTHREAD_MUTEX_INITIALIZER;

static OSAsyncContext_t                      g_mainContext;
static _Thread_local struct thread_storage   t_storage;
static _Thread_local int                     t_locksHeld;

struct thread_storage* __tls_current(void) { return &t_storage; }

static void*
TestMalloc(size_t size)
{
    CHECK(t_locksHeld == 0);
    if (atomic_load(&g_failAllocations) > 0) {
        atomic_fetch_sub(&g_failAllocations, 1);
        return NULL;
    }
    return malloc(size);
}

oserr_t
MutexLock(Mutex_t* mutex)
{
    int expected = 0;

    CHECK(t_locksHeld == 0);
    atomic_fetch_add(&g_lockCalls, 1);
    while (!atomic_compare_exchange_weak(&mutex->Value, &expected, 1)) {
        expected = 0;
        usleep(1);
    }
    t_locksHeld++;
    return OS_EOK;
}

oserr_t
MutexUnlock(Mutex_t* mutex)
{
    CHECK(t_locksHeld == 1);
    t_locksHeld--;
    atomic_store(&mutex->Value, 0);
    return OS_EOK;
}

void
TestLog(const char* format, ...)
{
    char    line[256];
    va_list args;

    CHECK(t_locksHeld == 0);
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    printf("log: %s\n", line);
    if (strstr(line, "does not read its messages")) {
        atomic_fetch_add(&g_slowLines, 1);
    } else if (strstr(line, "the queue for receiver")) {
        atomic_fetch_add(&g_endLines, 1);
        pthread_mutex_lock(&g_logLock);
        memcpy(g_lastEndLine, line, sizeof(line));
        pthread_mutex_unlock(&g_logLock);
    } else if (strstr(line, "no queue is free")) {
        atomic_fetch_add(&g_noQueueLines, 1);
    } else if (strstr(line, "a thread without a job")) {
        atomic_fetch_add(&g_threadLines, 1);
    } else {
        atomic_fetch_add(&g_otherLines, 1);
    }
}

oserr_t
OSGetTime(enum OSTimeSource source, OSTimestamp_t* time)
{
    CHECK(source == OSTimeSource_MONOTONIC && t_locksHeld == 0);
    atomic_fetch_add(&g_clockReads, 1);
    pthread_mutex_lock(&g_kernelLock);
    time->Seconds = g_now / SECOND_NS;
    time->Nanoseconds = g_now % SECOND_NS;
    pthread_mutex_unlock(&g_kernelLock);
    return OS_EOK;
}

uuid_t usched_notification_handle(void) { return 1; }

static struct Ring*
__FindRing(uuid_t id)
{
    if (id < FIRST_ID || id >= (uuid_t)(FIRST_ID + g_ringCount) || !g_rings[id - FIRST_ID].Open) {
        return NULL;
    }
    return &g_rings[id - FIRST_ID];
}

// The send system call with IPCContextSend of libos around it, by the rules of
// N4: without a deadline a full ring is OS_EBUSY, and nothing waits.
oserr_t
IPCContextSend(OSHandle_t* handle, IPCAddress_t* address, const void* data, unsigned int length,
               OSTimestamp_t* deadline, OSAsyncContext_t* asyncContext)
{
    struct Packet* packet;
    struct Ring*   ring;
    size_t         size = length + RING_OVERHEAD;
    int64_t        until = 0;
    oserr_t        oserr;

    CHECK(t_locksHeld == 0);
    CHECK(address->Type == IPC_ADDRESS_HANDLE);
    CHECK(asyncContext == t_storage.async_context);
    CHECK(__gracht_read_u32((const char*)data + MSG_INDEX_LEN) == length);
    atomic_fetch_add(&g_sends, 1);
    if (deadline != NULL) {
        atomic_fetch_add(&g_deadlineSends, 1);
        until = deadline->Seconds * SECOND_NS + deadline->Nanoseconds;
    }

    pthread_mutex_lock(&g_kernelLock);
    for (;;) {
        ring = __FindRing(address->Data.GlobalHandleID);
        if (__FindRing(handle->ID) == NULL || ring == NULL) {
            oserr = OS_EINCOMPLETE;
            break;
        }
        if (ring->Used + size <= RING_BYTES) {
            packet = malloc(sizeof(struct Packet) + length);
            CHECK(packet != NULL);
            packet->Next = NULL;
            packet->Sender = handle->ID;
            packet->Length = length;
            memcpy(packet->Data, data, length);
            if (ring->Last != NULL) {
                ring->Last->Next = packet;
            } else {
                ring->First = packet;
            }
            ring->Last = packet;
            ring->Used += size;
            pthread_cond_broadcast(&g_kernelChanged);
            oserr = OS_EOK;
            break;
        }
        if (deadline == NULL) {
            oserr = OS_EBUSY;
            break;
        }
        if (size > RING_BYTES) {
            oserr = OS_EINCOMPLETE;
            break;
        }
        if (g_now >= until) {
            oserr = OS_ETIMEOUT;
            break;
        }
        g_waitingSenders++;
        pthread_cond_broadcast(&g_kernelChanged);
        pthread_cond_wait(&g_kernelChanged, &g_kernelLock);
        g_waitingSenders--;
    }
    pthread_mutex_unlock(&g_kernelLock);
    return oserr;
}

int
ipsend(int iod, IPCAddress_t* address, const void* data, unsigned int length, const struct timespec* deadline)
{
    OSHandle_t handle = { .ID = GetNativeHandle(iod) };

    CHECK(deadline == NULL);
    return OsErrToErrNo(IPCContextSend(&handle, address, data, length, NULL, t_storage.async_context));
}

int
ipcontext(unsigned int length, IPCAddress_t* address)
{
    int iod;
    (void)address;

    CHECK(length == 0x4000 && g_ringCount < MAX_RINGS);
    pthread_mutex_lock(&g_kernelLock);
    iod = FIRST_IOD + g_ringCount;
    g_rings[g_ringCount++].Open = true;
    pthread_mutex_unlock(&g_kernelLock);
    return iod;
}

uuid_t GetNativeHandle(int iod) { return (uuid_t)(FIRST_ID + iod - FIRST_IOD); }

// Closes a ring, as the end of its program does. A waiting sender is woken.
static void
__CloseRing(uuid_t id)
{
    struct Ring* ring;

    pthread_mutex_lock(&g_kernelLock);
    ring = __FindRing(id);
    CHECK(ring != NULL);
    ring->Open = false;
    while (ring->First != NULL) {
        struct Packet* next = ring->First->Next;
        free(ring->First);
        ring->First = next;
    }
    ring->Last = NULL;
    pthread_cond_broadcast(&g_kernelChanged);
    pthread_mutex_unlock(&g_kernelLock);
}

int
TestClose(int iod)
{
    __CloseRing(GetNativeHandle(iod));
    return 0;
}

int
iprecv(int iod, void* buffer, unsigned int length, int flags, const struct timespec* deadline,
       IPCMessageContext_t* context)
{
    struct Ring*   ring;
    struct Packet* packet;
    int            result;

    CHECK(deadline == NULL && t_locksHeld == 0);
    pthread_mutex_lock(&g_kernelLock);
    for (;;) {
        ring = __FindRing(GetNativeHandle(iod));
        CHECK(ring != NULL);
        if (ring->First != NULL) {
            break;
        }
        if (flags & IPC_DONTWAIT) {
            pthread_mutex_unlock(&g_kernelLock);
            errno = ENODATA;
            return -1;
        }
        pthread_cond_wait(&g_kernelChanged, &g_kernelLock);
    }
    packet = ring->First;
    ring->First = packet->Next;
    if (ring->First == NULL) {
        ring->Last = NULL;
    }
    ring->Used -= packet->Length + RING_OVERHEAD;
    pthread_cond_broadcast(&g_kernelChanged);
    pthread_mutex_unlock(&g_kernelLock);

    CHECK(packet->Length <= length);
    memcpy(buffer, packet->Data, packet->Length);
    context->SenderGroupGlobalHandleID = 1;
    context->Capabilities = 0;
    context->SenderGlobalHandleID = packet->Sender;
    result = (int)packet->Length;
    free(packet);
    return result;
}

int ioset(int flags) { (void)flags; return SET_IOD; }
int ioset_ctrl(int set, int operation, int iod, struct ioset_event* event)
{ (void)operation; (void)iod; (void)event; CHECK(set == SET_IOD); return 0; }
int ioset_wait(int set, struct ioset_event* events, int count, const struct timespec* until)
{ (void)set; (void)events; (void)count; (void)until; CHECK(!"the test reads the server itself"); return -1; }

static void*
__JobThread(void* argument)
{
    struct PendingJob job = *(struct PendingJob*)argument;
    OSAsyncContext_t  context;

    free(argument);
    t_storage.async_context = &context;
    job.Entry(job.Argument, NULL);
    pthread_mutex_lock(&g_kernelLock);
    g_runningJobs--;
    pthread_cond_broadcast(&g_kernelChanged);
    pthread_mutex_unlock(&g_kernelLock);
    return NULL;
}

static void
__StartJobLocked(struct PendingJob job)
{
    pthread_t          thread;
    struct PendingJob* copy = malloc(sizeof(job));

    CHECK(copy != NULL);
    *copy = job;
    g_runningJobs++;
    CHECK(pthread_create(&thread, NULL, __JobThread, copy) == 0);
    CHECK(pthread_detach(thread) == 0);
}

uuid_t
usched_job_queue(usched_task_fn entry, void* argument)
{
    struct PendingJob job = { .Entry = entry, .Argument = argument };

    CHECK(t_locksHeld == 0);
    if (g_failJobs) {
        g_failJobs = false;
        if (g_whenJobFails != NULL) {
            g_whenJobFails();
        }
        return UUID_INVALID;
    }

    pthread_mutex_lock(&g_kernelLock);
    if (g_startJobsAtOnce) {
        __StartJobLocked(job);
    } else {
        CHECK(g_pendingCount < MAX_JOBS);
        g_pendingJobs[g_pendingCount++] = job;
    }
    pthread_mutex_unlock(&g_kernelLock);
    return 1;
}

static void
__StartJobs(void)
{
    pthread_mutex_lock(&g_kernelLock);
    for (int i = 0; i < g_pendingCount; i++) {
        __StartJobLocked(g_pendingJobs[i]);
    }
    g_pendingCount = 0;
    pthread_mutex_unlock(&g_kernelLock);
}

// Waits until that many sends wait for room, and every other job has ended.
static void
__WaitForSenders(int count)
{
    pthread_mutex_lock(&g_kernelLock);
    while (g_waitingSenders != count || g_runningJobs > count) {
        pthread_cond_wait(&g_kernelChanged, &g_kernelLock);
    }
    pthread_mutex_unlock(&g_kernelLock);
}

static void
__MoveClock(int64_t nanoseconds)
{
    pthread_mutex_lock(&g_kernelLock);
    g_now += nanoseconds;
    pthread_cond_broadcast(&g_kernelChanged);
    pthread_mutex_unlock(&g_kernelLock);
}

static size_t
__RingUsed(uuid_t id)
{
    size_t used;

    pthread_mutex_lock(&g_kernelLock);
    used = g_rings[id - FIRST_ID].Used;
    pthread_mutex_unlock(&g_kernelLock);
    return used;
}

// The queue of a receiver as the table has it, or NULL.
static struct send_queue*
__QueueOf(uuid_t receiver)
{
    for (int i = 0; i < __MAX_QUEUES; i++) {
        if (g_table.queues[i].state != SEND_QUEUE_IDLE && g_table.queues[i].receiver == receiver) {
            return &g_table.queues[i];
        }
    }
    return NULL;
}

// Every queue was given back and every byte was counted back.
static void
__CheckNoQueues(void)
{
    __WaitForSenders(0);
    CHECK(g_pendingCount == 0);
    MutexLock(&g_table.lock);
    CHECK(g_table.bytes == 0);
    for (int i = 0; i < __MAX_QUEUES; i++) {
        CHECK(g_table.queues[i].state == SEND_QUEUE_IDLE);
        CHECK(g_table.queues[i].first == NULL);
    }
    MutexUnlock(&g_table.lock);
}

// ---------------------------------------------------------------------------
// A service and its clients.

static gracht_server_t*         g_server;
static struct gracht_link_vali* g_serverLink;
static uint32_t                 g_answersRefused;
static uint32_t                 g_steps;
static int                      g_answerError;

void
test_ringfull_answer_invocation(struct gracht_message* message, const uint32_t number)
{
    if (test_ringfull_answer_response(message, number) != 0) {
        g_answerError = errno;
        g_answersRefused++;
    }
}
void test_ringfull_state_invocation(struct gracht_message* message) { (void)message; CHECK(0); }
void test_ringfull_set_step_invocation(struct gracht_message* message, const uint32_t step)
{ (void)message; CHECK(step == g_steps); g_steps++; }
void test_ringfull_send_events_invocation(struct gracht_message* message, const uint32_t count)
{ (void)message; (void)count; CHECK(0); }
void test_ringfull_hold_invocation(struct gracht_message* message, const uint32_t number, const uint32_t releaseAt)
{ (void)message; (void)number; (void)releaseAt; }
void test_ringfull_end_blocked_invocation(struct gracht_message* message, const uint32_t milliseconds)
{ (void)message; (void)milliseconds; CHECK(0); }

static void
__StartService(void)
{
    gracht_server_configuration_t config;

    CHECK(gracht_link_vali_create(&g_serverLink) == 0);
    gracht_link_vali_set_listen(g_serverLink, 1);
    gracht_server_configuration_init(&config);
    CHECK(gracht_server_create(&config, &g_server) == 0);
    CHECK(gracht_server_add_link(g_server, &g_serverLink->base) == 0);
    CHECK(gracht_server_register_protocol(g_server, &test_ringfull_server_protocol) == 0);
}

// Handles every message that is in the ring of the service.
static void
__Serve(void)
{
    while (__RingUsed(g_serverLink->handle_id) != 0) {
        CHECK(gracht_server_handle_event(g_server, g_serverLink->base.connection, IOSETIN) == 0);
    }
}

static uint32_t g_eventsRead;
static uint32_t g_nextEvent;

static void
__CountEvent(gracht_client_t* client, void* context, const uint32_t number)
{
    (void)client;
    (void)context;
    CHECK(number >= g_nextEvent);
    g_nextEvent = number + 1;
    g_eventsRead++;
}

static const struct test_ringfull_client_events g_events = { .numbered = __CountEvent };

static gracht_client_t*
__StartClient(struct gracht_link_vali** linkOut)
{
    gracht_client_configuration_t config;
    struct gracht_link_vali*      link;
    gracht_client_t*              client;

    CHECK(gracht_link_vali_create(&link) == 0);
    gracht_client_configuration_init(&config);
    gracht_client_configuration_set_link(&config, &link->base);
    CHECK(gracht_client_create(&config, &client) == 0);
    CHECK(gracht_client_connect(client) == 0);
    if (linkOut != NULL) {
        *linkOut = link;
    }
    return client;
}

static struct vali_link_message g_messages[MAX_REQUESTS];

static int
__Request(gracht_client_t* client, uint32_t number)
{
    CHECK(number < MAX_REQUESTS);
    g_messages[number] = (struct vali_link_message)VALI_MSG_INIT_HANDLE(g_serverLink->handle_id);
    return test_ringfull_answer(client, &g_messages[number].base, number);
}

// Reads every message that is in the ring of a client.
static void
__ReadClient(gracht_client_t* client, struct gracht_link_vali* link)
{
    while (__RingUsed(link->handle_id) != 0) {
        (void)gracht_client_wait_message(client, NULL, 0);
    }
}

// Reads the client until its answers from first on are all there, and checks that
// they come in order.
static void
__ReadAnswers(gracht_client_t* client, uint32_t first, uint32_t count)
{
    uint32_t number;

    for (uint32_t i = first; i < first + count; i++) {
        CHECK(gracht_client_wait_message(client, NULL, GRACHT_MESSAGE_BLOCK) == 0);
        CHECK(gracht_client_get_status(client, &g_messages[i].base) == GRACHT_MESSAGE_COMPLETED);
        CHECK(test_ringfull_answer_result(client, &g_messages[i].base, &number) == 0);
        CHECK(number == i);
    }
}

// A message of any type and length, sent straight through a link of a service.
static int
__SendRaw(struct gracht_link_vali* link, uuid_t receiver, unsigned int type, uint32_t id, uint32_t length)
{
    static char  data[RING_BYTES * 2];
    IPCAddress_t address = IPC_ADDRESS_HANDLE_INIT(receiver);

    CHECK(length >= GRACHT_MESSAGE_HEADER_SIZE && length <= sizeof(data));
    memset(data, 0, sizeof(data));
    __gracht_write_u32(&data[MSG_INDEX_ID], id);
    __gracht_write_u32(&data[MSG_INDEX_LEN], length);
    __gracht_write_u16(&data[MSG_INDEX_SID], 1);
    data[MSG_INDEX_FLG] = (char)type;
    return gracht_vali_send(link, &address, data, length);
}

// A ring that nobody reads.
static uuid_t
__DeadRing(void)
{
    return GetNativeHandle(ipcontext(0x4000, NULL));
}

static void
__FillRing(struct gracht_link_vali* link, uuid_t receiver)
{
    CHECK(atomic_load(&link->queues_in_use) == 0);
    while (__RingUsed(receiver) + 2048 + RING_OVERHEAD <= RING_BYTES) {
        CHECK(__SendRaw(link, receiver, MESSAGE_FLAG_EVENT, 0, 2048) == 0);
    }
    // One more takes the last bytes, so nothing fits any more.
    CHECK(__SendRaw(link, receiver, MESSAGE_FLAG_EVENT, 0,
                    (uint32_t)(RING_BYTES - __RingUsed(receiver) - RING_OVERHEAD)) == 0);
}

// Takes one message out of a ring that no client reads.
static uint32_t
__PopRaw(uuid_t id, char* data, uint32_t length)
{
    IPCMessageContext_t context;

    return (uint32_t)iprecv((int)(id - FIRST_ID + FIRST_IOD), data, length, 0, NULL, &context);
}

// ---------------------------------------------------------------------------
// The cases.

// With room in both rings, no send takes a lock, reads the clock or allocates.
static void
CaseRoom(void)
{
    struct gracht_link_vali* link;
    gracht_client_t*         client;

    __StartService();
    client = __StartClient(&link);
    atomic_store(&g_failAllocations, 1000);
    for (uint32_t i = 0; i < 100; i++) {
        CHECK(__Request(client, i) == 0);
    }
    __Serve();
    __ReadAnswers(client, 0, 100);
    CHECK(atomic_load(&g_sends) == 200 && atomic_load(&g_deadlineSends) == 0);
    CHECK(atomic_load(&g_lockCalls) == 0 && atomic_load(&g_clockReads) == 0);
    CHECK(atomic_load(&g_failAllocations) == 1000 && g_pendingCount == 0);
}

// The answers of a client that does not read wait in a queue and keep their order.
static void
CaseOrder(void)
{
    struct gracht_link_vali* link;
    gracht_client_t*         client;
    struct send_queue*       queue;
    uint32_t                 sent = RING_CAPACITY + 100;

    __StartService();
    client = __StartClient(&link);
    for (uint32_t i = 0; i < sent; i++) {
        CHECK(__Request(client, i) == 0);
        __Serve();
    }
    CHECK(g_answersRefused == 0 && g_pendingCount == 1);
    queue = __QueueOf(link->handle_id);
    CHECK(queue != NULL && queue->count == 100);
    CHECK(queue->bytes[QUEUED_MESSAGE_CALL] == 100 * QUEUED_SIZE(NUMBER_LENGTH));
    CHECK(atomic_load(&g_serverLink->queues_in_use) == 1);

    // There is room now, but the job has not run. A new answer goes behind the
    // others, and the ring gets nothing.
    __ReadAnswers(client, 0, 50);
    CHECK(__Request(client, sent) == 0);
    __Serve();
    CHECK(queue->count == 101);
    CHECK(__RingUsed(link->handle_id) == (RING_CAPACITY - 50) * (NUMBER_LENGTH + RING_OVERHEAD));

    __StartJobs();
    __WaitForSenders(1);
    CHECK(queue->count == 51);
    __ReadAnswers(client, 50, sent + 1 - 50);
    __CheckNoQueues();
    CHECK(atomic_load(&g_serverLink->queues_in_use) == 0);
    CHECK(atomic_load(&g_slowLines) == 0 && atomic_load(&g_endLines) == 0);

    // The next answer finds no queue and uses the ring again.
    atomic_store(&g_lockCalls, 0);
    CHECK(__Request(client, sent + 1) == 0);
    __Serve();
    CHECK(atomic_load(&g_lockCalls) == 0);
    __ReadAnswers(client, sent + 1, 1);
}

// A subscriber that never reads. Its queue takes 32 KiB of events. The next ones are
// dropped, and the log has one line. Answers and one-way calls have their own rules.
static void
CaseEventLimit(void)
{
    struct vali_link_message message;
    struct gracht_link_vali* link;
    gracht_client_t*         client;
    struct send_queue*       queue;
    uint32_t                 queued = 32 * 1024 / QUEUED_SIZE(NUMBER_LENGTH);

    __StartService();
    client = __StartClient(&link);
    message = (struct vali_link_message)VALI_MSG_INIT_HANDLE(g_serverLink->handle_id);
    CHECK(test_ringfull_subscribe(client, &message.base) == 0);
    CHECK(test_ringfull_client_register(client, &g_events) == 0);
    __Serve();
    for (uint32_t i = 0; i < RING_CAPACITY + queued; i++) {
        CHECK(test_ringfull_event_numbered_single(g_server, (int)link->handle_id, i) == 0);
    }
    queue = __QueueOf(link->handle_id);
    CHECK(queue->bytes[QUEUED_MESSAGE_EVENT] == 32 * 1024 && atomic_load(&g_slowLines) == 0);
    for (uint32_t i = 0; i < 1000; i++) {
        errno = 0;
        CHECK(test_ringfull_event_numbered_single(g_server, (int)link->handle_id, 9000 + i) == -1);
        CHECK(errno == ENOBUFS);
    }
    CHECK(queue->refused == 1000 && atomic_load(&g_slowLines) == 1);

    // A one-way call has the limit of the events, an answer has its own.
    CHECK(__SendRaw(g_serverLink, link->handle_id, MESSAGE_FLAG_ASYNC, 1, NUMBER_LENGTH) == -1);
    CHECK(__Request(client, 0) == 0);
    __Serve();
    CHECK(g_answersRefused == 0 && queue->bytes[QUEUED_MESSAGE_CALL] == QUEUED_SIZE(NUMBER_LENGTH));

    // The events that were taken arrive, and the answer after them.
    __StartJobs();
    for (uint32_t i = 0; i < RING_CAPACITY + queued; i++) {
        CHECK(gracht_client_wait_message(client, NULL, GRACHT_MESSAGE_BLOCK) == 0);
    }
    CHECK(g_eventsRead == RING_CAPACITY + queued && g_nextEvent == g_eventsRead);
    __ReadAnswers(client, 0, 1);
    __CheckNoQueues();
    CHECK(atomic_load(&g_slowLines) == 1 && atomic_load(&g_endLines) == 1);
    CHECK(strstr(g_lastEndLine, "1001 messages were refused and 0 could not be sent") != NULL);
}

// A client that makes requests and reads nothing. Its queue takes 48 KiB of answers.
// Each request beyond them ends with one error event, up to 64 KiB of those.
static void
CaseAnswerLimit(void)
{
    struct gracht_link_vali* link;
    gracht_client_t*         client;
    struct send_queue*       queue;
    uint32_t                 answers = RING_CAPACITY + 48 * 1024 / QUEUED_SIZE(NUMBER_LENGTH);
    uint32_t                 errors = 64 * 1024 / QUEUED_SIZE(__ERROR_EVENT_SIZE);
    uint32_t                 total = answers + errors + 10;
    uint32_t                 failed = 0;

    CHECK(total <= MAX_REQUESTS);
    __StartService();
    client = __StartClient(&link);
    for (uint32_t i = 0; i < total; i++) {
        CHECK(__Request(client, i) == 0);
        __Serve();
        CHECK(g_answersRefused == (i < answers ? 0 : i + 1 - answers));
    }
    CHECK(g_answerError == ENOBUFS);
    queue = __QueueOf(link->handle_id);
    CHECK(queue->bytes[QUEUED_MESSAGE_CALL] == 48 * 1024);
    CHECK(queue->bytes[QUEUED_MESSAGE_ERROR] == errors * QUEUED_SIZE(__ERROR_EVENT_SIZE));
    CHECK(queue->refused == errors + 20 && atomic_load(&g_slowLines) == 1);

    __StartJobs();
    __ReadAnswers(client, 0, answers);
    for (uint32_t i = answers; i < answers + errors; i++) {
        uint32_t number;

        // One message ends exactly one request.
        CHECK(gracht_client_get_status(client, &g_messages[i].base) == GRACHT_MESSAGE_INPROGRESS);
        CHECK(gracht_client_wait_message(client, NULL, GRACHT_MESSAGE_BLOCK) == 0);
        CHECK(gracht_client_get_status(client, &g_messages[i].base) == GRACHT_MESSAGE_ERROR);
        CHECK(test_ringfull_answer_result(client, &g_messages[i].base, &number) != 0);
        failed++;
    }
    __CheckNoQueues();
    CHECK(failed == errors && __RingUsed(link->handle_id) == 0);
    CHECK(atomic_load(&g_endLines) == 1);
}

// The requests of a client have the limit of the answers. A refused one fails at once
// and gets no error event, as its caller knows.
static void
CaseRequestLimit(void)
{
    gracht_client_t* client;
    uint32_t         taken = RING_CAPACITY + 48 * 1024 / QUEUED_SIZE(NUMBER_LENGTH);
    unsigned int     sends;

    __StartService();
    client = __StartClient(NULL);
    for (uint32_t i = 0; i < taken; i++) {
        CHECK(__Request(client, i) == 0);
    }
    sends = atomic_load(&g_sends);
    CHECK(__Request(client, taken) == -1);
    CHECK(gracht_client_get_status(client, &g_messages[taken].base) == GRACHT_MESSAGE_ERROR && errno == ENOENT);
    CHECK(atomic_load(&g_sends) == sends);
    gracht_client_shutdown(client);
    __StartJobs();
    __CheckNoQueues();
}

// All queues of a program hold 1 MiB at most. Every ring here is full.
static void
CaseProgramLimit(void)
{
    uuid_t   rings[20];
    uint32_t queued = 0;
    int      status = 0;

    __StartService();
    for (int i = 0; i < 20; i++) {
        rings[i] = __DeadRing();
        for (int j = 0; j < 7; j++) {
            CHECK(__SendRaw(g_serverLink, rings[i], MESSAGE_FLAG_EVENT, 0, 2048) == 0 || i > 0);
        }
    }
    for (int i = 0; i < 20 && status == 0; i++) {
        for (unsigned int type = MESSAGE_FLAG_EVENT; type <= MESSAGE_FLAG_RESPONSE && status == 0; type++) {
            uint32_t limit = type == MESSAGE_FLAG_EVENT ? 32 * 1024 : 48 * 1024;

            // Messages of 1 KiB in the queue.
            for (uint32_t j = 0; j < limit / 1024 && status == 0; j++) {
                status = __SendRaw(g_serverLink, rings[i], type, 1, 1024 - QUEUED_SIZE(0));
            }
        }
    }
    CHECK(status == -1);
    for (int i = 0; i < __MAX_QUEUES; i++) {
        for (int j = 0; j < QUEUED_MESSAGE_TYPE_COUNT; j++) {
            queued += g_table.queues[i].bytes[j];
        }
    }
    CHECK(queued == g_table.bytes && queued <= 1024 * 1024 && queued > 1024 * 1023);

    // Neither a receiver with a queue nor one without gets more.
    CHECK(__SendRaw(g_serverLink, rings[0], MESSAGE_FLAG_ASYNC, 1, 2048) == -1 && errno == ENOBUFS);
    CHECK(__SendRaw(g_serverLink, rings[19], MESSAGE_FLAG_ASYNC, 1, 2048) == -1 && errno == ENOBUFS);
    CHECK(__SendRaw(g_serverLink, rings[19], MESSAGE_FLAG_ASYNC, 1, 2048) == -1);
    CHECK(__QueueOf(rings[19]) == NULL && atomic_load(&g_noQueueLines) == 1);

    // The queues end when their receivers do.
    for (int i = 0; i < 20; i++) {
        __CloseRing(rings[i]);
    }
    __StartJobs();
    __CheckNoQueues();
}

// 32 receivers can have a queue. The next one gets none, and an answer to it becomes an
// error event in the ring, where the small event still fits.
static void
CaseQueueCount(void)
{
    uuid_t rings[__MAX_QUEUES + 1];
    char   data[2048];

    __StartService();
    for (int i = 0; i <= __MAX_QUEUES; i++) {
        rings[i] = __DeadRing();
        for (int j = 0; j < 7; j++) {
            CHECK(__SendRaw(g_serverLink, rings[i], MESSAGE_FLAG_EVENT, 0, 2048) == 0);
        }
    }
    for (int i = 0; i < __MAX_QUEUES; i++) {
        CHECK(__SendRaw(g_serverLink, rings[i], MESSAGE_FLAG_RESPONSE, 1, 2048) == 0);
    }
    CHECK(g_pendingCount == 32 && atomic_load(&g_serverLink->queues_in_use) == 32);
    for (int i = 0; i < 3; i++) {
        CHECK(__SendRaw(g_serverLink, rings[__MAX_QUEUES], MESSAGE_FLAG_RESPONSE, 77 + i, 2048) == -1);
        CHECK(errno == ENOBUFS);
    }
    CHECK(atomic_load(&g_noQueueLines) == 1 && atomic_load(&g_slowLines) == 0);
    for (int i = 0; i < 7; i++) {
        CHECK(__PopRaw(rings[__MAX_QUEUES], data, sizeof(data)) == 2048);
    }
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(__PopRaw(rings[__MAX_QUEUES], data, sizeof(data)) == __ERROR_EVENT_SIZE);
        CHECK(data[MSG_INDEX_FLG] == MESSAGE_FLAG_EVENT && data[MSG_INDEX_AID] == 2);
        CHECK(__gracht_read_u16(&data[MSG_INDEX_SID]) == 0);
        CHECK(__gracht_read_u32(&data[GRACHT_MESSAGE_HEADER_SIZE]) == 77 + i);
    }
    CHECK(__RingUsed(rings[__MAX_QUEUES]) == 0);

    // A queue of another receiver changes nothing for a receiver with room. Its message
    // goes into the ring at once.
    CHECK(__SendRaw(g_serverLink, rings[__MAX_QUEUES], MESSAGE_FLAG_RESPONSE, 1, 2048) == 0);
    CHECK(__RingUsed(rings[__MAX_QUEUES]) == 2048 + RING_OVERHEAD && g_pendingCount == 32);

    // A queue that ends is free for the next receiver.
    __CloseRing(rings[0]);
    __StartJobs();
    __WaitForSenders(__MAX_QUEUES - 1);
    for (int i = 0; i < 7; i++) {
        CHECK(__SendRaw(g_serverLink, rings[__MAX_QUEUES], MESSAGE_FLAG_EVENT, 1, 2048) == 0);
    }
    CHECK(__QueueOf(rings[__MAX_QUEUES])->count == 1);
}

// Sends requests until some are in the queue. Returns how many the ring has.
static uint32_t
__QueueRequests(gracht_client_t* client, uint32_t queued)
{
    for (uint32_t i = 0; i < RING_CAPACITY + queued; i++) {
        CHECK(__Request(client, i) == 0);
    }
    CHECK(__QueueOf(g_serverLink->handle_id)->count == queued);
    return RING_CAPACITY;
}

struct Waiter {
    gracht_client_t*                Client;
    struct gracht_message_context** Contexts;
    int                             Count;
    unsigned int                    Flags;
    atomic_int                      Done;
};

static void*
__AwaitThread(void* argument)
{
    struct Waiter*   waiter = argument;
    OSAsyncContext_t context;

    t_storage.async_context = &context;
    CHECK(gracht_client_await_multiple(waiter->Client, waiter->Contexts, waiter->Count,
                                       waiter->Flags | GRACHT_AWAIT_ALL) == 0);
    atomic_store(&waiter->Done, 1);
    return NULL;
}

// The service ends with requests in the queue. The wait for them ends with an error,
// when the job reads the client itself and when another one does.
static void
__RunFailedRequests(unsigned int flags)
{
    struct gracht_message_context* contexts[100];
    struct gracht_link_vali*       link;
    gracht_client_t*               client;
    struct Waiter                  waiter = { .Contexts = contexts, .Count = 100, .Flags = flags };
    pthread_t                      thread;
    uint32_t                       first;

    __StartService();
    client = __StartClient(&link);
    first = __QueueRequests(client, 100);
    for (uint32_t i = 0; i < 100; i++) {
        contexts[i] = &g_messages[first + i].base;
    }
    waiter.Client = client;
    __StartJobs();
    __WaitForSenders(1);
    CHECK(pthread_create(&thread, NULL, __AwaitThread, &waiter) == 0);
    usleep(20000);
    CHECK(!atomic_load(&waiter.Done));

    __CloseRing(g_serverLink->handle_id);
    if (flags & GRACHT_AWAIT_ASYNC) {
        for (int i = 0; i < 100; i++) {
            CHECK(gracht_client_wait_message(client, NULL, GRACHT_MESSAGE_BLOCK) == 0);
        }
    }
    CHECK(pthread_join(thread, NULL) == 0);
    for (uint32_t i = 0; i < 100; i++) {
        CHECK(gracht_client_get_status(client, &g_messages[first + i].base) == GRACHT_MESSAGE_ERROR);
    }
    __CheckNoQueues();
    CHECK(atomic_load(&link->queues_in_use) == 0);
    CHECK(atomic_load(&g_endLines) == 1 && strstr(g_lastEndLine, "100 could not be sent") != NULL);

    // A send to the service fails at once from now on, and makes no queue.
    CHECK(__Request(client, 0) == -1);
    CHECK(g_pendingCount == 0);
}

static void CaseFailedSyncWait(void)  { __RunFailedRequests(0); }
static void CaseFailedAsyncWait(void) { __RunFailedRequests(GRACHT_AWAIT_ASYNC); }

// The error events find the program's own ring full. They wait there, and arrive when
// the program reads.
static void
CaseOwnRingFull(void)
{
    struct gracht_link_vali* link;
    gracht_client_t*         client;
    uint32_t                 first;

    __StartService();
    client = __StartClient(&link);
    first = __QueueRequests(client, 10);
    __FillRing(g_serverLink, link->handle_id);
    __CloseRing(g_serverLink->handle_id);
    __StartJobs();
    __WaitForSenders(1);
    for (uint32_t i = 0; i < 10; i++) {
        CHECK(gracht_client_get_status(client, &g_messages[first + i].base) == GRACHT_MESSAGE_INPROGRESS);
    }
    __ReadClient(client, link);
    __WaitForSenders(0);
    __ReadClient(client, link);
    for (uint32_t i = 0; i < 10; i++) {
        CHECK(gracht_client_get_status(client, &g_messages[first + i].base) == GRACHT_MESSAGE_ERROR);
    }
    __CheckNoQueues();
}

// A receiver ends while the job waits. The queue is given back with one line.
static void
CaseReceiverGone(void)
{
    uuid_t ring;

    __StartService();
    ring = __DeadRing();
    __FillRing(g_serverLink, ring);
    for (uint32_t i = 0; i < 50; i++) {
        CHECK(__SendRaw(g_serverLink, ring, MESSAGE_FLAG_EVENT, 0, 100) == 0);
    }
    __StartJobs();
    __WaitForSenders(1);
    __CloseRing(ring);
    __CheckNoQueues();
    CHECK(atomic_load(&g_serverLink->queues_in_use) == 0);
    CHECK(atomic_load(&g_endLines) == 1 && atomic_load(&g_slowLines) == 0);
    CHECK(strstr(g_lastEndLine, "0 messages were refused and 50 could not be sent") != NULL);

    // The next event fails at once.
    atomic_store(&g_lockCalls, 0);
    CHECK(__SendRaw(g_serverLink, ring, MESSAGE_FLAG_EVENT, 0, 100) == -1);
    CHECK(g_pendingCount == 0 && atomic_load(&g_lockCalls) == 0);
}

// The link is destroyed while its job waits, and before a job has run.
static void
CaseLinkDestroyed(void)
{
    struct gracht_link_vali* link;
    gracht_client_t*         client;
    char                     data[2048];
    uint32_t                 count = 0;

    __StartService();
    client = __StartClient(&link);
    __QueueRequests(client, 20);
    __StartJobs();
    __WaitForSenders(1);
    gracht_client_shutdown(client);
    __CheckNoQueues();
    while (__RingUsed(g_serverLink->handle_id) != 0) {
        CHECK(__PopRaw(g_serverLink->handle_id, data, sizeof(data)) == NUMBER_LENGTH);
        count++;
    }
    CHECK(count == RING_CAPACITY);

    client = __StartClient(&link);
    __QueueRequests(client, 20);
    gracht_client_shutdown(client);
    __StartJobs();
    __CheckNoQueues();
    CHECK(__RingUsed(g_serverLink->handle_id) == RING_CAPACITY * (NUMBER_LENGTH + RING_OVERHEAD));
}

static void*
__SendWithoutJob(void* argument)
{
    uuid_t receiver = *(uuid_t*)argument;

    // The thread has no async context.
    errno = 0;
    if (__SendRaw(g_serverLink, receiver, MESSAGE_FLAG_SYNC, 5, 100) == 0) {
        return NULL;
    }
    return (void*)(intptr_t)errno;
}

// A thread without a job waits itself, for 5 seconds at most. It uses no queue and no
// lock, also when its receiver has a queue.
static void
CaseWithoutJob(void)
{
    uuid_t    rings[2];
    pthread_t thread;
    void*     result;
    char      data[2048];

    __StartService();
    rings[0] = __DeadRing();
    rings[1] = __DeadRing();
    __FillRing(g_serverLink, rings[0]);
    __FillRing(g_serverLink, rings[1]);
    CHECK(pthread_create(&thread, NULL, __SendWithoutJob, &rings[0]) == 0);
    __WaitForSenders(1);
    __MoveClock(5 * SECOND_NS - 1);
    usleep(20000);
    __WaitForSenders(1);
    __MoveClock(1);
    CHECK(pthread_join(thread, &result) == 0 && (intptr_t)result == ETIME);
    CHECK(atomic_load(&g_threadLines) == 1);

    CHECK(__SendRaw(g_serverLink, rings[1], MESSAGE_FLAG_EVENT, 0, 100) == 0);
    CHECK(atomic_load(&g_serverLink->queues_in_use) == 1);
    atomic_store(&g_lockCalls, 0);
    CHECK(pthread_create(&thread, NULL, __SendWithoutJob, &rings[1]) == 0);
    __WaitForSenders(1);
    CHECK(__PopRaw(rings[1], data, sizeof(data)) == 2048);
    CHECK(pthread_join(thread, &result) == 0 && result == NULL);
    CHECK(atomic_load(&g_lockCalls) == 0 && g_pendingCount == 1);
}

// A link that never waits has no queue. Its caller sends again.
static void
CaseNoWait(void)
{
    uuid_t ring;

    __StartService();
    gracht_link_vali_set_send_mode(g_serverLink, GRACHT_LINK_VALI_SEND_NO_WAIT);
    ring = __DeadRing();
    __FillRing(g_serverLink, ring);
    errno = 0;
    CHECK(__SendRaw(g_serverLink, ring, MESSAGE_FLAG_RESPONSE, 1, 100) == -1 && errno == EBUSY);
    CHECK(g_pendingCount == 0 && atomic_load(&g_lockCalls) == 0);
    CHECK(atomic_load(&g_clockReads) == 0 && atomic_load(&g_deadlineSends) == 0);
}

// The receiver does not read for a long time. The log has one line, and the messages
// arrive when it reads.
static void
CaseSlowReceiver(void)
{
    struct gracht_link_vali* link;
    gracht_client_t*         client;

    __StartService();
    client = __StartClient(&link);
    for (uint32_t i = 0; i < RING_CAPACITY + 10; i++) {
        CHECK(__Request(client, i) == 0);
        __Serve();
    }
    __StartJobs();
    for (unsigned int i = 1; i <= 3; i++) {
        __WaitForSenders(1);
        CHECK(atomic_load(&g_deadlineSends) == i);
        CHECK(atomic_load(&g_slowLines) == (i == 1 ? 0 : 1));
        __MoveClock(10 * SECOND_NS - 1);
        usleep(20000);
        CHECK(atomic_load(&g_deadlineSends) == i);
        __MoveClock(1);
        while (atomic_load(&g_deadlineSends) == i) {
            usleep(100);
        }
    }
    __ReadAnswers(client, 0, RING_CAPACITY + 10);
    __CheckNoQueues();
    CHECK(atomic_load(&g_slowLines) == 1 && atomic_load(&g_endLines) == 0);
}

static gracht_client_t* g_client;

static void
__RequestMeanwhile(void)
{
    CHECK(__Request(g_client, RING_CAPACITY + 1) == 0);
}

// The job of a queue does not start. The send fails. A request that another thread added
// meanwhile gets its error event.
static void
CaseJobFails(void)
{
    struct gracht_link_vali* link;

    __StartService();
    g_client = __StartClient(&link);
    for (uint32_t i = 0; i < RING_CAPACITY; i++) {
        CHECK(__Request(g_client, i) == 0);
    }
    g_failJobs = true;
    g_whenJobFails = NULL;
    CHECK(__Request(g_client, RING_CAPACITY) == -1);
    __CheckNoQueues();
    CHECK(atomic_load(&link->queues_in_use) == 0 && __RingUsed(link->handle_id) == 0);

    // The request is added through the link, as the first one holds the send buffer.
    g_failJobs = true;
    g_whenJobFails = __RequestMeanwhile;
    CHECK(__SendRaw(link, g_serverLink->handle_id, MESSAGE_FLAG_ASYNC, 0, 100) == -1 && errno == ENOMEM);
    __CheckNoQueues();
    __ReadClient(g_client, link);
    CHECK(gracht_client_get_status(g_client, &g_messages[RING_CAPACITY + 1].base) == GRACHT_MESSAGE_ERROR);
    CHECK(errno == EIO);
}

// Without memory a request fails, and an answer becomes an error event.
static void
CaseNoMemory(void)
{
    uuid_t ring;
    char   data[2048];

    __StartService();
    ring = __DeadRing();
    for (int i = 0; i < 7; i++) {
        CHECK(__SendRaw(g_serverLink, ring, MESSAGE_FLAG_EVENT, 0, 2048) == 0);
    }
    atomic_store(&g_failAllocations, 1);
    CHECK(__SendRaw(g_serverLink, ring, MESSAGE_FLAG_SYNC, 1, 2048) == -1 && errno == ENOMEM);
    CHECK(__RingUsed(ring) == 7 * (2048 + RING_OVERHEAD));
    atomic_store(&g_failAllocations, 1);
    CHECK(__SendRaw(g_serverLink, ring, MESSAGE_FLAG_RESPONSE, 9, 2048) == -1 && errno == ENOMEM);
    for (int i = 0; i < 7; i++) {
        CHECK(__PopRaw(ring, data, sizeof(data)) == 2048);
    }
    CHECK(__PopRaw(ring, data, sizeof(data)) == __ERROR_EVENT_SIZE);
    CHECK(__gracht_read_u32(&data[GRACHT_MESSAGE_HEADER_SIZE]) == 9);
    CHECK(g_pendingCount == 0);
}

// A message that never fits fails alone. The messages behind it arrive.
static void
CaseTooLarge(void)
{
    uuid_t ring;
    char   data[2048];

    __StartService();
    ring = __DeadRing();
    CHECK(__SendRaw(g_serverLink, ring, MESSAGE_FLAG_EVENT, 0, RING_BYTES) == 0);
    CHECK(__SendRaw(g_serverLink, ring, MESSAGE_FLAG_EVENT, 0, 100) == 0);
    CHECK(__RingUsed(ring) == 0);
    __StartJobs();
    __CheckNoQueues();
    CHECK(__PopRaw(ring, data, sizeof(data)) == 100);
    CHECK(strstr(g_lastEndLine, "1 could not be sent") != NULL);
}

#define THREADS          4
#define THREAD_MESSAGES  400

struct Sender {
    uuid_t   Receivers[2];
    uint32_t Index;
};

static void*
__SendThread(void* argument)
{
    struct Sender*   sender = argument;
    OSAsyncContext_t context;
    char             data[100] = { 0 };

    t_storage.async_context = &context;
    __gracht_write_u32(&data[MSG_INDEX_LEN], sizeof(data));
    __gracht_write_u16(&data[MSG_INDEX_SID], 1);
    data[MSG_INDEX_FLG] = MESSAGE_FLAG_SYNC;
    for (uint32_t i = 0; i < THREAD_MESSAGES; i++) {
        IPCAddress_t address = IPC_ADDRESS_HANDLE_INIT(sender->Receivers[i % 2]);

        __gracht_write_u32(&data[MSG_INDEX_ID], sender->Index * THREAD_MESSAGES + i);
        while (gracht_vali_send(g_serverLink, &address, data, sizeof(data)) != 0) {
            CHECK(errno == ENOBUFS);
            usleep(50);
        }
    }
    return NULL;
}

// Several threads send to two receivers while both are read slowly. The messages of one
// thread to one receiver arrive once and in order.
static void
CaseThreads(void)
{
    struct Sender senders[THREADS];
    pthread_t     threads[THREADS];
    uint32_t      next[2][THREADS];
    char          data[2048];

    __StartService();
    g_startJobsAtOnce = true;
    senders[0].Receivers[0] = __DeadRing();
    senders[0].Receivers[1] = __DeadRing();
    for (uint32_t i = 0; i < THREADS; i++) {
        senders[i] = (struct Sender){ .Receivers = { senders[0].Receivers[0], senders[0].Receivers[1] }, .Index = i };
        next[0][i] = 0;
        next[1][i] = 1;
        CHECK(pthread_create(&threads[i], NULL, __SendThread, &senders[i]) == 0);
    }
    for (uint32_t i = 0; i < THREADS * THREAD_MESSAGES; i++) {
        uint32_t receiver = i % 2;
        uint32_t id;
        uint32_t sender;

        CHECK(__PopRaw(senders[0].Receivers[receiver], data, sizeof(data)) == 100);
        id = __gracht_read_u32(&data[MSG_INDEX_ID]);
        sender = id / THREAD_MESSAGES;
        CHECK(sender < THREADS && id % THREAD_MESSAGES == next[receiver][sender]);
        next[receiver][sender] += 2;
        if (i % 16 == 0) {
            usleep(100);
        }
    }
    for (int i = 0; i < THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    __CheckNoQueues();
    CHECK(atomic_load(&g_deadlineSends) != 0);
}

static const struct {
    const char* Name;
    void      (*Run)(void);
} g_cases[] = {
    { "room", CaseRoom },
    { "order", CaseOrder },
    { "event-limit", CaseEventLimit },
    { "answer-limit", CaseAnswerLimit },
    { "request-limit", CaseRequestLimit },
    { "program-limit", CaseProgramLimit },
    { "queue-count", CaseQueueCount },
    { "failed-sync-wait", CaseFailedSyncWait },
    { "failed-async-wait", CaseFailedAsyncWait },
    { "own-ring-full", CaseOwnRingFull },
    { "receiver-gone", CaseReceiverGone },
    { "link-destroyed", CaseLinkDestroyed },
    { "without-job", CaseWithoutJob },
    { "no-wait", CaseNoWait },
    { "slow-receiver", CaseSlowReceiver },
    { "job-fails", CaseJobFails },
    { "no-memory", CaseNoMemory },
    { "too-large", CaseTooLarge },
    { "threads", CaseThreads },
};

int
main(int argc, char** argv)
{
    // Without a name the test prints its cases. The runner starts each on its own.
    for (size_t i = 0; i < sizeof(g_cases) / sizeof(g_cases[0]); i++) {
        if (argc < 2) {
            puts(g_cases[i].Name);
        } else if (strcmp(argv[1], g_cases[i].Name) == 0) {
            t_storage.async_context = &g_mainContext;
            g_cases[i].Run();
            // Leaves the threads that still wait, and the memory of the case.
            fflush(NULL);
            _exit(0);
        }
    }
    return argc < 2 ? 0 : 2;
}
