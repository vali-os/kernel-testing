#include <assert.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ds/streambuffer.h>
#include <os/futex.h>

#define CAPACITY 4056
#define WRITERS 4
#define PACKETS 5000

static streambuffer_rw_options_t g_options = {.flags = STREAMBUFFER_NO_BLOCK};
static streambuffer_rw_options_t g_peek = {.flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_PEEK};
static streambuffer_t* g_stream;
static atomic_uint g_seen[WRITERS * PACKETS];

void* dsalloc(size_t size) { return malloc(size); }
void dsfree(void* pointer) { free(pointer); }
// What a wait reports. OS_EOK means the test must not wait at all.
static oserr_t g_waitResult = OS_EOK;
static unsigned int g_waits;

oserr_t dswait(OSFutexParameters_t* parameters, OSAsyncContext_t* context)
{
    (void)parameters; (void)context;
    assert(g_waitResult != OS_EOK && "Tests must never enter blocking stream helpers");
    g_waits++;
    return g_waitResult;
}
void dswake(OSFutexParameters_t* parameters) { (void)parameters; }

static void
__Reset(unsigned int index)
{
    streambuffer_construct(g_stream, CAPACITY,
        STREAMBUFFER_MULTIPLE_READERS | STREAMBUFFER_MULTIPLE_WRITERS);
    atomic_store(&g_stream->producer_index, index);
    atomic_store(&g_stream->producer_comitted_index, index);
    atomic_store(&g_stream->consumer_index, index);
    atomic_store(&g_stream->consumer_comitted_index, index);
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
    g_waitResult = OS_ETIMEOUT;
    g_waits = 0;

    // An empty ring: nothing to read.
    __Reset(0);
    assert(streambuffer_stream_in(g_stream, data, 16, &options) == 0 && g_waits == 1);
    assert(streambuffer_read_packet_start(g_stream, &options, &packet) == 0 && g_waits == 2);

    // A full ring: no room to write.
    assert(streambuffer_stream_out(g_stream, data, sizeof(data), &fill) > 0);
    assert(streambuffer_stream_out(g_stream, data, 16, &options) == 0 && g_waits == 3);
    assert(streambuffer_write_packet_start(g_stream, 16, &options, &packet) == 0 && g_waits == 4);

    g_waitResult = OS_EOK;
    __Reset(0);
}

int
main(void)
{
    pthread_t writers[WRITERS];
    pthread_t readers[WRITERS];
    streambuffer_t invalid;
    size_t available;
    unsigned int index;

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
    __CheckRollover();
    __CheckPacketSpans();
    __CheckDeadlines();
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
    free(g_stream);
    puts("Streambuffers: rollover, framing, peeks, spans, full/empty, truncation, deadlines and 20000 concurrent packets passed");
    return 0;
}
