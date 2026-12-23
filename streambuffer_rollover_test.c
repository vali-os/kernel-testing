#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <ds/streambuffer.h>
#include <os/futex.h>

#define CAPACITY 4056
#define WRITERS 4
#define PACKETS 5000

// Number of bytes that pass one at a time through a nearly empty or nearly
// full pipe in the thread checks, and the number of rounds of the races
// against streambuffer_end.
#define PING_BYTES   100000
#define END_ROUNDS   2000

// Seconds before a test that hangs is stopped. A whole run takes a few.
#define WATCHDOG_SECONDS 20

// The header before the wait words were named. The wait words, the atomic
// options and the end flag must not move anything, because the kernel and
// processes share this header in memory.
struct streambuffer_old_layout {
    size_t       capacity;
    unsigned int options;
    int          consumer_count;
    unsigned int consumer_index;
    unsigned int consumer_comitted_index;
    int          producer_count;
    unsigned int producer_index;
    unsigned int producer_comitted_index;
    uint8_t      buffer[];
};
_Static_assert(sizeof(streambuffer_t) == sizeof(struct streambuffer_old_layout), "streambuffer_t changed size");
_Static_assert(offsetof(streambuffer_t, options) == offsetof(struct streambuffer_old_layout, options), "options moved");
_Static_assert(offsetof(streambuffer_t, consumer_wait_word) == offsetof(struct streambuffer_old_layout, consumer_count), "consumer_wait_word moved");
_Static_assert(offsetof(streambuffer_t, consumer_index) == offsetof(struct streambuffer_old_layout, consumer_index), "consumer_index moved");
_Static_assert(offsetof(streambuffer_t, consumer_comitted_index) == offsetof(struct streambuffer_old_layout, consumer_comitted_index), "consumer_comitted_index moved");
_Static_assert(offsetof(streambuffer_t, producer_wait_word) == offsetof(struct streambuffer_old_layout, producer_count), "producer_wait_word moved");
_Static_assert(offsetof(streambuffer_t, producer_index) == offsetof(struct streambuffer_old_layout, producer_index), "producer_index moved");
_Static_assert(offsetof(streambuffer_t, producer_comitted_index) == offsetof(struct streambuffer_old_layout, producer_comitted_index), "producer_comitted_index moved");
_Static_assert(offsetof(streambuffer_t, buffer) == offsetof(struct streambuffer_old_layout, buffer), "buffer moved");

static streambuffer_rw_options_t g_options = {.flags = STREAMBUFFER_NO_BLOCK};
static streambuffer_rw_options_t g_peek = {.flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_PEEK};
static streambuffer_t* g_stream;
static atomic_uint g_seen[WRITERS * PACKETS];

void* dsalloc(size_t size) { return malloc(size); }
void dsfree(void* pointer) { free(pointer); }

// What the fake dswait does.
enum wait_mode {
    // Nothing may wait. A wait fails the test.
    WAIT_MODE_FORBIDDEN,
    // Every wait reports that its deadline passed.
    WAIT_MODE_TIMEOUT,
    // A wait runs g_waitHook once, then compares the word as the kernel does.
    // When the word still holds the expected value, the caller would sleep
    // after the wake that the hook did, and the test fails.
    WAIT_MODE_HOOK,
    // A wait sleeps on a condition variable until a dswake, as the kernel
    // futex does. A sleep that is never woken fails the test.
    WAIT_MODE_HOST_FUTEX
};

// The wait mode is set while no other thread runs.
static enum wait_mode g_waitMode = WAIT_MODE_FORBIDDEN;
static unsigned int   g_waits;
static atomic_int*    g_lastWaitWord;
static void           (*g_waitHook)(void);

// Wakes are counted in every mode. The word and count of the last wake are
// only kept by single-threaded checks.
static atomic_uint    g_wakes;
static atomic_int*    g_lastWakeWord;
static int            g_lastWakeCount;

static pthread_mutex_t g_futexLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_futexCondition = PTHREAD_COND_INITIALIZER;

static oserr_t
__HookWait(OSFutexParameters_t* parameters)
{
    void (*hook)(void) = g_waitHook;

    g_waits++;
    g_lastWaitWord = parameters->Futex0;
    assert(hook != NULL && "A sleeper waited again after the stream changed");
    assert((parameters->Expected0 & 1) != 0 && "A sleeper must expect the word with its own bit set");
    assert(atomic_load(parameters->Futex0) == parameters->Expected0 && "A sleeper must expect the word it announced on");
    g_waitHook = NULL;
    hook();
    assert(atomic_load(parameters->Futex0) != parameters->Expected0 && "The sleeper would sleep after its wake");
    return OS_EINTERRUPTED;
}

static oserr_t
__HostFutexWait(OSFutexParameters_t* parameters)
{
    struct timespec deadline;
    int             result = 0;

    assert(pthread_mutex_lock(&g_futexLock) == 0);
    if (atomic_load(parameters->Futex0) != parameters->Expected0) {
        assert(pthread_mutex_unlock(&g_futexLock) == 0);
        return OS_EINTERRUPTED;
    }
    assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
    deadline.tv_sec += 3;
    result = pthread_cond_timedwait(&g_futexCondition, &g_futexLock, &deadline);
    assert(pthread_mutex_unlock(&g_futexLock) == 0);
    assert(result != ETIMEDOUT && "A sleeper was never woken: its wake was lost");
    assert(result == 0);
    return OS_EOK;
}

oserr_t dswait(OSFutexParameters_t* parameters, OSAsyncContext_t* context)
{
    (void)context;
    switch (g_waitMode) {
        case WAIT_MODE_TIMEOUT:
            g_waits++;
            g_lastWaitWord = parameters->Futex0;
            return OS_ETIMEOUT;
        case WAIT_MODE_HOOK:
            return __HookWait(parameters);
        case WAIT_MODE_HOST_FUTEX:
            return __HostFutexWait(parameters);
        default:
            assert(!"Tests must never enter blocking stream helpers");
            return OS_EUNKNOWN;
    }
}

void dswake(OSFutexParameters_t* parameters)
{
    atomic_fetch_add(&g_wakes, 1);
    if (g_waitMode != WAIT_MODE_HOST_FUTEX) {
        g_lastWakeWord = parameters->Futex0;
        g_lastWakeCount = parameters->Expected0;
        return;
    }
    assert(pthread_mutex_lock(&g_futexLock) == 0);
    assert(pthread_cond_broadcast(&g_futexCondition) == 0);
    assert(pthread_mutex_unlock(&g_futexLock) == 0);
}

static void
__ResetWith(unsigned int index, unsigned int options)
{
    streambuffer_construct(g_stream, CAPACITY, options);
    atomic_store(&g_stream->producer_index, index);
    atomic_store(&g_stream->producer_comitted_index, index);
    atomic_store(&g_stream->consumer_index, index);
    atomic_store(&g_stream->consumer_comitted_index, index);
}

static void
__Reset(unsigned int index)
{
    __ResetWith(index, STREAMBUFFER_MULTIPLE_READERS | STREAMBUFFER_MULTIPLE_WRITERS);
}

static void
__CheckRollover(void)
{
    unsigned char input[CAPACITY];
    unsigned char output[CAPACITY];
    streambuffer_packet_ctx_t packet;
    unsigned int limit = (UINT_MAX / CAPACITY) * CAPACITY;
    size_t available;
    size_t index;
    size_t length = CAPACITY - sizeof(size_t);

    for (index = 0; index < sizeof(input); index++) {
        input[index] = (unsigned char)(index * 37);
    }
    // Split the size prefix itself across rollover, then fill every ring byte.
    __Reset(limit - 3);
    assert(streambuffer_write_packet_start(g_stream, length, &g_options, &packet) == length);
    streambuffer_write_packet_data(input, 19, &packet);
    streambuffer_write_packet_data(input + 19, length - 19, &packet);
    streambuffer_write_packet_end(&packet);
    streambuffer_get_bytes_available_out(g_stream, &available);
    assert(available == 0);
    assert(streambuffer_write_packet_start(g_stream, 1, &g_options, &packet) == 0);
    assert(streambuffer_read_packet_start(g_stream, &g_options, &packet) == length);
    streambuffer_read_packet_data(output, 31, &packet);
    streambuffer_read_packet_data(output + 31, length - 31, &packet);
    streambuffer_read_packet_end(&packet);
    assert(!memcmp(input, output, length));
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 0);
    streambuffer_get_bytes_available_out(g_stream, &available);
    assert(available == CAPACITY);

    __Reset(limit - 11);
    assert(streambuffer_stream_out(g_stream, input, CAPACITY, &g_options) == CAPACITY);
    assert(streambuffer_stream_in(g_stream, output, CAPACITY, &g_options) == CAPACITY);
    assert(!memcmp(input, output, CAPACITY));

    // A peek returns the next bytes across rollover without removing them, so
    // the following read returns the same bytes. A peek on too few bytes reads nothing.
    __Reset(limit - 5);
    assert(streambuffer_stream_out(g_stream, input, 24, &g_options) == 24);
    memset(output, 0, sizeof(output));
    assert(streambuffer_stream_in(g_stream, output, 24, &g_peek) == 24);
    assert(!memcmp(input, output, 24));
    assert(streambuffer_stream_in(g_stream, output, 25, &g_peek) == 0);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 24);
    memset(output, 0, sizeof(output));
    assert(streambuffer_stream_in(g_stream, output, 24, &g_options) == 24);
    assert(!memcmp(input, output, 24));
    assert(streambuffer_stream_in(g_stream, output, 24, &g_peek) == 0);

    // Overwrite truncates old bytes; both its reservation and commit roll over.
    __Reset(limit - 3);
    streambuffer_set_option(g_stream, STREAMBUFFER_OVERWRITE_ENABLED);
    assert(streambuffer_stream_out(g_stream, input, CAPACITY, &g_options) == CAPACITY);
    assert(streambuffer_stream_out(g_stream, input, 17, &g_options) == 17);
    assert(streambuffer_stream_in(g_stream, output, CAPACITY, &g_options) == CAPACITY);
    assert(!memcmp(input + 17, output, CAPACITY - 17));
    assert(!memcmp(input, output + CAPACITY - 17, 17));
}

