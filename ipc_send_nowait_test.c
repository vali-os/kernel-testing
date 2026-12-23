/**
 * Runs the kernel's IPC send on real rings, to check when a send to a full ring
 * waits and when it reads the clock. A deadline that has passed must fail the
 * send at once, without a wait. A send that finds room reads no clock. A send
 * with an async context waits at most once, through a wait record. It then
 * returns to its caller with nothing written and no handle reference left. The
 * wait, the clock and the handles are replaced by the test.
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
static int                 g_receiverReferences;
static int                 g_senderReferences;
static unsigned int        g_notifications[RECEIVERS];
static unsigned int        g_waits;
static unsigned int        g_records;
static unsigned int        g_clockReads;
static unsigned int        g_tries;
// When set, a ring gets room while a thread waits for it. Otherwise the wait ends
// by its deadline.
static bool                g_roomInWait;
// When set, the ring gets room right after a try that found none.
static bool                g_roomAfterTry;
// What a wait with an async context returns. A wait record is linked for
// OS_EFORKED only. With OS_EINTERRUPTED the ring also gets room, as that result
// means that a reader changed the ring right before the wait.
static oserr_t             g_recordResult = OS_EFORKED;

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
    g_receiverReferences++;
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
    g_senderReferences++;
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
    size_t reserved;

    g_tries++;
    assert(g_tries <= 2 * RECEIVERS && "a send starts over without end");
    reserved = streambuffer_write_packet_start(stream, length, options, packetCtx);
    if (reserved == 0 && g_roomAfterTry) {
        g_roomAfterTry = false;
        assert(__TakePacket(stream));
    }
    return reserved;
}

// Makes room in the ring that a wait is for.
static void
__MakeRoom(
    _In_ OSFutexParameters_t* parameters)
{
    for (int i = 0; i < RECEIVERS; i++) {
        if (parameters->Futex0 == &g_rings[i]->producer_wait_word) {
            assert(__TakePacket(g_rings[i]));
            return;
        }
    }
    assert(!"a send waits on a word that is not of its receiver");
}

// Stands in for the futex wait of the kernel. A caller with an async context
// does not sleep. It gets a wait record and OS_EFORKED, and the ring is still
// full then, so a send that starts over comes here again.
oserr_t
dswait(
    _In_ OSFutexParameters_t* parameters,
    _In_ OSAsyncContext_t*    asyncContext)
{
    if (asyncContext != NULL) {
        g_records++;
        assert(g_records == 1 && "a send with an async context waited twice");
        if (g_recordResult == OS_EINTERRUPTED) {
            __MakeRoom(parameters);
        }
        return g_recordResult;
    }

    g_waits++;
    if (!g_roomInWait) {
        return OS_ETIMEOUT;
    }
    __MakeRoom(parameters);
    return OS_EOK;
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
    g_records = 0;
    g_receiverReferences = 0;
    g_senderReferences = 0;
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
    g_roomAfterTry = false;
    g_recordResult = OS_EFORKED;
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
    assert(__Send(1, &deadline, asyncContext) == OS_ETIMEOUT);
    assert(g_waits == 0 && g_records == 0 && g_clockReads == 1 && g_tries == 1);
    assert(g_notifications[0] == 0);
    assert(memcmp(before, g_rings[0], size) == 0);

    // With room for one message the same send goes through and reads no clock.
    assert(__TakePacket(g_rings[0]));
    assert(__Send(1, &deadline, asyncContext) == OS_EOK);
    assert(g_waits == 0 && g_records == 0 && g_notifications[0] == 1);
    assert(g_clockReads == 0 && g_tries == 1);
    for (int i = 0; i < packets; i++) {
        assert(__TakePacket(g_rings[0]));
    }
    assert(!__TakePacket(g_rings[0]));
    free(before);
}

// A send without a deadline never waits. It reports a full ring, reads no clock, links
// no wait record and gives its references back.
static void
__TestNoDeadline(
    _In_ OSAsyncContext_t* asyncContext)
{
    size_t          size = sizeof(streambuffer_t) + RING_CAPACITY;
    streambuffer_t* before = malloc(size);

    assert(before != NULL);
    __Reset();
    (void)__Fill(g_rings[0]);
    memcpy(before, g_rings[0], size);
    assert(__Send(1, NULL, asyncContext) == OS_EBUSY);
    assert(g_waits == 0 && g_records == 0 && g_clockReads == 0 && g_tries == 1);
    assert(g_receiverReferences == 1 && g_senderReferences == 1);
    assert(g_notifications[0] == 0);
    assert(memcmp(before, g_rings[0], size) == 0);
    free(before);

    // With room the message is sent.
    assert(__TakePacket(g_rings[0]));
    assert(__Send(1, NULL, asyncContext) == OS_EOK);
    assert(g_waits == 0 && g_records == 0 && g_clockReads == 0 && g_tries == 1);
    assert(g_notifications[0] == 1);

    // The first message of a batch reports the full ring. After it the first message
    // is in its ring, so the caller must not send the batch again.
    __Reset();
    (void)__Fill(g_rings[0]);
    assert(__Send(RECEIVERS, NULL, asyncContext) == OS_EBUSY);
    assert(g_tries == 1 && !__TakePacket(g_rings[1]));
    __Reset();
    (void)__Fill(g_rings[1]);
    assert(__Send(RECEIVERS, NULL, asyncContext) == OS_EINCOMPLETE);
    assert(g_waits == 0 && g_records == 0 && g_clockReads == 0 && g_tries == 2);
    assert(g_notifications[0] == 1 && g_notifications[1] == 0 && g_notifications[2] == 0);
}

static void
__TestWaits(
    _In_ OSTimestamp_t* deadline)
{
    // A send that finds room asks once and reads no clock.
    __Reset();
    assert(__Send(1, deadline, NULL) == OS_EOK);
    assert(g_waits == 0 && g_records == 0 && g_notifications[0] == 1);
    assert(g_clockReads == 0 && g_tries == 1);

    // A thread waits and sends when it gets room.
    __Reset();
    (void)__Fill(g_rings[0]);
    g_roomInWait = true;
    assert(__Send(1, deadline, NULL) == OS_EOK);
    assert(g_waits == 1 && g_records == 0 && g_notifications[0] == 1);
    assert(g_clockReads == 1);
    assert(g_tries == 2);

    // Without room the wait of a thread ends by its deadline. The error is the
    // one of a send that did not wait.
    g_roomInWait = false;
    assert(__Send(1, deadline, NULL) == OS_ETIMEOUT);
    assert(g_waits == 1 && g_notifications[0] == 0);
}

// A send with an async context to a full ring. It waits once, reports what the
// caller must do and leaves nothing behind.
static void
__TestAsyncWaits(
    _In_ OSTimestamp_t* deadline)
{
    OSAsyncContext_t async = {0};
    unsigned int     producer;
    unsigned int     consumer;
    int              packets;

    // The wait has a record now. The send takes no room and gives both of its
    // references back.
    __Reset();
    packets = __Fill(g_rings[0]);
    producer = atomic_load(&g_rings[0]->producer_index);
    consumer = atomic_load(&g_rings[0]->consumer_index);
    assert(__Send(1, deadline, &async) == OS_EFORKED);
    assert(g_waits == 0 && g_records == 1 && g_tries == 1 && g_clockReads == 1);
    assert(g_receiverReferences == 1 && g_senderReferences == 1);
    assert(g_notifications[0] == 0);
    assert(atomic_load(&g_rings[0]->producer_index) == producer);
    assert(atomic_load(&g_rings[0]->producer_comitted_index) == producer);
    assert(atomic_load(&g_rings[0]->consumer_index) == consumer);

    // Without a free record the caller is told to try again.
    g_recordResult = OS_ENOTSUPPORTED;
    assert(__Send(1, deadline, &async) == OS_EBUSY);
    assert(g_records == 1 && g_tries == 1 && g_clockReads == 1 && g_notifications[0] == 0);
    assert(atomic_load(&g_rings[0]->producer_index) == producer);

    // Any other failure of the wait fails the send.
    g_recordResult = OS_EOOM;
    assert(__Send(1, deadline, &async) == OS_EINCOMPLETE);
    assert(g_records == 1 && g_tries == 1 && g_notifications[0] == 0);

    // The caller sends again once there is room. The message is there once.
    assert(__TakePacket(g_rings[0]));
    assert(__Send(1, deadline, &async) == OS_EOK);
    assert(g_records == 0 && g_tries == 1 && g_clockReads == 0 && g_notifications[0] == 1);
    for (int i = 0; i < packets; i++) {
        assert(__TakePacket(g_rings[0]));
    }
    assert(!__TakePacket(g_rings[0]));

    // Room that comes after the failed try is seen before the wait.
    __Reset();
    (void)__Fill(g_rings[0]);
    g_roomAfterTry = true;
    assert(__Send(1, deadline, &async) == OS_EOK);
    assert(g_records == 0 && g_tries == 2 && g_clockReads == 1 && g_notifications[0] == 1);

    // Room that comes right before the record is linked ends the wait at once.
    g_recordResult = OS_EINTERRUPTED;
    assert(__Send(1, deadline, &async) == OS_EOK);
    assert(g_records == 1 && g_tries == 2 && g_clockReads == 1 && g_notifications[0] == 1);
}

// The reasons for which a ring refuses a packet for good.
enum Refusal {
    REFUSAL_DISABLED,
    REFUSAL_ENDED,
    REFUSAL_TOO_LARGE,
    REFUSAL_COUNT
};

// A send that is refused for good fails like one to a full ring. It never waits,
// also when its deadline lies ahead. Then the error tells that waiting is no use.
static void
__TestRefusedForGood(
    _In_ OSTimestamp_t*    deadline,
    _In_ OSAsyncContext_t* asyncContext,
    _In_ oserr_t           expected)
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

        assert(__SendPayload(payload, length, 1, deadline, asyncContext) == expected);
        assert(g_waits == 0 && g_records == 0 && g_notifications[0] == 0);
        assert(g_tries == 1);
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
    assert(__Send(RECEIVERS, &deadline, NULL) == OS_EINCOMPLETE);
    assert(g_waits == 0 && g_records == 0 && g_clockReads == 1 && g_tries == 2);
    assert(g_notifications[0] == 1 && g_notifications[1] == 0 && g_notifications[2] == 0);
    assert(__TakePacket(g_rings[0]) && !__TakePacket(g_rings[0]));
    assert(!__TakePacket(g_rings[2]));

    // With an async context only the first message may wait. A later one ends the
    // batch without a wait and without a look at the clock.
    __Reset();
    (void)__Fill(g_rings[1]);
    assert(__Send(RECEIVERS, future, &async) == OS_EINCOMPLETE);
    assert(g_records == 0 && g_clockReads == 0 && g_tries == 2);
    assert(g_notifications[0] == 1 && g_notifications[1] == 0 && g_notifications[2] == 0);
    assert(__TakePacket(g_rings[0]) && !__TakePacket(g_rings[0]));

    // When the first one waits, no message of the batch is sent.
    __Reset();
    (void)__Fill(g_rings[0]);
    assert(__Send(RECEIVERS, future, &async) == OS_EFORKED);
    assert(g_records == 1 && g_tries == 1);
    assert(g_notifications[0] == 0 && g_notifications[1] == 0 && g_notifications[2] == 0);
    assert(!__TakePacket(g_rings[1]) && !__TakePacket(g_rings[2]));

    // With room for every message the batch goes through.
    __Reset();
    assert(__Send(RECEIVERS, future, &async) == OS_EOK);
    assert(g_records == 0 && g_clockReads == 0 && g_tries == RECEIVERS);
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
    __TestNoDeadline(NULL);
    __TestNoDeadline(&async);
    __TestAsyncWaits(&future);
    __TestRefusedForGood(&past, NULL, OS_ETIMEOUT);
    __TestRefusedForGood(&past, &async, OS_ETIMEOUT);
    __TestRefusedForGood(&future, NULL, OS_EINCOMPLETE);
    __TestRefusedForGood(&future, &async, OS_EINCOMPLETE);
    __TestRefusedForGood(NULL, NULL, OS_EBUSY);
    __TestRefusedForGood(NULL, &async, OS_EBUSY);
    __TestBatch(&future);

    for (int i = 0; i < RECEIVERS; i++) {
        free(g_rings[i]);
    }
    free(g_senderRing);
    puts("IPC send without a wait: passed and future deadlines, full and refusing rings, clock reads, wait records, references and batches passed");
    return 0;
}
