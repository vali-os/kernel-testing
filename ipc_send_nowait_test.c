/**
 * Runs the kernel's IPC send on real rings, to check when a send to a full ring
 * waits and when it reads the clock. A deadline that has passed must fail the
 * send at once, without a wait and without a fork of the calling thread. A send
 * that finds room reads no clock. The wait, the clock and the handles are
 * replaced by the test.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <component/timer.h>
#include <ds/ds.h>
#include <ds/streambuffer.h>
#include <ipc_context.h>
#include <memoryspace.h>
#include <os/futex.h>

#define SENDER_ID     23
#define RECEIVER_ID   40 // The first receiver, the next ones follow it.
#define RECEIVERS     3
#define RING_CAPACITY 128
#define NOW_SECONDS   100
#define NOW_NSEC      500

static MSContextSecurity_t g_security = {.GlobalHandleID = 11, .Capabilities = 7};
static streambuffer_t*     g_rings[RECEIVERS];
static streambuffer_t*     g_senderRing;
static const char          g_payload[] = "0123456789abcde";
static const char          g_largePayload[RING_CAPACITY];
static int                 g_references;
static unsigned int        g_notifications[RECEIVERS];
static unsigned int        g_waits;
static unsigned int        g_forks;
static unsigned int        g_clockReads;
static unsigned int        g_tries;
// When set, a ring gets room while a send waits for it. Otherwise the wait ends
// by its deadline.
static bool                g_roomInWait;

void* dsalloc(size_t size) { return malloc(size); }
void  dsfree(void* pointer) { free(pointer); }
void  dswake(OSFutexParameters_t* parameters) { (void)parameters; }

oserr_t
MemorySpaceCopyFromUser(
    _Out_ void*       kernelBuffer,
    _In_  const void* userBuffer,
    _In_  size_t      length)
{
    memcpy(kernelBuffer, userBuffer, length);
    return OS_EOK;
}

MSContextSecurity_t*
MemorySpaceGetSecurityContext(void)
{
    return &g_security;
}

void
SystemTimerGetMonotonicTime(
    _Out_ OSTimestamp_t* time)
{
    g_clockReads++;
    time->Seconds = NOW_SECONDS;
    time->Nanoseconds = NOW_NSEC;
}

oserr_t
LookupHandleByPath(
    _In_  const char* path,
    _Out_ uuid_t*     handle)
{
    (void)path;
    (void)handle;
    assert(!"These tests use handle addresses");
    return OS_ENOENT;
}

oserr_t
SHMAcquireGlobalIPCBuffer(
    _In_  uuid_t handle,
    _Out_ void** mapping)
{
    assert(handle >= RECEIVER_ID && handle < RECEIVER_ID + RECEIVERS);
    g_references++;
    *mapping = g_rings[handle - RECEIVER_ID];
    return OS_EOK;
}

oserr_t
SHMAcquireIPCBufferReference(
    _In_  uuid_t handle,
    _Out_ void** mapping)
{
    assert(handle == SENDER_ID);
    g_references++;
    *mapping = g_senderRing;
    return OS_EOK;
}

oserr_t
ReleaseGlobalHandle(
    _In_ uuid_t handle)
{
    (void)handle;
    g_references--;
    return OS_EOK;
}

oserr_t
MarkHandle(
    _In_ uuid_t       handle,
    _In_ unsigned int events)
{
    assert(events == 1);
    g_notifications[handle - RECEIVER_ID]++;
    return OS_EOK;
}

// Takes one packet from the ring. Returns false when the ring is empty.
static bool
__TakePacket(
    _In_ streambuffer_t* ring)
{
    streambuffer_rw_options_t options = {.flags = STREAMBUFFER_NO_BLOCK};
    streambuffer_packet_ctx_t packet;
    char                      data[sizeof(IPCMessageContext_t) + sizeof(g_payload)];

    if (streambuffer_read_packet_start(ring, &options, &packet) == 0) {
        return false;
    }
    assert(packet._length == sizeof(data));
    streambuffer_read_packet_data(data, sizeof(data), &packet);
    streambuffer_read_packet_end(&packet);
    assert(memcmp(data + sizeof(IPCMessageContext_t), g_payload, sizeof(g_payload)) == 0);
    return true;
}

// The runner makes kernel/ipc.c call this in place of the real function, to
// count how often a send asks for room.
size_t
TestWritePacketStart(
    _In_ streambuffer_t*            stream,
    _In_ size_t                     length,
    _In_ streambuffer_rw_options_t* options,
    _In_ streambuffer_packet_ctx_t* packetCtx)
{
    g_tries++;
    return streambuffer_write_packet_start(stream, length, options, packetCtx);
}

// Stands in for the futex wait of the kernel. A caller with an async context is
// forked. The caller itself then returns at once with OS_EFORKED.
oserr_t
dswait(
    _In_ OSFutexParameters_t* parameters,
    _In_ OSAsyncContext_t*    asyncContext)
{
    if (asyncContext != NULL) {
        g_forks++;
    } else {
        g_waits++;
    }

    if (g_roomInWait) {
        for (int i = 0; i < RECEIVERS; i++) {
            if (parameters->Futex0 == &g_rings[i]->producer_wait_word) {
                assert(__TakePacket(g_rings[i]));
            }
        }
    } else {
        // A caller that forks starts over and would never end here.
        assert(asyncContext == NULL && "a send forked and starts over");
        return OS_ETIMEOUT;
    }
    return asyncContext != NULL ? OS_EFORKED : OS_EOK;
}

static oserr_t
__SendPayload(
    _In_ const char*       payload,
    _In_ size_t            length,
    _In_ int               count,
    _In_ OSTimestamp_t*    deadline,
    _In_ OSAsyncContext_t* asyncContext)
{
    IPCAddress_t  addresses[RECEIVERS];
    IPCMessage_t  messages[RECEIVERS];
    IPCMessage_t* batch[RECEIVERS];
    oserr_t       oserr;

    for (int i = 0; i < count; i++) {
        addresses[i] = (IPCAddress_t)IPC_ADDRESS_HANDLE_INIT(RECEIVER_ID + i);
        messages[i] = (IPCMessage_t){SENDER_ID, &addresses[i], payload, length};
        batch[i] = &messages[i];
    }

    g_waits = 0;
    g_forks = 0;
    g_clockReads = 0;
    g_tries = 0;
    memset(g_notifications, 0, sizeof(g_notifications));
    oserr = IpcContextSendMultiple(batch, count, deadline, asyncContext);
    assert(g_references == 0);
    return oserr;
}

static oserr_t
__Send(
    _In_ int               count,
    _In_ OSTimestamp_t*    deadline,
    _In_ OSAsyncContext_t* asyncContext)
{
    return __SendPayload(g_payload, sizeof(g_payload), count, deadline, asyncContext);
}

static void
__Reset(void)
{
    g_roomInWait = false;
    for (int i = 0; i < RECEIVERS; i++) {
        streambuffer_construct(g_rings[i], RING_CAPACITY, STREAMBUFFER_MULTIPLE_WRITERS | STREAMBUFFER_GLOBAL);
    }
}

// Writes packets until no more fit. Returns the number of packets.
static int
__Fill(
    _In_ streambuffer_t* ring)
{
    streambuffer_rw_options_t options = {.flags = STREAMBUFFER_NO_BLOCK};
    streambuffer_packet_ctx_t packet;
    IPCMessageContext_t       context = {0};
    int                       count = 0;

    while (streambuffer_write_packet_start(ring, sizeof(context) + sizeof(g_payload), &options, &packet) != 0) {
        streambuffer_write_packet_data(&context, sizeof(context), &packet);
        streambuffer_write_packet_data((void*)g_payload, sizeof(g_payload), &packet);
        streambuffer_write_packet_end(&packet);
        count++;
    }
    assert(count > 0);
    return count;
}

static void
__TestPassedDeadline(
    _In_ OSTimestamp_t     deadline,
    _In_ OSAsyncContext_t* asyncContext)
{
    size_t          size = sizeof(streambuffer_t) + RING_CAPACITY;
    streambuffer_t* before = malloc(size);
    int             packets;

    assert(before != NULL);

    // A full ring refuses the message and stays as it was, the wait words
    // included.
    __Reset();
    packets = __Fill(g_rings[0]);
    memcpy(before, g_rings[0], size);
    assert(__Send(1, &deadline, asyncContext) == OS_EINCOMPLETE);
    assert(g_waits == 0 && g_forks == 0 && g_clockReads == 1 && g_tries == 1);
    assert(g_notifications[0] == 0);
    assert(memcmp(before, g_rings[0], size) == 0);

    // With room for one message the same send goes through and reads no clock.
    assert(__TakePacket(g_rings[0]));
    assert(__Send(1, &deadline, asyncContext) == OS_EOK);
    assert(g_waits == 0 && g_forks == 0 && g_notifications[0] == 1);
    assert(g_clockReads == 0 && g_tries == 1);
    for (int i = 0; i < packets; i++) {
        assert(__TakePacket(g_rings[0]));
    }
    assert(!__TakePacket(g_rings[0]));
    free(before);
}

static void
__TestWaits(
    _In_ OSTimestamp_t* deadline)
{
    OSAsyncContext_t async = {0};

    // A send that finds room asks once and reads no clock.
    __Reset();
    assert(__Send(1, deadline, NULL) == OS_EOK);
    assert(g_waits == 0 && g_forks == 0 && g_notifications[0] == 1);
    assert(g_clockReads == 0 && g_tries == 1);

    // A thread waits and sends when it gets room. Only a send with a deadline
    // has a first try and reads the clock.
    __Reset();
    (void)__Fill(g_rings[0]);
    g_roomInWait = true;
    assert(__Send(1, deadline, NULL) == OS_EOK);
    assert(g_waits == 1 && g_forks == 0 && g_notifications[0] == 1);
    assert(g_clockReads == (deadline != NULL ? 1 : 0));
    assert(g_tries == (deadline != NULL ? 2 : 1));

    // A caller with an async context still forks.
    assert(__Send(1, deadline, &async) == OS_EOK);
    assert(g_waits == 0 && g_forks == 1 && g_notifications[0] == 1);

    // Without room the wait of a thread ends by its deadline. The error is the
    // one of a send that did not wait.
    if (deadline != NULL) {
        g_roomInWait = false;
        assert(__Send(1, deadline, NULL) == OS_EINCOMPLETE);
        assert(g_waits == 1 && g_notifications[0] == 0);
    }
}

// The reasons for which a ring refuses a packet for good.
enum Refusal {
    REFUSAL_DISABLED,
    REFUSAL_ENDED,
    REFUSAL_TOO_LARGE,
    REFUSAL_COUNT
};

// A send that is refused for good fails like one to a full ring. It never waits,
// also when its deadline lies ahead and it tries twice.
static void
__TestRefusedForGood(
    _In_ OSTimestamp_t*    deadline,
    _In_ unsigned int      expectedTries,
    _In_ OSAsyncContext_t* asyncContext)
{
    const char* payload;
    size_t      length;

    for (enum Refusal refusal = REFUSAL_DISABLED; refusal < REFUSAL_COUNT; refusal++) {
        payload = g_payload;
        length = sizeof(g_payload);

        __Reset();
        if (refusal == REFUSAL_DISABLED) {
            streambuffer_set_option(g_rings[0], STREAMBUFFER_DISABLED);
        } else if (refusal == REFUSAL_ENDED) {
            streambuffer_end(g_rings[0]);
        } else {
            payload = g_largePayload;
            length = sizeof(g_largePayload);
        }

        assert(__SendPayload(payload, length, 1, deadline, asyncContext) == OS_EINCOMPLETE);
        assert(g_waits == 0 && g_forks == 0 && g_notifications[0] == 0);
        assert(g_tries == expectedTries);
        assert(g_clockReads == (deadline != NULL ? 1 : 0));
        assert(atomic_load(&g_rings[0]->producer_index) == 0);
    }
}

static void
__TestBatch(
    _In_ OSTimestamp_t* future)
{
    OSTimestamp_t    deadline = {.Seconds = 0, .Nanoseconds = 1};
    OSAsyncContext_t async = {0};

    // Every message of the batch waits for room. The clock is read for the first
    // one only.
    __Reset();
    for (int i = 0; i < RECEIVERS; i++) {
        (void)__Fill(g_rings[i]);
    }
    g_roomInWait = true;
    assert(__Send(RECEIVERS, future, NULL) == OS_EOK);
    assert(g_waits == RECEIVERS && g_clockReads == 1 && g_tries == 2 * RECEIVERS);

    // A batch stops at the first message that is refused. The messages before it
    // stay sent and the ones after it are not tried.

    __Reset();
    (void)__Fill(g_rings[1]);
    assert(__Send(RECEIVERS, &deadline, &async) == OS_EINCOMPLETE);
    assert(g_waits == 0 && g_forks == 0 && g_clockReads == 1 && g_tries == 2);
    assert(g_notifications[0] == 1 && g_notifications[1] == 0 && g_notifications[2] == 0);
    assert(__TakePacket(g_rings[0]) && !__TakePacket(g_rings[0]));
    assert(!__TakePacket(g_rings[2]));
}

int
main(void)
{
    const OSTimestamp_t passed[] = {
        {.Seconds = 0, .Nanoseconds = 0},
        {.Seconds = 0, .Nanoseconds = 1},
        {.Seconds = NOW_SECONDS, .Nanoseconds = NOW_NSEC - 1},
        {.Seconds = NOW_SECONDS, .Nanoseconds = NOW_NSEC},
    };
    OSTimestamp_t       past = {.Seconds = 0, .Nanoseconds = 1};
    OSTimestamp_t       future = {.Seconds = NOW_SECONDS, .Nanoseconds = NOW_NSEC + 1};
    OSAsyncContext_t    async = {0};

    assert(streambuffer_create(RING_CAPACITY, 0, &g_senderRing) == OS_EOK);
    for (int i = 0; i < RECEIVERS; i++) {
        assert(streambuffer_create(RING_CAPACITY, 0, &g_rings[i]) == OS_EOK);
    }

    for (size_t i = 0; i < sizeof(passed) / sizeof(passed[0]); i++) {
        __TestPassedDeadline(passed[i], NULL);
        __TestPassedDeadline(passed[i], &async);
    }
    __TestWaits(&future);
    __TestWaits(NULL);
    __TestRefusedForGood(&past, 1, NULL);
    __TestRefusedForGood(&past, 1, &async);
    __TestRefusedForGood(&future, 2, NULL);
    __TestRefusedForGood(&future, 2, &async);
    __TestRefusedForGood(NULL, 1, NULL);
    __TestBatch(&future);

    for (int i = 0; i < RECEIVERS; i++) {
        free(g_rings[i]);
    }
    free(g_senderRing);
    puts("IPC send without a wait: passed and future deadlines, full and refusing rings, clock reads, references and batches passed");
    return 0;
}