// Spans give the place of packet bytes in the ring without copying them. A
// packet is written through spans across the end of the ring and read back
// with the copying calls, then the other way around. The size prefix of the
// packet is split across counter rollover as well.
static void
__CheckPacketSpans(void)
{
    unsigned char input[200];
    unsigned char output[200];
    streambuffer_packet_ctx_t packet;
    streambuffer_packet_ctx_t before;
    streambuffer_span_t spans[2];
    unsigned int limit = (UINT_MAX / CAPACITY) * CAPACITY;
    size_t index;
    size_t offset;
    int count;
    int i;

    for (index = 0; index < sizeof(input); index++) {
        input[index] = (unsigned char)(index * 13 + 7);
    }

    // The packet starts 60 bytes before the end of the ring. After 10 copied
    // bytes, the next 185 bytes are 42 at the end and 143 at the start, and
    // the last 5 are copied again from where the spans left the context.
    __Reset(limit - 60);
    assert(streambuffer_write_packet_start(g_stream, sizeof(input), &g_options, &packet) == sizeof(input));
    streambuffer_write_packet_data(input, 10, &packet);
    before = packet;
    assert(streambuffer_packet_spans(&packet, 0, spans) == 0);
    assert(packet._state == before._state);
    count = streambuffer_packet_spans(&packet, sizeof(input) - 15, spans);
    assert(count == 2);
    assert(spans[0].length == 60 - sizeof(size_t) - 10 && spans[0].data == &g_stream->buffer[CAPACITY - spans[0].length]);
    assert(spans[1].data == &g_stream->buffer[0] && spans[0].length + spans[1].length == sizeof(input) - 15);
    for (i = 0, offset = 10; i < count; offset += spans[i].length, i++) {
        memcpy(spans[i].data, input + offset, spans[i].length);
    }
    streambuffer_write_packet_data(input + sizeof(input) - 5, 5, &packet);
    streambuffer_write_packet_end(&packet);
    assert(streambuffer_read_packet_start(g_stream, &g_options, &packet) == sizeof(input));
    streambuffer_read_packet_data(output, sizeof(output), &packet);
    streambuffer_read_packet_end(&packet);
    assert(!memcmp(input, output, sizeof(input)));

    // Read through spans, after a copied part. The context moves on, so the
    // last bytes are copied from the right place.
    assert(streambuffer_write_packet_start(g_stream, sizeof(input), &g_options, &packet) == sizeof(input));
    streambuffer_write_packet_data(input, sizeof(input), &packet);
    streambuffer_write_packet_end(&packet);
    memset(output, 0, sizeof(output));
    assert(streambuffer_read_packet_start(g_stream, &g_options, &packet) == sizeof(input));
    streambuffer_read_packet_data(output, 3, &packet);
    count = streambuffer_packet_spans(&packet, sizeof(input) - 5, spans);
    for (i = 0, offset = 3; i < count; offset += spans[i].length, i++) {
        memcpy(output + offset, spans[i].data, spans[i].length);
    }
    streambuffer_read_packet_data(output + sizeof(input) - 2, 2, &packet);
    streambuffer_read_packet_end(&packet);
    assert(!memcmp(input, output, sizeof(input)));

    // Bytes that do not wrap are one span.
    __Reset(limit - 1000);
    assert(streambuffer_write_packet_start(g_stream, sizeof(input), &g_options, &packet) == sizeof(input));
    assert(streambuffer_packet_spans(&packet, sizeof(input), spans) == 1);
    assert(spans[0].length == sizeof(input));
    memcpy(spans[0].data, input, sizeof(input));
    streambuffer_write_packet_end(&packet);
    assert(streambuffer_read_packet_start(g_stream, &g_options, &packet) == sizeof(input));
    streambuffer_read_packet_data(output, sizeof(output), &packet);
    streambuffer_read_packet_end(&packet);
    assert(!memcmp(input, output, sizeof(input)));
}

static void*
__WritePackets(void* argument)
{
    unsigned int writer = (unsigned int)(uintptr_t)argument;
    unsigned int index;
    unsigned int payload[9];
    streambuffer_packet_ctx_t packet;

    for (index = 0; index < PACKETS; index++) {
        payload[0] = writer * PACKETS + index;
        for (size_t word = 1; word < 9; word++) {
            payload[word] = payload[0] ^ (unsigned int)(word * 0x1234567);
        }
        while (!streambuffer_write_packet_start(g_stream, sizeof(payload), &g_options, &packet)) {
            sched_yield();
        }
        streambuffer_write_packet_data(payload, sizeof(payload), &packet);
        streambuffer_write_packet_end(&packet);
    }
    return NULL;
}

static void*
__ReadPackets(void* argument)
{
    unsigned int index;
    unsigned int payload[9];
    streambuffer_packet_ctx_t packet;
    size_t length;
    (void)argument;

    for (index = 0; index < PACKETS; index++) {
        do {
            length = streambuffer_read_packet_start(g_stream, &g_options, &packet);
            if (length == 0) {
                sched_yield();
            }
        } while (length == 0);
        assert(length == sizeof(payload));
        streambuffer_read_packet_data(payload, sizeof(payload), &packet);
        streambuffer_read_packet_end(&packet);
        assert(payload[0] < WRITERS * PACKETS);
        for (size_t word = 1; word < 9; word++) {
            assert(payload[word] == (payload[0] ^ (unsigned int)(word * 0x1234567)));
        }
        assert(atomic_fetch_add(&g_seen[payload[0]], 1) == 0);
    }
    return NULL;
}

// A blocking call whose wait reports that the deadline passed waits once and
// returns what it did so far. It does not wait again.
static void
__CheckDeadlines(void)
{
    OSTimestamp_t             deadline = {.Seconds = 1, .Nanoseconds = 0};
    streambuffer_rw_options_t options = {.flags = 0, .deadline = &deadline};
    streambuffer_rw_options_t fill = {.flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL};
    streambuffer_packet_ctx_t packet;
    unsigned char             data[CAPACITY];

    memset(data, 0x42, sizeof(data));
    g_waitMode = WAIT_MODE_TIMEOUT;
    g_waits = 0;

    // An empty ring: nothing to read.
    __Reset(0);
    assert(streambuffer_stream_in(g_stream, data, 16, &options) == 0 && g_waits == 1);
    assert(streambuffer_read_packet_start(g_stream, &options, &packet) == 0 && g_waits == 2);

    // A full ring: no room to write.
    assert(streambuffer_stream_out(g_stream, data, sizeof(data), &fill) > 0);
    assert(streambuffer_stream_out(g_stream, data, 16, &options) == 0 && g_waits == 3);
    assert(streambuffer_write_packet_start(g_stream, 16, &options, &packet) == 0 && g_waits == 4);

    g_waitMode = WAIT_MODE_FORBIDDEN;
    __Reset(0);
}

static streambuffer_rw_options_t g_block = {.flags = 0};
static streambuffer_rw_options_t g_blockPartial = {.flags = STREAMBUFFER_ALLOW_PARTIAL};
static streambuffer_rw_options_t g_blockPeek = {.flags = STREAMBUFFER_PEEK};

static void
__FillPattern(unsigned char* data, size_t length, unsigned int seed)
{
    size_t index;

    for (index = 0; index < length; index++) {
        data[index] = (unsigned char)(index * 29 + seed);
    }
}

// Copies the bytes of count spans to output, in order, and returns how many
// bytes that was.
static size_t
__CopyFromSpans(const streambuffer_span_t* spans, int count, unsigned char* output)
{
    size_t copied = 0;
    int    i;

    for (i = 0; i < count; i++) {
        memcpy(output + copied, spans[i].data, spans[i].length);
        copied += spans[i].length;
    }
    return copied;
}

static void
__CopyToSpans(const streambuffer_span_t* spans, int count, const unsigned char* input)
{
    size_t copied = 0;
    int    i;

    for (i = 0; i < count; i++) {
        memcpy(spans[i].data, input + copied, spans[i].length);
        copied += spans[i].length;
    }
}

