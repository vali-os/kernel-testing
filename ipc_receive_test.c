/** Exercise the userspace IPC receive and its framing, and the loop of a send that waits. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <os/ipc.h>
#include <os/futex.h>
#include <ds/streambuffer.h>

#define NOTIFICATION_HANDLE 99
#define MAX_SENDS           4
#define NOW_SECONDS         50
#define NOW_NSEC            999500000L

// What the kernel answers to each send system call, and the state of the async
// context that each call must find. A context that still holds the result of an
// earlier wait would end the next wait at once.
static oserr_t           g_sendStatus[MAX_SENDS];
static unsigned          g_sends;
static OSAsyncContext_t* g_async;
static OSTimestamp_t*    g_deadline;
static const void*       g_payload;
// What the waits of the job report, how many there were and their deadline.
static oserr_t           g_waitStatus;
static unsigned          g_asyncWaits;
static struct timespec   g_waitUntil;
static bool              g_waitHasDeadline;
// The sleeps without a wait record, and when the last one ends.
static unsigned          g_sleeps;
static struct timespec   g_sleepUntil;
static bool              g_clockFails;
void* dsalloc(size_t size) { return malloc(size); }
void dsfree(void* pointer) { free(pointer); }
void* SHMBuffer(OSHandle_t* handle) { return handle->Payload; }
// What a wait reports. OS_EOK means the receive must not wait at all.
static oserr_t g_waitResult = OS_EOK;
oserr_t dswait(OSFutexParameters_t* params, OSAsyncContext_t* async)
{
    (void)params; (void)async;
    assert(g_waitResult != OS_EOK && "Receive must not wait in these cases");
    return g_waitResult;
}
void dswake(OSFutexParameters_t* params) { (void)params; }
uuid_t usched_notification_handle(void) { return NOTIFICATION_HANDLE; }

void
usched_wait_async_until(const struct timespec* deadline)
{
    g_asyncWaits++;
    g_waitHasDeadline = deadline != NULL;
    if (deadline != NULL) {
        g_waitUntil = *deadline;
    }
    g_async->ErrorCode = g_waitStatus;
}

int
usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    if (g_clockFails) {
        errno = EIO;
        return -1;
    }

    // The time now is half a millisecond before a full second, so a delay of a
    // millisecond ends in the next second.
    assert(microseconds == 1000);
    until->tv_sec = NOW_SECONDS + 1;
    until->tv_nsec = NOW_NSEC + 1000000L - 1000000000L;
    return 0;
}

int
usched_job_sleep(const struct timespec* until)
{
    assert(g_async != NULL && "a caller that is no job sleeps as one");
    g_sleeps++;
    g_sleepUntil = *until;
    return 0;
}

oserr_t
Syscall_IPCSend(IPCMessage_t** messages, int count, OSTimestamp_t* deadline, OSAsyncContext_t* async)
{
    assert(g_sends < MAX_SENDS && "a send is made again without end");
    assert(count == 1 && deadline == g_deadline && async == g_async);
    assert(messages[0]->SenderHandleID == 7 && messages[0]->Payload == g_payload && messages[0]->Length == 1);
    if (async != NULL) {
        assert(async->ErrorCode == OS_ESCSTARTED && "the context holds an old result");
        assert(async->NotificationHandle == NOTIFICATION_HANDLE);
    }
    return g_sendStatus[g_sends++];
}

static void
__Enqueue(streambuffer_t* stream, IPCMessageContext_t credentials, size_t length)
{
    streambuffer_packet_ctx_t packet;
    streambuffer_rw_options_t options = {.flags = STREAMBUFFER_NO_BLOCK};
    assert(streambuffer_write_packet_start(stream, length, &options, &packet) == length);
    streambuffer_write_packet_data(&credentials, length < sizeof(credentials) ? length : sizeof(credentials), &packet);
    if (length > sizeof(credentials)) {
        streambuffer_write_packet_data("hello", length - sizeof(credentials), &packet);
    }
    streambuffer_write_packet_end(&packet);
}

// Sends one byte. The kernel answers with the given results, one per call.
static oserr_t
__Send(OSTimestamp_t* deadline, OSAsyncContext_t* async, oserr_t first, oserr_t second, oserr_t third)
{
    static const char payload[] = "x";
    OSHandle_t        endpoint = {.ID = 7};
    IPCAddress_t      address = IPC_ADDRESS_HANDLE_INIT(7);

    g_sendStatus[0] = first;
    g_sendStatus[1] = second;
    g_sendStatus[2] = third;
    g_sendStatus[3] = OS_EUNKNOWN;
    g_sends = 0;
    g_asyncWaits = 0;
    g_sleeps = 0;
    g_async = async;
    g_deadline = deadline;
    g_payload = payload;
    if (async != NULL) {
        OSAsyncContextInitialize(async);
    }
    return IPCContextSend(&endpoint, &address, payload, 1, deadline, async);
}

// A send that finds no room waits in usched and is made again until the kernel
// gives a final result.
static void
__TestSendAgain(void)
{
    OSAsyncContext_t async;
    OSTimestamp_t    late = {.Seconds = NOW_SECONDS + 5, .Nanoseconds = 17};
    OSTimestamp_t    soon = {.Seconds = NOW_SECONDS, .Nanoseconds = NOW_NSEC + 3};
    const oserr_t    waitResults[] = {OS_EOK, OS_ETIMEOUT, OS_EINTERRUPTED};

    // Final results are returned after one call.
    g_waitStatus = OS_EOK;
    assert(__Send(&late, &async, OS_ETIMEOUT, OS_EUNKNOWN, OS_EUNKNOWN) == OS_ETIMEOUT);
    assert(g_sends == 1 && g_asyncWaits == 0 && g_sleeps == 0);

    // Without a deadline a full ring is a final result too. The job does not sleep.
    assert(__Send(NULL, &async, OS_EBUSY, OS_EUNKNOWN, OS_EUNKNOWN) == OS_EBUSY);
    assert(g_sends == 1 && g_asyncWaits == 0 && g_sleeps == 0);
    assert(__Send(NULL, NULL, OS_EBUSY, OS_EUNKNOWN, OS_EUNKNOWN) == OS_EBUSY && g_sends == 1);
    assert(__Send(NULL, &async, OS_EOK, OS_EUNKNOWN, OS_EUNKNOWN) == OS_EOK);
    assert(g_sends == 1 && g_asyncWaits == 0 && g_sleeps == 0);
    assert(__Send(&late, &async, OS_EINCOMPLETE, OS_EUNKNOWN, OS_EUNKNOWN) == OS_EINCOMPLETE);
    assert(g_sends == 1 && g_asyncWaits == 0 && g_sleeps == 0);

    // The result of the wait does not matter, also not after a timeout. Only the
    // next answer of the kernel counts.
    for (size_t i = 0; i < sizeof(waitResults) / sizeof(waitResults[0]); i++) {
        g_waitStatus = waitResults[i];
        assert(__Send(&late, &async, OS_EFORKED, OS_EFORKED, OS_EOK) == OS_EOK);
        assert(g_sends == 3 && g_asyncWaits == 2 && g_sleeps == 0 && g_waitHasDeadline);
        assert(__Send(&late, &async, OS_EFORKED, OS_ETIMEOUT, OS_EUNKNOWN) == OS_ETIMEOUT);
        assert(g_sends == 2 && g_asyncWaits == 1 && g_waitHasDeadline);
        assert(g_waitUntil.tv_sec == NOW_SECONDS + 5 && g_waitUntil.tv_nsec == 17);
    }

    // Without a free wait record the job sleeps for a millisecond, but not past
    // its deadline.
    g_waitStatus = OS_EOK;
    assert(__Send(&late, &async, OS_EBUSY, OS_EBUSY, OS_EOK) == OS_EOK);
    assert(g_sends == 3 && g_asyncWaits == 0 && g_sleeps == 2);
    assert(g_sleepUntil.tv_sec == NOW_SECONDS + 1 && g_sleepUntil.tv_nsec == 500000);
    assert(__Send(&late, &async, OS_EBUSY, OS_EFORKED, OS_EOK) == OS_EOK);
    assert(g_sends == 3 && g_asyncWaits == 1 && g_sleeps == 1);
    assert(g_sleepUntil.tv_sec == NOW_SECONDS + 1 && g_sleepUntil.tv_nsec == 500000);
    assert(__Send(&soon, &async, OS_EBUSY, OS_EINCOMPLETE, OS_EUNKNOWN) == OS_EINCOMPLETE);
    assert(g_sends == 2 && g_sleeps == 1);
    assert(g_sleepUntil.tv_sec == NOW_SECONDS && g_sleepUntil.tv_nsec == NOW_NSEC + 3);

    // A clock that cannot be read ends the send, so the loop never spins.
    g_clockFails = true;
    assert(__Send(&late, &async, OS_EBUSY, OS_EOK, OS_EUNKNOWN) == OS_EUNKNOWN);
    assert(g_sends == 1 && g_sleeps == 0);
    g_clockFails = false;

    // Without an async context there is no job that could wait.
    assert(__Send(&late, NULL, OS_EOK, OS_EUNKNOWN, OS_EUNKNOWN) == OS_EOK && g_sends == 1);
    assert(__Send(&late, NULL, OS_EBUSY, OS_EUNKNOWN, OS_EUNKNOWN) == OS_EBUSY && g_sends == 1);
    assert(g_asyncWaits == 0 && g_sleeps == 0);
}

int
main(void)
{
    streambuffer_t* stream;
    OSHandle_t endpoint;
    IPCMessageContext_t credentials, expected = {11, 1, 42};
    unsigned char output[16];
    size_t received;
    streambuffer_packet_ctx_t edit;
    OSTimestamp_t deadline = {.Seconds = 1, .Nanoseconds = 0};

    assert(streambuffer_create(512, 0, &stream) == OS_EOK);
    endpoint = (OSHandle_t){.ID = 7, .Payload = stream};
    __Enqueue(stream, expected, sizeof(expected) + 5);
    memset(output, 0xa5, sizeof(output));
    assert(IPCContextRecv(&endpoint, output, sizeof(output), IPC_DONTWAIT, NULL,
        NULL, &credentials, &received) == OS_EOK);
    assert(!memcmp(&credentials, &expected, sizeof(expected)));
    assert(received == 5 && !memcmp(output, "hello", 5) && output[5] == 0xa5);
    __Enqueue(stream, expected, sizeof(expected) + 5);
    assert(IPCContextRecv(&endpoint, output, 2, 0, NULL, NULL, &credentials, &received) == OS_EOK);
    assert(received == 2 && credentials.SenderGlobalHandleID == 42 && !memcmp(output, "he", 2));
    assert(IPCContextRecv(&endpoint, output, sizeof(output), IPC_DONTWAIT, NULL,
        NULL, &credentials, &received) == OS_EOK);
    assert(received == 0 && credentials.SenderGlobalHandleID == UUID_INVALID);

    __Enqueue(stream, expected, 1);
    assert(IPCContextRecv(&endpoint, output, sizeof(output), 0, NULL,
        NULL, &credentials, &received) == OS_EPROTOCOL);
    assert(received == 0 && credentials.SenderGlobalHandleID == UUID_INVALID);
    __Enqueue(stream, (IPCMessageContext_t){0, 0, UUID_INVALID}, sizeof(expected) + 5);
    assert(IPCContextRecv(&endpoint, output, sizeof(output), 0, NULL,
        NULL, &credentials, &received) == OS_EOK);
    assert(received == 5 && credentials.SenderGroupGlobalHandleID == 0);
    __Enqueue(stream, expected, sizeof(expected) + 5);
    assert(IPCContextRecv(&endpoint, output, sizeof(output), 0, NULL,
        NULL, &credentials, &received) == OS_EOK && received == 5);

    // Owner mutation is intentionally within the receiver's trust boundary.
    __Enqueue(stream, expected, sizeof(expected) + 5);
    edit = (streambuffer_packet_ctx_t){._stream = stream,
        ._state = atomic_load(&stream->consumer_index) + sizeof(size_t)};
    expected.Capabilities = 7;
    streambuffer_write_packet_data(&expected, sizeof(expected), &edit);
    assert(IPCContextRecv(&endpoint, output, sizeof(output), 0, NULL,
        NULL, &credentials, &received) == OS_EOK && credentials.Capabilities == 7);

    // A blocking receive on an empty ring ends when the wait reports that the
    // deadline passed. It does not wait again. A disabled ring is not a timeout.
    g_waitResult = OS_ETIMEOUT;
    assert(IPCContextRecv(&endpoint, output, sizeof(output), 0, &deadline,
        NULL, &credentials, &received) == OS_ETIMEOUT);
    assert(received == 0 && credentials.SenderGlobalHandleID == UUID_INVALID);
    g_waitResult = OS_EOK;
    streambuffer_set_option(stream, STREAMBUFFER_DISABLED);
    assert(IPCContextRecv(&endpoint, output, sizeof(output), 0, &deadline,
        NULL, &credentials, &received) == OS_EOK && received == 0);
    streambuffer_clear_option(stream, STREAMBUFFER_DISABLED);

    __TestSendAgain();
    free(stream);
    puts("IPC receive: direct userspace copy, credentials, truncation, framing, deadline, owner writes and sends that wait passed");
    return 0;
}