// Peeks at a stream whose oldest readable byte is 10 bytes before the end of
// the ring, then removes the bytes. start is the index of that byte, so the
// same checks run with and without counter rollover.
static void
__CheckPeekAndConsume(unsigned int start)
{
    unsigned char       input[100];
    unsigned char       output[100];
    streambuffer_span_t spans[2];
    unsigned int        producer;
    unsigned int        consumer;
    size_t              available;

    __FillPattern(input, sizeof(input), 3);
    __ResetWith(start, 0);
    assert(streambuffer_stream_out(g_stream, input, sizeof(input), &g_options) == sizeof(input));
    producer = atomic_load(&g_stream->producer_comitted_index);
    consumer = atomic_load(&g_stream->consumer_index);

    // A length of zero, and ranges past the readable bytes, give no spans.
    assert(streambuffer_stream_peek_spans(g_stream, 0, 0, spans) == 0);
    assert(streambuffer_stream_peek_spans(g_stream, 101, 0, spans) == 0);
    assert(streambuffer_stream_peek_spans(g_stream, 0, 101, spans) == 0);
    assert(streambuffer_stream_peek_spans(g_stream, 100, 1, spans) == 0);
    assert(streambuffer_stream_peek_spans(g_stream, 99, 2, spans) == 0);
    assert(streambuffer_stream_peek_spans(g_stream, SIZE_MAX, 1, spans) == 0);
    assert(streambuffer_stream_peek_spans(g_stream, 1, SIZE_MAX, spans) == 0);

    // All bytes: 10 at the end of the ring and 90 at its start.
    assert(streambuffer_stream_peek_spans(g_stream, 0, 100, spans) == 2);
    assert(spans[0].data == &g_stream->buffer[CAPACITY - 10] && spans[0].length == 10);
    assert(spans[1].data == &g_stream->buffer[0] && spans[1].length == 90);
    assert(__CopyFromSpans(spans, 2, output) == 100 && !memcmp(output, input, 100));

    // With an offset past the end of the ring the bytes are one span. With a
    // smaller offset they still wrap.
    assert(streambuffer_stream_peek_spans(g_stream, 20, 30, spans) == 1);
    assert(spans[0].data == &g_stream->buffer[10] && spans[0].length == 30);
    assert(!memcmp(spans[0].data, input + 20, 30));
    assert(streambuffer_stream_peek_spans(g_stream, 5, 10, spans) == 2);
    assert(spans[0].data == &g_stream->buffer[CAPACITY - 5] && spans[0].length == 5);
    assert(spans[1].data == &g_stream->buffer[0] && spans[1].length == 5);
    assert(__CopyFromSpans(spans, 2, output) == 10 && !memcmp(output, input + 5, 10));
    assert(streambuffer_stream_peek_spans(g_stream, 99, 1, spans) == 1);
    assert(spans[0].data == &g_stream->buffer[89] && spans[0].length == 1 && spans[0].data[0] == input[99]);

    // Nothing was taken.
    assert(atomic_load(&g_stream->producer_comitted_index) == producer);
    assert(atomic_load(&g_stream->consumer_index) == consumer);
    assert(atomic_load(&g_stream->consumer_comitted_index) == consumer);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 100);

    // Consuming gives the room back to writers and moves the oldest byte.
    atomic_store(&g_wakes, 0);
    assert(streambuffer_stream_consume(g_stream, 30) == 30);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 70);
    streambuffer_get_bytes_available_out(g_stream, &available);
    assert(available == CAPACITY - 70);
    assert(streambuffer_stream_peek_spans(g_stream, 0, 70, spans) == 1);
    assert(!memcmp(spans[0].data, input + 30, 70));

    // Removing more than is there removes what is there. Nobody sleeps, so
    // nobody is woken.
    assert(streambuffer_stream_consume(g_stream, 1000) == 70);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 0);
    streambuffer_get_bytes_available_out(g_stream, &available);
    assert(available == CAPACITY);
    assert(streambuffer_stream_consume(g_stream, 1) == 0);
    assert(streambuffer_stream_consume(g_stream, 0) == 0);
    assert(atomic_load(&g_wakes) == 0);
}

// A full ring gets room back from a peek at an offset and a consume. The
// counters roll over while the ring is full.
static void
__CheckConsumeGivesRoom(void)
{
    static unsigned char input[CAPACITY];
    static unsigned char output[CAPACITY];
    streambuffer_span_t  spans[2];
    unsigned int         limit = (UINT_MAX / CAPACITY) * CAPACITY;

    __FillPattern(input, sizeof(input), 11);
    __ResetWith(limit - 7, 0);
    assert(streambuffer_stream_out(g_stream, input, CAPACITY, &g_options) == CAPACITY);
    assert(streambuffer_stream_out(g_stream, input, 1, &g_options) == 0);
    assert(streambuffer_stream_peek_spans(g_stream, 10, 20, spans) == 1);
    assert(spans[0].data == &g_stream->buffer[3] && !memcmp(spans[0].data, input + 10, 20));
    assert(streambuffer_stream_consume(g_stream, 30) == 30);
    assert(streambuffer_stream_out(g_stream, input, 31, &g_options) == 0);
    assert(streambuffer_stream_out(g_stream, input, 30, &g_options) == 30);
    assert(streambuffer_stream_in(g_stream, output, CAPACITY, &g_options) == CAPACITY);
    assert(!memcmp(output, input + 30, CAPACITY - 30));
    assert(!memcmp(output + CAPACITY - 30, input, 30));
}

// Writes through reserved room whose first byte is 50 bytes before the end of
// the ring. The second half of the bytes is written first, then the first
// half, and one commit makes them readable in order.
static void
__CheckReserveAndCommit(unsigned int start)
{
    static unsigned char input[CAPACITY];
    unsigned char        output[200];
    streambuffer_span_t  spans[2];
    size_t               available;
    unsigned int         producer;

    __FillPattern(input, sizeof(input), 5);
    __ResetWith(start, 0);

    // A length of zero, and ranges past the free room, give no spans.
    assert(streambuffer_stream_reserve_spans(g_stream, 0, 0, spans) == 0);
    assert(streambuffer_stream_reserve_spans(g_stream, CAPACITY + 1, 0, spans) == 0);
    assert(streambuffer_stream_reserve_spans(g_stream, 0, CAPACITY + 1, spans) == 0);
    assert(streambuffer_stream_reserve_spans(g_stream, CAPACITY, 1, spans) == 0);
    assert(streambuffer_stream_reserve_spans(g_stream, SIZE_MAX, 1, spans) == 0);
    assert(streambuffer_stream_reserve_spans(g_stream, 1, SIZE_MAX, spans) == 0);

    // Bytes 100 to 199 start 50 bytes after the end of the ring.
    producer = atomic_load(&g_stream->producer_index);
    assert(streambuffer_stream_reserve_spans(g_stream, 100, 100, spans) == 1);
    assert(spans[0].data == &g_stream->buffer[50] && spans[0].length == 100);
    __CopyToSpans(spans, 1, input + 100);

    // Bytes 0 to 99 wrap around the end of the ring.
    assert(streambuffer_stream_reserve_spans(g_stream, 0, 100, spans) == 2);
    assert(spans[0].data == &g_stream->buffer[CAPACITY - 50] && spans[0].length == 50);
    assert(spans[1].data == &g_stream->buffer[0] && spans[1].length == 50);
    __CopyToSpans(spans, 2, input);

    // Nothing is readable and no index moved before the commit.
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 0);
    assert(atomic_load(&g_stream->producer_index) == producer);
    assert(atomic_load(&g_stream->producer_comitted_index) == producer);

    atomic_store(&g_wakes, 0);
    assert(streambuffer_stream_commit(g_stream, 200) == 200);
    assert(atomic_load(&g_wakes) == 0);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 200);
    assert(streambuffer_stream_in(g_stream, output, 200, &g_options) == 200);
    assert(!memcmp(output, input, 200));

    // The whole ring is free again: all of it can be reserved, one byte more
    // cannot.
    assert(streambuffer_stream_reserve_spans(g_stream, 0, CAPACITY, spans) == 2);
    assert(spans[0].data == &g_stream->buffer[150] && spans[0].length == CAPACITY - 150);
    assert(streambuffer_stream_reserve_spans(g_stream, CAPACITY - 1, 1, spans) == 1);
    assert(spans[0].data == &g_stream->buffer[149]);
    assert(streambuffer_stream_reserve_spans(g_stream, CAPACITY - 1, 2, spans) == 0);

    // With 30 bytes of free room, a commit of 50 makes 30 readable.
    assert(streambuffer_stream_out(g_stream, input, CAPACITY - 30, &g_options) == CAPACITY - 30);
    assert(streambuffer_stream_reserve_spans(g_stream, 20, 10, spans) != 0);
    assert(streambuffer_stream_reserve_spans(g_stream, 20, 11, spans) == 0);
    assert(streambuffer_stream_reserve_spans(g_stream, 0, 31, spans) == 0);
    assert(streambuffer_stream_commit(g_stream, 50) == 30);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == CAPACITY);
    streambuffer_get_bytes_available_out(g_stream, &available);
    assert(available == 0);
    assert(streambuffer_stream_commit(g_stream, 1) == 0);
    assert(streambuffer_stream_commit(g_stream, 0) == 0);
    assert(atomic_load(&g_wakes) == 0);
}

// A disabled ring has no capacity. Nothing divides by it.
static void
__CheckDisabledSpans(void)
{
    streambuffer_t      disabled;
    streambuffer_span_t spans[2];

    streambuffer_construct(&disabled, 0, 0);
    assert(disabled.capacity == 0);
    assert(streambuffer_stream_peek_spans(&disabled, 0, 0, spans) == 0);
    assert(streambuffer_stream_peek_spans(&disabled, 0, 1, spans) == 0);
    assert(streambuffer_stream_consume(&disabled, 1) == 0);
    assert(streambuffer_stream_reserve_spans(&disabled, 0, 1, spans) == 0);
    assert(streambuffer_stream_commit(&disabled, 1) == 0);
}

// Checks that the last wake went to word, woke every sleeper, cleared the
// sleeper bit and moved the number on.
static void
__CheckWoken(atomic_int* word, unsigned int wakes, int expected)
{
    assert(atomic_load(&g_wakes) == wakes);
    assert(g_lastWakeWord == word && g_lastWakeCount == INT_MAX);
    assert(atomic_load(word) == expected);
}

// Every commit wakes the sleepers of the other side when the sleeper bit of
// their word is set, and only then.
static void
__CheckWakes(void)
{
    unsigned char             data[64];
    streambuffer_span_t       spans[2];
    streambuffer_packet_ctx_t packet;

    __FillPattern(data, sizeof(data), 1);
    __ResetWith(0, 0);
    atomic_store(&g_wakes, 0);
    assert(streambuffer_stream_out(g_stream, data, 10, &g_options) == 10);
    assert(atomic_load(&g_wakes) == 0);

    // consume wakes writers only.
    atomic_store(&g_stream->producer_wait_word, 0x40 | 1);
    atomic_store(&g_stream->consumer_wait_word, 0x20);
    assert(streambuffer_stream_consume(g_stream, 4) == 4);
    __CheckWoken(&g_stream->producer_wait_word, 1, 0x42);
    assert(atomic_load(&g_stream->consumer_wait_word) == 0x20);
    assert(streambuffer_stream_consume(g_stream, 1) == 1);
    assert(atomic_load(&g_wakes) == 1 && atomic_load(&g_stream->producer_wait_word) == 0x42);

    // commit wakes readers only.
    atomic_store(&g_stream->consumer_wait_word, 0x21);
    assert(streambuffer_stream_reserve_spans(g_stream, 0, 5, spans) == 1);
    assert(streambuffer_stream_commit(g_stream, 5) == 5);
    __CheckWoken(&g_stream->consumer_wait_word, 2, 0x22);
    assert(atomic_load(&g_stream->producer_wait_word) == 0x42);
    assert(streambuffer_stream_commit(g_stream, 1) == 1);
    assert(atomic_load(&g_wakes) == 2);

    // The number rolls over from the largest positive word and from a
    // negative word without a signed overflow.
    atomic_store(&g_stream->consumer_wait_word, INT_MAX);
    assert(streambuffer_stream_commit(g_stream, 1) == 1);
    __CheckWoken(&g_stream->consumer_wait_word, 3, INT_MIN);
    atomic_store(&g_stream->consumer_wait_word, -1);
    assert(streambuffer_stream_commit(g_stream, 1) == 1);
    __CheckWoken(&g_stream->consumer_wait_word, 4, 0);
    atomic_store(&g_stream->producer_wait_word, INT_MIN | 1);
    assert(streambuffer_stream_consume(g_stream, 1) == 1);
    __CheckWoken(&g_stream->producer_wait_word, 5, INT_MIN + 2);

    // The copying calls wake the other side the same way.
    atomic_store(&g_stream->consumer_wait_word, 1);
    assert(streambuffer_stream_out(g_stream, data, 1, &g_options) == 1);
    __CheckWoken(&g_stream->consumer_wait_word, 6, 2);
    atomic_store(&g_stream->producer_wait_word, 1);
    assert(streambuffer_stream_in(g_stream, data, 1, &g_options) == 1);
    __CheckWoken(&g_stream->producer_wait_word, 7, 2);
    atomic_store(&g_stream->consumer_wait_word, 3);
    assert(streambuffer_write_packet_start(g_stream, 4, &g_options, &packet) == 4);
    streambuffer_write_packet_data(data, 4, &packet);
    streambuffer_write_packet_end(&packet);
    __CheckWoken(&g_stream->consumer_wait_word, 8, 4);
    __ResetWith(0, 0);
    atomic_store(&g_stream->producer_wait_word, 3);
    assert(streambuffer_write_packet_start(g_stream, 4, &g_options, &packet) == 4);
    streambuffer_write_packet_data(data, 4, &packet);
    streambuffer_write_packet_end(&packet);
    assert(streambuffer_read_packet_start(g_stream, &g_options, &packet) == 4);
    streambuffer_read_packet_end(&packet);
    __CheckWoken(&g_stream->producer_wait_word, 9, 4);
}

// An ended stream never waits: the wait mode fails every wait, and every call
// here is a blocking one.
static void
__CheckEndedStream(void)
{
    unsigned char             input[64];
    unsigned char             output[128];
    streambuffer_packet_ctx_t packet;
    unsigned int              limit = (UINT_MAX / CAPACITY) * CAPACITY;
    static unsigned char      fill[CAPACITY];

    __FillPattern(input, sizeof(input), 7);

    // Bytes committed before the end are read, also when a reader asks for
    // more than is left. Then the reader gets 0. A writer gets 0 at once,
    // even when there is room.
    __ResetWith(limit - 5, 0);
    assert(streambuffer_stream_out(g_stream, input, 10, &g_options) == 10);
    streambuffer_end(g_stream);
    assert(streambuffer_has_option(g_stream, STREAMBUFFER_ENDED));
    assert(streambuffer_stream_out(g_stream, input, 1, &g_block) == 0);
    assert(streambuffer_stream_out(g_stream, input, 1, &g_blockPartial) == 0);
    assert(streambuffer_write_packet_start(g_stream, 1, &g_block, &packet) == 0);
    assert(streambuffer_stream_in(g_stream, output, 4, &g_block) == 4);
    assert(!memcmp(output, input, 4));
    assert(streambuffer_stream_in(g_stream, output, 100, &g_blockPeek) == 6);
    assert(!memcmp(output, input + 4, 6));
    memset(output, 0, sizeof(output));
    assert(streambuffer_stream_in(g_stream, output, 100, &g_block) == 6);
    assert(!memcmp(output, input + 4, 6));
    assert(streambuffer_stream_in(g_stream, output, 1, &g_block) == 0);
    assert(streambuffer_stream_in(g_stream, output, 1, &g_blockPartial) == 0);
    assert(streambuffer_read_packet_start(g_stream, &g_block, &packet) == 0);

    // A writer on a full ended stream returns 0 without waiting.
    __ResetWith(0, 0);
    assert(streambuffer_stream_out(g_stream, fill, CAPACITY, &g_options) == CAPACITY);
    streambuffer_end(g_stream);
    assert(streambuffer_stream_out(g_stream, input, 1, &g_block) == 0);
    assert(streambuffer_write_packet_start(g_stream, 1, &g_block, &packet) == 0);

    // Packets committed before the end are read whole, then the reader gets 0.
    __ResetWith(limit - 3, 0);
    assert(streambuffer_write_packet_start(g_stream, 20, &g_options, &packet) == 20);
    streambuffer_write_packet_data(input, 20, &packet);
    streambuffer_write_packet_end(&packet);
    assert(streambuffer_write_packet_start(g_stream, 30, &g_options, &packet) == 30);
    streambuffer_write_packet_data(input + 20, 30, &packet);
    streambuffer_write_packet_end(&packet);
    streambuffer_end(g_stream);
    assert(streambuffer_write_packet_start(g_stream, 1, &g_block, &packet) == 0);
    assert(streambuffer_read_packet_start(g_stream, &g_block, &packet) == 20);
    streambuffer_read_packet_data(output, 20, &packet);
    streambuffer_read_packet_end(&packet);
    assert(streambuffer_read_packet_start(g_stream, &g_block, &packet) == 30);
    streambuffer_read_packet_data(output + 20, 30, &packet);
    streambuffer_read_packet_end(&packet);
    assert(!memcmp(output, input, 50));
    assert(streambuffer_read_packet_start(g_stream, &g_block, &packet) == 0);
    assert(streambuffer_stream_in(g_stream, output, 1, &g_block) == 0);

    // Ending wakes the sleepers of both sides, and nobody when nobody sleeps.
    __ResetWith(0, 0);
    atomic_store(&g_wakes, 0);
    atomic_store(&g_stream->consumer_wait_word, 1);
    atomic_store(&g_stream->producer_wait_word, 0x10 | 1);
    streambuffer_end(g_stream);
    assert(atomic_load(&g_wakes) == 2);
    assert(atomic_load(&g_stream->consumer_wait_word) == 2);
    assert(atomic_load(&g_stream->producer_wait_word) == 0x12);
    __ResetWith(0, 0);
    atomic_store(&g_wakes, 0);
    streambuffer_end(g_stream);
    assert(atomic_load(&g_wakes) == 0);
}

static streambuffer_rw_options_t g_nonBlockPartial = {.flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL};

// Non-blocking partial writes into a ring that is nearly full. The first
// unread byte is 20 bytes before index start, so the bytes cross the end of
// the ring, and with the start at the counter limit they cross rollover too.
// Unread bytes are never dropped.
static void
__CheckPartialWrites(unsigned int start)
{
    static unsigned char      input[CAPACITY];
    static unsigned char      extra[64];
    static unsigned char      expected[CAPACITY];
    static unsigned char      output[CAPACITY];
    OSTimestamp_t             deadline = {.Seconds = 1, .Nanoseconds = 0};
    streambuffer_rw_options_t timed = {.flags = STREAMBUFFER_ALLOW_PARTIAL, .deadline = &deadline};
    size_t                    available;

    __FillPattern(input, sizeof(input), 13);
    __FillPattern(extra, sizeof(extra), 101);

    // 10 bytes of room: a write of 30 writes 10, a full ring takes nothing.
    __ResetWith(start - 20, 0);
    assert(streambuffer_stream_out(g_stream, input, CAPACITY - 10, &g_options) == CAPACITY - 10);
    assert(streambuffer_stream_out(g_stream, extra, 30, &g_nonBlockPartial) == 10);
    assert(streambuffer_stream_out(g_stream, extra, 30, &g_nonBlockPartial) == 0);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == CAPACITY);
    assert(streambuffer_stream_in(g_stream, output, CAPACITY, &g_options) == CAPACITY);
    assert(!memcmp(output, input, CAPACITY - 10));
    assert(!memcmp(output + CAPACITY - 10, extra, 10));

    // Several partial writes in a row into 25 bytes of room.
    __ResetWith(start - 20, 0);
    assert(streambuffer_stream_out(g_stream, input, CAPACITY - 25, &g_options) == CAPACITY - 25);
    assert(streambuffer_stream_out(g_stream, extra, 10, &g_nonBlockPartial) == 10);
    assert(streambuffer_stream_out(g_stream, extra + 10, 10, &g_nonBlockPartial) == 10);
    assert(streambuffer_stream_out(g_stream, extra + 20, 10, &g_nonBlockPartial) == 5);
    assert(streambuffer_stream_out(g_stream, extra + 25, 10, &g_nonBlockPartial) == 0);
    memcpy(expected, input, CAPACITY - 25);
    memcpy(expected + CAPACITY - 25, extra, 25);
    assert(streambuffer_stream_in(g_stream, output, CAPACITY, &g_options) == CAPACITY);
    assert(!memcmp(output, expected, CAPACITY));

    // A blocking partial write whose deadline passes returns the bytes it
    // wrote before it waited.
    __ResetWith(start - 20, 0);
    assert(streambuffer_stream_out(g_stream, input, CAPACITY - 3, &g_options) == CAPACITY - 3);
    g_waitMode = WAIT_MODE_TIMEOUT;
    g_waits = 0;
    assert(streambuffer_stream_out(g_stream, extra, 8, &timed) == 3 && g_waits == 1);
    g_waitMode = WAIT_MODE_FORBIDDEN;
    assert(streambuffer_stream_in(g_stream, output, CAPACITY, &g_options) == CAPACITY);
    assert(!memcmp(output, input, CAPACITY - 3) && !memcmp(output + CAPACITY - 3, extra, 3));

    // A partial write to a stream with overwrite still drops the oldest bytes
    // and writes all of its own. The truncation drops as many bytes as the
    // write has, 30, not only the 20 that are missing.
    __ResetWith(start - 20, STREAMBUFFER_OVERWRITE_ENABLED);
    assert(streambuffer_stream_out(g_stream, input, CAPACITY - 10, &g_options) == CAPACITY - 10);
    assert(streambuffer_stream_out(g_stream, extra, 30, &g_nonBlockPartial) == 30);
    assert(streambuffer_stream_in(g_stream, output, CAPACITY - 10, &g_options) == CAPACITY - 10);
    assert(!memcmp(output, input + 30, CAPACITY - 40));
    assert(!memcmp(output + CAPACITY - 40, extra, 30));
}

// A null options pointer means a blocking call without flags. Each call is
// made where it must read its options: it waits once, the wait reports that
// the deadline passed, and the call returns 0. A call that could move a part of
// its bytes moves nothing, because null allows no partial read or write. A null
// call that does not need to wait moves its bytes and takes them out of the
// stream, because null is no peek.
static void
__CheckNullOptions(void)
{
    static unsigned char      fill[CAPACITY];
    static unsigned char      output[CAPACITY];
    unsigned char             data[16];
    streambuffer_packet_ctx_t packet;
    size_t                    available;

    __FillPattern(data, sizeof(data), 23);
    g_waitMode = WAIT_MODE_TIMEOUT;
    g_waits = 0;

    __ResetWith(0, 0);
    assert(streambuffer_stream_in(g_stream, data, sizeof(data), NULL) == 0 && g_waits == 1);
    assert(streambuffer_read_packet_start(g_stream, NULL, &packet) == 0 && g_waits == 2);

    assert(streambuffer_stream_out(g_stream, fill, CAPACITY, &g_options) == CAPACITY);
    assert(streambuffer_stream_out(g_stream, data, sizeof(data), NULL) == 0 && g_waits == 3);
    assert(streambuffer_write_packet_start(g_stream, sizeof(data), NULL, &packet) == 0 && g_waits == 4);

    // 6 readable bytes: a null read of 16 takes none of them.
    __ResetWith(0, 0);
    assert(streambuffer_stream_out(g_stream, data, 6, &g_options) == 6);
    assert(streambuffer_stream_in(g_stream, output, sizeof(data), NULL) == 0 && g_waits == 5);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 6);
    assert(streambuffer_stream_in(g_stream, output, 6, &g_options) == 6 && !memcmp(output, data, 6));

    // 6 bytes of room: a null write of 16 writes none of its bytes.
    __FillPattern(fill, sizeof(fill), 31);
    __ResetWith(0, 0);
    assert(streambuffer_stream_out(g_stream, fill, CAPACITY - 6, &g_options) == CAPACITY - 6);
    assert(streambuffer_stream_out(g_stream, data, sizeof(data), NULL) == 0 && g_waits == 6);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == CAPACITY - 6);
    assert(streambuffer_stream_in(g_stream, output, CAPACITY - 6, &g_options) == CAPACITY - 6);
    assert(!memcmp(output, fill, CAPACITY - 6));

    g_waitMode = WAIT_MODE_FORBIDDEN;
    __ResetWith(0, 0);
    assert(streambuffer_stream_out(g_stream, data, sizeof(data), NULL) == sizeof(data));
    assert(streambuffer_stream_in(g_stream, output, sizeof(data), NULL) == sizeof(data));
    assert(!memcmp(output, data, sizeof(data)));
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 0);

    // A null packet read takes the packet out of the stream.
    assert(streambuffer_write_packet_start(g_stream, sizeof(data), NULL, &packet) == sizeof(data));
    streambuffer_write_packet_data(data, sizeof(data), &packet);
    streambuffer_write_packet_end(&packet);
    assert(streambuffer_read_packet_start(g_stream, NULL, &packet) == sizeof(data));
    streambuffer_read_packet_data(output, sizeof(data), &packet);
    streambuffer_read_packet_end(&packet);
    assert(!memcmp(output, data, sizeof(data)));
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 0);
}

// Resets the ring to index start and puts a packet header with any length in it,
// followed by payload bytes. A process that shares the ring can do the same.
static void
__WriteRawPacket(unsigned int start, size_t header, size_t payload)
{
    static unsigned char fill[CAPACITY];

    __ResetWith(start, 0);
    assert(streambuffer_stream_out(g_stream, &header, sizeof(header), &g_options) == sizeof(header));
    if (payload != 0) {
        assert(streambuffer_stream_out(g_stream, fill, payload, &g_options) == payload);
    }
}

// A header with this length is refused by every kind of reader. The wait mode
// fails every wait, so a blocking reader must return at once. Nothing is taken.
static void
__CheckRefusedLength(unsigned int start, size_t header, size_t payload)
{
    OSTimestamp_t             deadline = {.Seconds = 1, .Nanoseconds = 0};
    streambuffer_rw_options_t timed = {.flags = 0, .deadline = &deadline};
    streambuffer_rw_options_t* options[] = { &g_options, &g_peek, &g_block, &g_blockPeek, &timed, NULL };
    streambuffer_packet_ctx_t packet;
    size_t                    index;

    __WriteRawPacket(start, header, payload);
    for (index = 0; index < sizeof(options) / sizeof(options[0]); index++) {
        assert(streambuffer_read_packet_start(g_stream, options[index], &packet) == 0);
        assert(atomic_load(&g_stream->consumer_index) == start);
        assert(atomic_load(&g_stream->consumer_comitted_index) == start);
    }
}

// Packet lengths that the write side never stores, with a few bytes after the
// header and with a full ring. start is the index of the header.
static void
__CheckPacketLengths(unsigned int start)
{
    const size_t              refused[] = { 0, SIZE_MAX, SIZE_MAX - 3, SIZE_MAX - sizeof(size_t) + 1,
                                            CAPACITY, CAPACITY - sizeof(size_t) + 1 };
    static unsigned char      input[CAPACITY];
    static unsigned char      output[CAPACITY];
    const size_t              largest = CAPACITY - sizeof(size_t);
    OSTimestamp_t             deadline = {.Seconds = 1, .Nanoseconds = 0};
    streambuffer_rw_options_t timed = {.flags = 0, .deadline = &deadline};
    streambuffer_packet_ctx_t packet;
    size_t                    index;

    for (index = 0; index < sizeof(refused) / sizeof(refused[0]); index++) {
        __CheckRefusedLength(start, refused[index], 0);
        __CheckRefusedLength(start, refused[index], 4);
        __CheckRefusedLength(start, refused[index], largest);
    }

    // The largest packet that the write side can make is read.
    __FillPattern(input, sizeof(input), 41);
    for (index = 0; index < 2; index++) {
        __ResetWith(start, 0);
        assert(streambuffer_write_packet_start(g_stream, largest + 1, &g_options, &packet) == 0);
        assert(streambuffer_write_packet_start(g_stream, largest, &g_options, &packet) == largest);
        streambuffer_write_packet_data(input, largest, &packet);
        streambuffer_write_packet_end(&packet);
        assert(streambuffer_read_packet_start(g_stream, index == 0 ? &g_options : &timed, &packet) == largest);
        streambuffer_read_packet_data(output, largest, &packet);
        streambuffer_read_packet_end(&packet);
        assert(!memcmp(output, input, largest));
    }

    // A good length whose bytes are not all there, and a part of a header, are
    // waited for until the deadline.
    g_waitMode = WAIT_MODE_TIMEOUT;
    g_waits = 0;
    __WriteRawPacket(start, largest, 4);
    assert(streambuffer_read_packet_start(g_stream, &timed, &packet) == 0 && g_waits == 1);
    __ResetWith(start, 0);
    assert(streambuffer_stream_out(g_stream, input, sizeof(size_t) - 1, &g_options) == sizeof(size_t) - 1);
    memset(g_stream->buffer, 0, CAPACITY);
    assert(streambuffer_read_packet_start(g_stream, &timed, &packet) == 0 && g_waits == 2);
    g_waitMode = WAIT_MODE_FORBIDDEN;
}

// The ring of the check below, and the page that holds the packet header.
static streambuffer_t* g_reusedStream;
static unsigned char*  g_reusedPage;
static size_t          g_reusedPageSize;
static unsigned int    g_reusedFaults;

// Runs when the reader touches the header, after it read the indices. Another
// reader takes the packet, and a writer fills the ring with 0xFF bytes. The
// interrupted reader then reads those bytes as its header.
static void
__OnHeaderRead(int signal)
{
    size_t                    length = g_reusedStream->capacity - sizeof(size_t);
    unsigned char             byte = 0xFF;
    streambuffer_packet_ctx_t packet;
    size_t                    index;
    (void)signal;

    // A second fault is a real one. Without this it would repeat forever.
    if (g_reusedFaults++ != 0 || mprotect(g_reusedPage, g_reusedPageSize, PROT_READ | PROT_WRITE) != 0) {
        abort();
    }
    assert(streambuffer_read_packet_start(g_reusedStream, &g_options, &packet) == 4);
    streambuffer_read_packet_end(&packet);
    assert(streambuffer_write_packet_start(g_reusedStream, length, &g_options, &packet) == length);
    for (index = 0; index < length; index++) {
        streambuffer_write_packet_data(&byte, 1, &packet);
    }
    streambuffer_write_packet_end(&packet);
}

// A header that was taken and written over while a reader looked at it is not a
// refused packet. The reader must look again and get the next packet. The page
// of the header cannot be read at first, so the other side runs at exactly that
// moment.
static void
__CheckReusedHeader(void)
{
    unsigned char             data[4] = {1, 2, 3, 4};
    streambuffer_packet_ctx_t packet;
    unsigned int              start;
    size_t                    capacity;

    g_reusedPageSize = (size_t)sysconf(_SC_PAGESIZE);
    capacity = g_reusedPageSize * 4 - sizeof(streambuffer_t);
    g_reusedStream = aligned_alloc(g_reusedPageSize, g_reusedPageSize * 4);
    assert(g_reusedStream != NULL);
    g_reusedPage = (unsigned char*)g_reusedStream + g_reusedPageSize;
    g_reusedFaults = 0;

    // The packet starts at the first byte of the second page. The indices are
    // in the first page.
    streambuffer_construct(g_reusedStream, capacity, STREAMBUFFER_MULTIPLE_READERS | STREAMBUFFER_MULTIPLE_WRITERS);
    start = (unsigned int)(g_reusedPage - g_reusedStream->buffer);
    atomic_store(&g_reusedStream->producer_index, start);
    atomic_store(&g_reusedStream->producer_comitted_index, start);
    atomic_store(&g_reusedStream->consumer_index, start);
    atomic_store(&g_reusedStream->consumer_comitted_index, start);
    assert(streambuffer_write_packet_start(g_reusedStream, sizeof(data), &g_options, &packet) == sizeof(data));
    streambuffer_write_packet_data(data, sizeof(data), &packet);
    streambuffer_write_packet_end(&packet);

    assert(signal(SIGSEGV, __OnHeaderRead) != SIG_ERR);
    assert(mprotect(g_reusedPage, g_reusedPageSize, PROT_NONE) == 0);
    assert(streambuffer_read_packet_start(g_reusedStream, &g_block, &packet) == capacity - sizeof(size_t));
    assert(signal(SIGSEGV, SIG_DFL) != SIG_ERR);
    assert(g_reusedFaults == 1);
    streambuffer_read_packet_end(&packet);
    free(g_reusedStream);
}

// Hooks that run inside a wait, after the sleeper announced itself and looked
// at the stream again. Each is something the other side does at that moment.
static unsigned char g_hookData[4] = {0xA1, 0xB2, 0xC3, 0xD4};

static void
__HookEnd(void)
{
    streambuffer_end(g_stream);
}

static void
__HookWriteBytes(void)
{
    assert(streambuffer_stream_out(g_stream, g_hookData, sizeof(g_hookData), &g_options) == sizeof(g_hookData));
}

// A wake, then another reader announces itself on the same word.
static void
__HookWriteBytesThenAnnounce(void)
{
    __HookWriteBytes();
    atomic_fetch_or(&g_stream->consumer_wait_word, 1);
}

static void
__HookReadBytes(void)
{
    unsigned char data[sizeof(g_hookData)];

    assert(streambuffer_stream_in(g_stream, data, sizeof(data), &g_options) == sizeof(data));
}

static void
__HookReadBytesThenAnnounce(void)
{
    __HookReadBytes();
    atomic_fetch_or(&g_stream->producer_wait_word, 1);
}

static void
__HookWritePacket(void)
{
    streambuffer_packet_ctx_t packet;

    assert(streambuffer_write_packet_start(g_stream, sizeof(g_hookData), &g_options, &packet) == sizeof(g_hookData));
    streambuffer_write_packet_data(g_hookData, sizeof(g_hookData), &packet);
    streambuffer_write_packet_end(&packet);
}

static void
__HookWritePacketThenAnnounce(void)
{
    __HookWritePacket();
    atomic_fetch_or(&g_stream->consumer_wait_word, 1);
}

static void
__HookReadPacket(void)
{
    streambuffer_packet_ctx_t packet;

    assert(streambuffer_read_packet_start(g_stream, &g_options, &packet) == sizeof(g_hookData));
    streambuffer_read_packet_end(&packet);
}

static void
__HookReadPacketThenAnnounce(void)
{
    __HookReadPacket();
    atomic_fetch_or(&g_stream->producer_wait_word, 1);
}

// The wait sites of the stream.
enum wait_site {
    WAIT_SITE_STREAM_IN,
    WAIT_SITE_READ_PACKET_START,
    WAIT_SITE_STREAM_OUT,
    // A writer with STREAMBUFFER_ALLOW_PARTIAL that writes 2 bytes, then waits
    // for room for the last 2.
    WAIT_SITE_STREAM_OUT_PARTIAL,
    WAIT_SITE_WRITE_PACKET_START,
    // A writer that never waits in the packet start call, but in
    // streambuffer_wait_packet_room between its tries, as the kernel does.
    WAIT_SITE_PACKET_ROOM
};

// Starts a packet the way the kernel does for an IPC send. Returns the payload
// length, or 0 when the ring never takes the packet.
static size_t
__StartPacketWithRoomWait(streambuffer_t* stream, size_t length, streambuffer_packet_ctx_t* packet)
{
    size_t  result;
    oserr_t status;

    for (;;) {
        result = streambuffer_write_packet_start(stream, length, &g_options, packet);
        if (result != 0) {
            return result;
        }
        status = streambuffer_wait_packet_room(stream, length, &g_block);
        if (status != OS_EOK && status != OS_EINTERRUPTED) {
            assert(status == OS_EINVALPARAMS);
            return 0;
        }
    }
}

// A blocking partial write of 4 bytes into a ring with 2 bytes of room. It
// writes 2 bytes and waits, and hook runs in that wait. When it returns, the
// ring must hold the bytes that were there and the bytes it wrote, in order,
// minus the 4 bytes that a reading hook took.
static size_t
__RunPartialWriter(void (*hook)(void))
{
    static unsigned char fill[CAPACITY];
    static unsigned char expected[CAPACITY + sizeof(g_hookData)];
    static unsigned char output[CAPACITY];
    size_t               result;
    size_t               taken;
    size_t               available;

    __FillPattern(fill, sizeof(fill), 9);
    assert(streambuffer_stream_out(g_stream, fill, CAPACITY - 2, &g_options) == CAPACITY - 2);
    g_waitMode = WAIT_MODE_HOOK;
    result = streambuffer_stream_out(g_stream, g_hookData, sizeof(g_hookData), &g_blockPartial);
    g_waitMode = WAIT_MODE_FORBIDDEN;
    assert(g_lastWaitWord == &g_stream->producer_wait_word);

    taken = hook == __HookEnd ? 0 : sizeof(g_hookData);
    memcpy(expected, fill, CAPACITY - 2);
    memcpy(expected + CAPACITY - 2, g_hookData, result);
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == CAPACITY - 2 - taken + result);
    assert(streambuffer_stream_in(g_stream, output, available, &g_blockPeek) == available);
    assert(!memcmp(output, expected + taken, available));
    return result;
}

// Runs one blocking call at site on a stream that makes it wait once, with
// hook run inside that wait. Returns what the call returned.
static size_t
__RunWaitSite(enum wait_site site, void (*hook)(void))
{
    static unsigned char      fill[CAPACITY];
    unsigned char             output[sizeof(g_hookData)];
    streambuffer_packet_ctx_t packet;
    unsigned int              limit = (UINT_MAX / CAPACITY) * CAPACITY;
    size_t                    result = 0;
    unsigned int              index;

    __ResetWith(limit - 2, 0);
    memset(output, 0, sizeof(output));
    g_waits = 0;
    g_lastWaitWord = NULL;
    g_waitHook = hook;
    if (site == WAIT_SITE_STREAM_IN || site == WAIT_SITE_READ_PACKET_START) {
        g_waitMode = WAIT_MODE_HOOK;
        if (site == WAIT_SITE_STREAM_IN) {
            result = streambuffer_stream_in(g_stream, output, sizeof(output), &g_block);
        } else if ((result = streambuffer_read_packet_start(g_stream, &g_block, &packet)) != 0) {
            streambuffer_read_packet_data(output, sizeof(output), &packet);
            streambuffer_read_packet_end(&packet);
        }
        g_waitMode = WAIT_MODE_FORBIDDEN;
        assert(g_lastWaitWord == &g_stream->consumer_wait_word);
        assert(result == 0 || !memcmp(output, g_hookData, sizeof(output)));
    } else if (site == WAIT_SITE_STREAM_OUT) {
        assert(streambuffer_stream_out(g_stream, fill, CAPACITY, &g_options) == CAPACITY);
        g_waitMode = WAIT_MODE_HOOK;
        result = streambuffer_stream_out(g_stream, g_hookData, sizeof(g_hookData), &g_block);
        g_waitMode = WAIT_MODE_FORBIDDEN;
        assert(g_lastWaitWord == &g_stream->producer_wait_word);
    } else if (site == WAIT_SITE_STREAM_OUT_PARTIAL) {
        result = __RunPartialWriter(hook);
    } else {
        // Packets of 4 bytes take 12 bytes of the ring and fill it exactly.
        for (index = 0; index < CAPACITY / (sizeof(g_hookData) + sizeof(size_t)); index++) {
            assert(streambuffer_write_packet_start(g_stream, sizeof(g_hookData), &g_options, &packet) == sizeof(g_hookData));
            streambuffer_write_packet_data(g_hookData, sizeof(g_hookData), &packet);
            streambuffer_write_packet_end(&packet);
        }
        g_waitMode = WAIT_MODE_HOOK;
        if (site == WAIT_SITE_PACKET_ROOM) {
            result = __StartPacketWithRoomWait(g_stream, sizeof(g_hookData), &packet);
        } else {
            result = streambuffer_write_packet_start(g_stream, sizeof(g_hookData), &g_block, &packet);
        }
        if (result != 0) {
            streambuffer_write_packet_data(g_hookData, sizeof(g_hookData), &packet);
            streambuffer_write_packet_end(&packet);
        }
        g_waitMode = WAIT_MODE_FORBIDDEN;
        assert(g_lastWaitWord == &g_stream->producer_wait_word);
    }
    assert(g_waits == 1 && g_waitHook == NULL);
    return result;
}

// The other side acts after a sleeper announced itself and looked at the
// stream, and before the kernel compares the wait word. The kernel must then
// see a changed word, so the sleeper does not sleep after its wake.
static void
__CheckWakeBeforeSleep(void)
{
    assert(__RunWaitSite(WAIT_SITE_STREAM_IN, __HookEnd) == 0);
    assert(__RunWaitSite(WAIT_SITE_STREAM_IN, __HookWriteBytes) == sizeof(g_hookData));
    assert(__RunWaitSite(WAIT_SITE_STREAM_IN, __HookWriteBytesThenAnnounce) == sizeof(g_hookData));

    assert(__RunWaitSite(WAIT_SITE_READ_PACKET_START, __HookEnd) == 0);
    assert(__RunWaitSite(WAIT_SITE_READ_PACKET_START, __HookWritePacket) == sizeof(g_hookData));
    assert(__RunWaitSite(WAIT_SITE_READ_PACKET_START, __HookWritePacketThenAnnounce) == sizeof(g_hookData));

    assert(__RunWaitSite(WAIT_SITE_STREAM_OUT, __HookEnd) == 0);
    assert(__RunWaitSite(WAIT_SITE_STREAM_OUT, __HookReadBytes) == sizeof(g_hookData));
    assert(__RunWaitSite(WAIT_SITE_STREAM_OUT, __HookReadBytesThenAnnounce) == sizeof(g_hookData));

    // A partial writer that is ended while it waits returns the 2 bytes it
    // wrote. Room from a reader lets it write the rest.
    assert(__RunWaitSite(WAIT_SITE_STREAM_OUT_PARTIAL, __HookEnd) == 2);
    assert(__RunWaitSite(WAIT_SITE_STREAM_OUT_PARTIAL, __HookReadBytes) == sizeof(g_hookData));
    assert(__RunWaitSite(WAIT_SITE_STREAM_OUT_PARTIAL, __HookReadBytesThenAnnounce) == sizeof(g_hookData));

    assert(__RunWaitSite(WAIT_SITE_WRITE_PACKET_START, __HookEnd) == 0);
    assert(__RunWaitSite(WAIT_SITE_WRITE_PACKET_START, __HookReadPacket) == sizeof(g_hookData));
    assert(__RunWaitSite(WAIT_SITE_WRITE_PACKET_START, __HookReadPacketThenAnnounce) == sizeof(g_hookData));

    assert(__RunWaitSite(WAIT_SITE_PACKET_ROOM, __HookEnd) == 0);
    assert(__RunWaitSite(WAIT_SITE_PACKET_ROOM, __HookReadPacket) == sizeof(g_hookData));
    assert(__RunWaitSite(WAIT_SITE_PACKET_ROOM, __HookReadPacketThenAnnounce) == sizeof(g_hookData));
}

// Waits for room for a packet and checks the result. The call must wait
// expectedWaits times on the word of the writers, set only its sleeper bit, and
// change nothing else in the stream.
static void
__ExpectPacketRoom(size_t length, oserr_t expected, unsigned int expectedWaits)
{
    static unsigned char before[sizeof(streambuffer_t) + CAPACITY];
    static unsigned char after[sizeof(streambuffer_t) + CAPACITY];

    memcpy(before, g_stream, sizeof(before));
    g_waits = 0;
    g_lastWaitWord = NULL;
    assert(streambuffer_wait_packet_room(g_stream, length, &g_block) == expected);
    assert(g_waits == expectedWaits);
    assert(g_lastWaitWord == (expectedWaits != 0 ? &g_stream->producer_wait_word : NULL));

    ((streambuffer_t*)before)->producer_wait_word |= expectedWaits != 0 ? 1 : 0;
    memcpy(after, g_stream, sizeof(after));
    assert(memcmp(before, after, sizeof(before)) == 0);
}

// streambuffer_wait_packet_room waits once when there is no room, and never when
// there is room or when the ring refuses the packet for good. start is the index
// of the first packet, so the checks run with and without counter rollover.
static void
__CheckPacketRoom(unsigned int start)
{
    static unsigned char      fill[CAPACITY];
    streambuffer_packet_ctx_t packet;
    const size_t              largest = CAPACITY - sizeof(size_t);

    // A wait that is not expected fails the test.
    g_waitMode = WAIT_MODE_FORBIDDEN;
    __ResetWith(start, 0);
    __ExpectPacketRoom(1, OS_EOK, 0);
    __ExpectPacketRoom(largest, OS_EOK, 0);

    // These packets never fit, also not in an empty ring.
    __ExpectPacketRoom(0, OS_EINVALPARAMS, 0);
    __ExpectPacketRoom(largest + 1, OS_EINVALPARAMS, 0);
    __ExpectPacketRoom(SIZE_MAX, OS_EINVALPARAMS, 0);

    // One packet leaves room for exactly 10 more payload bytes. The room counts
    // the header of the next packet.
    assert(streambuffer_write_packet_start(g_stream, largest - sizeof(size_t) - 10, &g_options, &packet) != 0);
    streambuffer_write_packet_data(fill, largest - sizeof(size_t) - 10, &packet);
    streambuffer_write_packet_end(&packet);
    __ExpectPacketRoom(10, OS_EOK, 0);
    g_waitMode = WAIT_MODE_TIMEOUT;
    __ExpectPacketRoom(11, OS_ETIMEOUT, 1);
    __ExpectPacketRoom(largest, OS_ETIMEOUT, 1);

    // Null options wait without a deadline.
    g_waits = 0;
    assert(streambuffer_wait_packet_room(g_stream, 11, NULL) == OS_ETIMEOUT && g_waits == 1);

    // A stream that is ended or disabled takes no packet, full or not.
    g_waitMode = WAIT_MODE_FORBIDDEN;
    streambuffer_end(g_stream);
    __ExpectPacketRoom(10, OS_EINVALPARAMS, 0);
    __ExpectPacketRoom(11, OS_EINVALPARAMS, 0);
    __ResetWith(start, STREAMBUFFER_DISABLED);
    __ExpectPacketRoom(1, OS_EINVALPARAMS, 0);

    // A ring smaller than a packet header takes no packet at all.
    __ResetWith(0, 0);
    g_stream->capacity = sizeof(size_t) - 1;
    __ExpectPacketRoom(1, OS_EINVALPARAMS, 0);
    __ResetWith(0, 0);
}

// Thread checks. A small pipe with one reader and one writer, and sleeps on a
// host futex stand-in. A wake that is lost leaves a sleeper asleep until the
// stand-in fails the test.
#define PIPE_CAPACITY 4

static streambuffer_t* g_pipe;

static void
__SpinRandom(unsigned int limit)
{
    volatile unsigned int spin;
    unsigned int          count = (unsigned int)rand() % limit;

    for (spin = 0; spin < count; spin++) {
    }
}

// Reads every byte with a blocking call. The writer writes the next byte as
// soon as the pipe is empty, so the reader goes to sleep just as it comes.
static void*
__PingReader(void* argument)
{
    unsigned int  index;
    unsigned char byte;
    (void)argument;

    for (index = 0; index < PING_BYTES; index++) {
        assert(streambuffer_stream_in(g_pipe, &byte, 1, &g_block) == 1);
        assert(byte == (unsigned char)index);
    }
    return NULL;
}

static void*
__PingWriter(void* argument)
{
    unsigned int  index;
    unsigned char byte;
    size_t        available;
    (void)argument;

    for (index = 0; index < PING_BYTES; index++) {
        do {
            streambuffer_get_bytes_available_in(g_pipe, &available);
        } while (available != 0);
        byte = (unsigned char)index;
        assert(streambuffer_stream_out(g_pipe, &byte, 1, &g_options) == 1);
    }
    return NULL;
}

// Writes every byte with a blocking call. The reader takes a byte as soon as
// the pipe is full, so the writer goes to sleep just as room comes.
static void*
__PongWriter(void* argument)
{
    unsigned int  index;
    unsigned char byte;
    (void)argument;

    for (index = 0; index < PING_BYTES; index++) {
        byte = (unsigned char)index;
        assert(streambuffer_stream_out(g_pipe, &byte, 1, &g_block) == 1);
    }
    return NULL;
}

static void*
__PongReader(void* argument)
{
    unsigned int  index;
    unsigned char byte;
    size_t        available;
    (void)argument;

    for (index = 0; index < PING_BYTES; index++) {
        // The last bytes never fill the pipe.
        do {
            streambuffer_get_bytes_available_in(g_pipe, &available);
        } while (available != PIPE_CAPACITY && !(index + PIPE_CAPACITY >= PING_BYTES && available != 0));
        assert(streambuffer_stream_in(g_pipe, &byte, 1, &g_options) == 1);
        assert(byte == (unsigned char)index);
    }
    return NULL;
}

static void*
__EndReader(void* argument)
{
    unsigned char byte;

    *(size_t*)argument = streambuffer_stream_in(g_pipe, &byte, 1, &g_block);
    return NULL;
}

static void*
__EndWriter(void* argument)
{
    unsigned char byte = 0;

    *(size_t*)argument = streambuffer_stream_out(g_pipe, &byte, 1, &g_block);
    return NULL;
}

// Reads with blocking calls until the stream says that it is ended and empty,
// and returns the number of bytes read.
static void*
__DrainReader(void* argument)
{
    unsigned char byte;
    size_t        result;

    do {
        result = streambuffer_stream_in(g_pipe, &byte, 1, &g_block);
        *(size_t*)argument += result;
    } while (result != 0);
    return NULL;
}

static void
__CheckThreads(void)
{
    pthread_t     reader;
    pthread_t     writer;
    size_t        result;
    unsigned char fill[PIPE_CAPACITY] = {0};
    unsigned int  round;

    assert(streambuffer_create(PIPE_CAPACITY, 0, &g_pipe) == OS_EOK);
    g_waitMode = WAIT_MODE_HOST_FUTEX;
    srand(1);

    assert(pthread_create(&reader, NULL, __PingReader, NULL) == 0);
    assert(pthread_create(&writer, NULL, __PingWriter, NULL) == 0);
    assert(pthread_join(reader, NULL) == 0);
    assert(pthread_join(writer, NULL) == 0);

    streambuffer_construct(g_pipe, PIPE_CAPACITY, 0);
    assert(pthread_create(&writer, NULL, __PongWriter, NULL) == 0);
    assert(pthread_create(&reader, NULL, __PongReader, NULL) == 0);
    assert(pthread_join(writer, NULL) == 0);
    assert(pthread_join(reader, NULL) == 0);

    // The stream is ended at a random moment while a reader of an empty pipe,
    // or a writer of a full one, goes to sleep. It must return 0 every time.
    for (round = 0; round < END_ROUNDS; round++) {
        streambuffer_construct(g_pipe, PIPE_CAPACITY, 0);
        result = SIZE_MAX;
        assert(pthread_create(&reader, NULL, __EndReader, &result) == 0);
        __SpinRandom(4000);
        streambuffer_end(g_pipe);
        assert(pthread_join(reader, NULL) == 0);
        assert(result == 0);

        streambuffer_construct(g_pipe, PIPE_CAPACITY, 0);
        assert(streambuffer_stream_out(g_pipe, fill, sizeof(fill), &g_options) == sizeof(fill));
        result = SIZE_MAX;
        assert(pthread_create(&writer, NULL, __EndWriter, &result) == 0);
        __SpinRandom(4000);
        streambuffer_end(g_pipe);
        assert(pthread_join(writer, NULL) == 0);
        assert(result == 0);

        // A byte written just before the end is read before the reader gets 0.
        streambuffer_construct(g_pipe, PIPE_CAPACITY, 0);
        result = 0;
        assert(pthread_create(&reader, NULL, __DrainReader, &result) == 0);
        __SpinRandom(4000);
        assert(streambuffer_stream_out(g_pipe, fill, 1, &g_options) == 1);
        streambuffer_end(g_pipe);
        assert(pthread_join(reader, NULL) == 0);
        assert(result == 1);
    }

    g_waitMode = WAIT_MODE_FORBIDDEN;
    free(g_pipe);
}

// Several writers share a ring that holds two packets, and wait for room as the
// kernel does. Every packet must arrive once, and no writer may sleep forever.
#define ROOM_WRITERS 3
#define ROOM_PACKETS 5000

static streambuffer_t* g_roomRing;

static void*
__RoomWriter(void* argument)
{
    unsigned int              value = (unsigned int)(uintptr_t)argument * ROOM_PACKETS;
    unsigned int              last = value + ROOM_PACKETS;
    streambuffer_packet_ctx_t packet;

    for (; value < last; value++) {
        assert(__StartPacketWithRoomWait(g_roomRing, sizeof(value), &packet) == sizeof(value));
        streambuffer_write_packet_data(&value, sizeof(value), &packet);
        streambuffer_write_packet_end(&packet);
    }
    return NULL;
}

static void
__CheckRoomThreads(void)
{
    static unsigned char      seen[ROOM_WRITERS * ROOM_PACKETS];
    pthread_t                 writers[ROOM_WRITERS];
    streambuffer_packet_ctx_t packet;
    unsigned int              value;
    int                       i;

    assert(streambuffer_create(2 * (sizeof(size_t) + sizeof(value)), STREAMBUFFER_MULTIPLE_WRITERS, &g_roomRing) == OS_EOK);
    g_waitMode = WAIT_MODE_HOST_FUTEX;
    for (i = 0; i < ROOM_WRITERS; i++) {
        assert(pthread_create(&writers[i], NULL, __RoomWriter, (void*)(uintptr_t)i) == 0);
    }
    for (i = 0; i < ROOM_WRITERS * ROOM_PACKETS; i++) {
        assert(streambuffer_read_packet_start(g_roomRing, &g_block, &packet) == sizeof(value));
        streambuffer_read_packet_data(&value, sizeof(value), &packet);
        streambuffer_read_packet_end(&packet);
        assert(value < sizeof(seen) && seen[value]++ == 0);
    }
    for (i = 0; i < ROOM_WRITERS; i++) {
        assert(pthread_join(writers[i], NULL) == 0);
    }
    g_waitMode = WAIT_MODE_FORBIDDEN;
    free(g_roomRing);
}

// A writer sends a pattern many times the size of a small pipe with blocking
// partial writes of changing sizes. A reader takes it with blocking partial
// reads of other sizes. Every byte must arrive once and in order.
#define STREAM_PIPE_CAPACITY 61
#define STREAM_PATTERN_BYTES 40000

static unsigned char g_streamPattern[STREAM_PATTERN_BYTES];

static void*
__PartialWriter(void* argument)
{
    size_t written = 0;
    size_t step = 0;
    size_t length;
    (void)argument;

    while (written < STREAM_PATTERN_BYTES) {
        length = step % 97 + 1;
        if (length > STREAM_PATTERN_BYTES - written) {
            length = STREAM_PATTERN_BYTES - written;
        }
        assert(streambuffer_stream_out(g_pipe, g_streamPattern + written, length, &g_blockPartial) == length);
        written += length;
        step += 7;
    }
    return NULL;
}

static void*
__PartialReader(void* argument)
{
    unsigned char buffer[53];
    size_t        received = 0;
    size_t        step = 0;
    size_t        length;
    size_t        count;
    (void)argument;

    while (received < STREAM_PATTERN_BYTES) {
        length = step % sizeof(buffer) + 1;
        if (length > STREAM_PATTERN_BYTES - received) {
            length = STREAM_PATTERN_BYTES - received;
        }
        count = streambuffer_stream_in(g_pipe, buffer, length, &g_blockPartial);
        assert(count != 0 && count <= length);
        assert(!memcmp(buffer, g_streamPattern + received, count));
        received += count;
        step += 11;
    }
    return NULL;
}

static void
__CheckPartialThreads(void)
{
    pthread_t reader;
    pthread_t writer;

    __FillPattern(g_streamPattern, sizeof(g_streamPattern), 17);
    assert(streambuffer_create(STREAM_PIPE_CAPACITY, 0, &g_pipe) == OS_EOK);
    g_waitMode = WAIT_MODE_HOST_FUTEX;
    assert(pthread_create(&reader, NULL, __PartialReader, NULL) == 0);
    assert(pthread_create(&writer, NULL, __PartialWriter, NULL) == 0);
    assert(pthread_join(writer, NULL) == 0);
    assert(pthread_join(reader, NULL) == 0);
    g_waitMode = WAIT_MODE_FORBIDDEN;
    free(g_pipe);
}

// Four writers and four readers move 20000 packets through one ring.
static void
__CheckConcurrentPackets(void)
{
    pthread_t    writers[WRITERS];
    pthread_t    readers[WRITERS];
    size_t       available;
    unsigned int index;

    __Reset((UINT_MAX / CAPACITY) * CAPACITY - 71);
    for (index = 0; index < WRITERS; index++) {
        assert(pthread_create(&writers[index], NULL, __WritePackets, (void*)(uintptr_t)index) == 0);
        assert(pthread_create(&readers[index], NULL, __ReadPackets, NULL) == 0);
    }
    for (index = 0; index < WRITERS; index++) {
        assert(pthread_join(writers[index], NULL) == 0);
        assert(pthread_join(readers[index], NULL) == 0);
    }
    for (index = 0; index < WRITERS * PACKETS; index++) {
        assert(atomic_load(&g_seen[index]) == 1);
    }
    streambuffer_get_bytes_available_in(g_stream, &available);
    assert(available == 0);
}

// --no-packet-contention leaves out __CheckConcurrentPackets. The TSan run
// uses it: streambuffer_read_packet_start reads the size of a packet before it
// takes the packet, so with several readers that read can overlap a writer
// that reuses the room. The reader then fails its compare-exchange and reads
// again, but TSan reports the overlap.
// A check that hangs, such as a writer that loops without making progress,
// ends the test as a failed assertion.
static void
__OnWatchdog(int signal)
{
    (void)signal;
    assert(!"The test did not finish in time: a call loops or sleeps forever");
}

int
main(int argc, char** argv)
{
    streambuffer_t invalid;
    size_t         available;
    int            packetContention = !(argc > 1 && !strcmp(argv[1], "--no-packet-contention"));

    assert(signal(SIGALRM, __OnWatchdog) != SIG_ERR);
    alarm(WATCHDOG_SECONDS);

    assert(streambuffer_create(0, 0, &g_stream) == OS_EINVALPARAMS);
    assert(streambuffer_create((size_t)UINT_MAX / 2 + 1, 0, &g_stream) == OS_EINVALPARAMS);
    streambuffer_construct(&invalid, SIZE_MAX, 0);
    streambuffer_get_bytes_available_out(&invalid, &available);
    assert(available == 0 && (invalid.options & STREAMBUFFER_DISABLED));
    streambuffer_construct(&invalid, UINT_MAX / 2, 0);
    atomic_store(&invalid.consumer_index, UINT_MAX - 3);
    atomic_store(&invalid.producer_comitted_index, 1);
    streambuffer_get_bytes_available_in(&invalid, &available);
    assert(available == 3);
    streambuffer_get_bytes_available_out(&invalid, &available);
    assert(available == UINT_MAX / 2);
    assert(streambuffer_create(CAPACITY, 0, &g_stream) == OS_EOK);
    __CheckPartialWrites(CAPACITY * 3);
    __CheckPartialWrites((UINT_MAX / CAPACITY) * CAPACITY);
    __CheckRollover();
    __CheckPacketSpans();
    __CheckDeadlines();
    __CheckPeekAndConsume(CAPACITY * 3 - 10);
    __CheckPeekAndConsume((UINT_MAX / CAPACITY) * CAPACITY - 10);
    __CheckConsumeGivesRoom();
    __CheckReserveAndCommit(CAPACITY * 3 - 50);
    __CheckReserveAndCommit((UINT_MAX / CAPACITY) * CAPACITY - 50);
    __CheckDisabledSpans();
    __CheckWakes();
    __CheckEndedStream();
    __CheckNullOptions();
    __CheckPacketLengths(CAPACITY * 3 - 100);
    __CheckPacketLengths((UINT_MAX / CAPACITY) * CAPACITY - 3);
    __CheckReusedHeader();
    __CheckWakeBeforeSleep();
    __CheckPacketRoom(CAPACITY * 3 - 10);
    __CheckPacketRoom((UINT_MAX / CAPACITY) * CAPACITY - 10);
    __CheckThreads();
    __CheckRoomThreads();
    __CheckPartialThreads();
    if (packetContention) {
        __CheckConcurrentPackets();
    }
    free(g_stream);
    printf("Streambuffers: rollover, framing, peeks, spans, full/empty, truncation, deadlines, stream spans, "
           "consume and commit, wait words, ended streams, partial writes, null options, packet lengths, reused headers, wakes before sleep, packet room and sleeping threads passed%s\n",
           packetContention ? ", with 20000 concurrent packets" : ", without the concurrent packets");
    return 0;
}
