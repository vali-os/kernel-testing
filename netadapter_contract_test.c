/**
 * Wire regression for the asynchronous netadapter contract.
 *
 * Exercise actual generated request/event encoders and event decoders. Only the
 * transport allocation/send boundary is substituted. Link-time section removal
 * discards unrelated generated callbacks, so no fake driver implementation is
 * needed merely to check message flags, array bounds, correlation and framing.
 */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <ctt_netadapter_service_client.h>
#include <ctt_netadapter_service_server.h>

#define OP(name) SERVICE_CTT_NETADAPTER_##name##_ID
enum { PEER = 77, LIMIT = CTT_NETADAPTER_LIMIT_BATCH_RECORDS, HEADER = GRACHT_MESSAGE_HEADER_SIZE };
static char Wire[CTT_NETADAPTER_LIMIT_FRAME_BYTES];
static uint32_t Length;
static unsigned int Calls;
// Stands in for the context a client is created with.
static int Context;
static uint64_t RequestId;
static const struct ctt_netadapter_session Session = {123, 456};
static const struct ctt_netadapter_ack Ack = {4, 5};
static const struct ctt_netadapter_progress Progress = {4, 5, 6, 5 + LIMIT};
static const struct ctt_netadapter_link Link = {
    8, CTT_NETADAPTER_LINK_STATUS_UP, CTT_NETADAPTER_DUPLEX_HALF, 100000000
};

// Serialized sizes. A packet descriptor is 32 bytes and a completion record 46
// bytes. The completion chunk is the largest message, and TOO_MANY records do not fit.
enum { PACKET_BYTES = 32, COMPLETION_BYTES = 46, ADMISSION_BYTES = 20 };
_Static_assert(HEADER + 60 + COMPLETION_BYTES * LIMIT <= CTT_NETADAPTER_LIMIT_FRAME_BYTES,
    "a full completion chunk must fit one frame");
enum { TOO_MANY = (CTT_NETADAPTER_LIMIT_FRAME_BYTES - HEADER - 60) / COMPLETION_BYTES + 1 };

_Static_assert(SERVICE_CTT_NETADAPTER_ID == 193, "service identity changed");

int gracht_client_get_buffer(gracht_client_t* client, gracht_buffer_t* buffer)
{
    (void)client;
    memset(Wire, 0, sizeof(Wire));
    *buffer = (gracht_buffer_t){ .data = Wire, .limit = sizeof(Wire) };
    return 0;
}
int gracht_server_get_buffer(gracht_server_t* server, gracht_buffer_t* buffer)
{ (void)server; return gracht_client_get_buffer(NULL, buffer); }

static int Publish(gracht_buffer_t* buffer)
{
    if (buffer->error) { errno = buffer->error; return -1; }
    assert(buffer->index <= sizeof(Wire));
    Length = buffer->index;
    memcpy(Wire + 4, &Length, 4);
    return 0;
}
int gracht_client_invoke(gracht_client_t* client, struct gracht_message_context* context, gracht_buffer_t* buffer)
{ (void)client; (void)context; return Publish(buffer); }
int gracht_server_send_event(gracht_server_t* server, gracht_conn_t client, gracht_buffer_t* buffer, unsigned int flags)
{ (void)server; assert(client == PEER && flags == 0); return Publish(buffer); }

static gracht_buffer_t Payload(uint8_t operation, uint8_t flags, uint32_t length)
{
    uint16_t service;

    // The header holds the 16 bit service ID at offset 8, then the operation and the flags.
    memcpy(&service, Wire + 8, sizeof(service));
    assert(Length == length && service == SERVICE_CTT_NETADAPTER_ID);
    assert((uint8_t)Wire[10] == operation && (uint8_t)Wire[11] == flags);
    return (gracht_buffer_t){ .data = Wire, .index = HEADER, .limit = Length };
}
static void MatchSession(const struct ctt_netadapter_session* session)
{ assert(session->id == Session.id && session->generation == Session.generation); }
static void MatchProgress(const struct ctt_netadapter_progress* progress)
{
    assert(progress->retired_batch_id == 4 && progress->retired_completion_sequence == 5);
    assert(progress->consumed_batch_id == 6 && progress->highest_completion_sequence == 5 + LIMIT);
}

static void OnCompletions(gracht_client_t* client, void* context,
    const struct ctt_netadapter_session* session, const uint64_t request_id,
    const struct ctt_netadapter_completion* records, const uint32_t count,
    const struct ctt_netadapter_progress* progress)
{
    (void)client; assert(context == &Context); assert(request_id == RequestId && count == LIMIT);
    MatchSession(session); MatchProgress(progress);
    for (uint32_t i = 0; i < count; ++i) {
        assert(records[i].completion_sequence == 6 + i);
        assert(records[i].id.submission_sequence == 100 + i);
        assert(records[i].direction == (i % 2 ? CTT_NETADAPTER_DIRECTION_RX : CTT_NETADAPTER_DIRECTION_TX));
        // The checksum result survives the round trip.
        assert(records[i].flags == (i % 2 ? CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE : 0));
        assert(records[i].checksum == (i % 2 ? 0xF00D - i : 0));
    }
    ++Calls;
}
static void OnBatchAdmitted(gracht_client_t* client, void* context,
    const struct ctt_netadapter_session* session, const uint64_t batch_id,
    const oserr_t status, const struct ctt_netadapter_admission* admissions, const uint32_t count,
    const struct ctt_netadapter_progress* progress)
{
    (void)client; assert(context == &Context); assert(batch_id == 6 && status == OS_EOK);
    MatchSession(session); MatchProgress(progress); assert(count == LIMIT);
    for (uint32_t i = 0; i < count; ++i) assert(admissions[i].id.submission_sequence == 100 + i);
    ++Calls;
}
static void OnDrainEnd(gracht_client_t* client, void* context,
    const struct ctt_netadapter_session* session, const uint64_t request_id, const oserr_t status,
    const uint64_t after_sequence, const uint64_t through_sequence, const uint32_t count,
    const uint64_t snapshot_highest, const struct ctt_netadapter_link* link, const oserr_t fault,
    const struct ctt_netadapter_progress* progress)
{
    (void)client; assert(context == &Context); assert(request_id == RequestId && status == OS_EOK);
    MatchSession(session); MatchProgress(progress);
    assert(after_sequence == 5 && through_sequence == 5 + LIMIT && count == LIMIT && snapshot_highest == 5 + LIMIT);
    assert(link->sequence == Link.sequence && link->status == Link.status);
    assert(link->duplex == Link.duplex && link->speed_bps == Link.speed_bps && fault == OS_EDEVFAULT);
    ++Calls;
}
static void OnAckProgress(gracht_client_t* client, void* context,
    const struct ctt_netadapter_session* session, const struct ctt_netadapter_ack* ack,
    const oserr_t status, const struct ctt_netadapter_progress* progress)
{
    (void)client; assert(context == &Context); assert(status == OS_EOK);
    MatchSession(session); MatchProgress(progress);
    assert(ack->through_batch_id == 4 && ack->through_completion_sequence == 5);
    ++Calls;
}

static const struct ctt_netadapter_client_events Events = {
    .batch_admitted = OnBatchAdmitted,
    .completions    = OnCompletions,
    .drain_end      = OnDrainEnd,
    .ack_progress   = OnAckProgress
};

// What ctt_netadapter_client_register hands to the runtime.
static gracht_protocol_t* Protocol;
static const void*        RegisteredEvents;

int gracht_client_register_protocol(gracht_client_t* client, gracht_protocol_t* protocol, const void* events)
{ (void)client; Protocol = protocol; RegisteredEvents = events; return 0; }
void gracht_client_unregister_protocol(gracht_client_t* client, gracht_protocol_t* protocol)
{ (void)client; (void)protocol; abort(); }

// Decodes an event the way the client runtime does: through the protocol's
// function for the event, with the registered table and the client's context.
static void Dispatch(uint8_t event, gracht_buffer_t* buffer)
{
    for (uint8_t i = 0; i < Protocol->num_functions; ++i) {
        if (Protocol->functions[i].id == event) {
            ((void (*)(gracht_client_t*, gracht_buffer_t*, const void*, void*))Protocol->functions[i].address)(
                NULL, buffer, RegisteredEvents, &Context);
            return;
        }
    }
    abort();
}

int main(void)
{
    assert(ctt_netadapter_client_register(NULL, &Events) == 0 && RegisteredEvents == &Events);
    struct ctt_netadapter_packet packets[LIMIT] = {0};
    struct ctt_netadapter_completion records[TOO_MANY] = {0};
    struct ctt_netadapter_admission admissions[LIMIT] = {0};
    for (uint32_t i = 0; i < LIMIT; ++i) {
        packets[i].id.submission_sequence = 100 + i;
        packets[i].length = 1514;
        packets[i].flags = CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM;
        packets[i].checksum_start = 34;
        packets[i].checksum_offset = (uint16_t)(6 + i);
        records[i].id = admissions[i].id = packets[i].id;
        records[i].completion_sequence = 6 + i;
        records[i].direction = i % 2 ? CTT_NETADAPTER_DIRECTION_RX : CTT_NETADAPTER_DIRECTION_TX;
        if (i % 2) {
            records[i].flags = CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE;
            records[i].checksum = (uint16_t)(0xF00D - i);
        }
    }
    assert(ctt_netadapter_post_rx_batch(NULL, NULL, &Session, 6, &Ack, packets, LIMIT) == 0);
    gracht_buffer_t b = Payload(OP(POST_RX_BATCH), MESSAGE_FLAG_ASYNC, HEADER + 44 + PACKET_BYTES * LIMIT);
    struct ctt_netadapter_session decoded;
    deserialize_ctt_netadapter_session(&b, &decoded); MatchSession(&decoded);
    assert(deserialize_uint64(&b) == 6);
    struct ctt_netadapter_ack ack;
    deserialize_ctt_netadapter_ack(&b, &ack);
    assert(ack.through_batch_id == 4 && ack.through_completion_sequence == 5);
    assert(deserialize_uint32(&b) == LIMIT);
    for (uint32_t i = 0; i < LIMIT; ++i) {
        struct ctt_netadapter_packet packet;
        deserialize_ctt_netadapter_packet(&b, &packet);
        assert(packet.id.submission_sequence == 100 + i && packet.length == 1514);
        assert(packet.flags == CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM);
        assert(packet.checksum_start == 34 && packet.checksum_offset == 6 + i);
    }
    assert(!b.error && b.index == b.limit);
    assert(ctt_netadapter_submit_tx_batch(NULL, NULL, &Session, 6, &Ack, packets, LIMIT) == 0);
    (void)Payload(OP(SUBMIT_TX_BATCH), MESSAGE_FLAG_ASYNC, HEADER + 44 + PACKET_BYTES * LIMIT);
    assert(ctt_netadapter_acknowledge(NULL, NULL, &Session, &Ack) == 0);
    (void)Payload(OP(ACKNOWLEDGE), MESSAGE_FLAG_ASYNC, HEADER + 32);
    assert(ctt_netadapter_drain(NULL, NULL, &Session, 9, 5, LIMIT, &Ack) == 0);
    (void)Payload(OP(DRAIN), MESSAGE_FLAG_ASYNC, HEADER + 52);
    assert(ctt_netadapter_start(NULL, NULL, &Session) == 0);
    (void)Payload(OP(START), MESSAGE_FLAG_SYNC, HEADER + 16);

    // OPEN carries both pools, and each keeps its place.
    struct ctt_netadapter_pool pools[2] = {{ .slot_size = 2048, .slot_count = 32 }, { .slot_size = 4096, .slot_count = 128 }};
    pools[0].buffer.token.export_id = 71;
    pools[1].buffer.token.export_id = 72;
    assert(ctt_netadapter_open(NULL, NULL, 9, 1, CTT_NETADAPTER_FEATURE_TX_CHECKSUM, 1500, 3, &pools[0], &pools[1]) == 0);
    b = Payload(OP(OPEN), MESSAGE_FLAG_SYNC, Length);
    assert(deserialize_uint32(&b) == 9 && deserialize_uint32(&b) == 1);
    assert(deserialize_uint64(&b) == CTT_NETADAPTER_FEATURE_TX_CHECKSUM);
    assert(deserialize_uint32(&b) == 1500 && deserialize_uint32(&b) == 3);
    for (uint32_t i = 0; i < 2; ++i) {
        struct ctt_netadapter_pool pool;
        deserialize_ctt_netadapter_pool(&b, &pool);
        assert(pool.buffer.token.export_id == 71 + i && pool.slot_size == pools[i].slot_size);
        assert(pool.slot_count == pools[i].slot_count);
    }
    assert(!b.error && b.index == b.limit);

    assert(ctt_netadapter_event_batch_admitted_single(NULL, PEER, &Session, 6, OS_EOK, admissions, LIMIT, &Progress) == 0);
    b = Payload(OP(EVENT_BATCH_ADMITTED), MESSAGE_FLAG_EVENT, HEADER + 64 + ADMISSION_BYTES * LIMIT);
    Dispatch(OP(EVENT_BATCH_ADMITTED), &b); assert(!b.error && b.index == b.limit);
    // Both live pushes and replay chunks use the same bounded batched encoding.
    for (uint32_t request = 0; request <= 9; request += 9) {
        RequestId = request;
        assert(ctt_netadapter_event_completions_single(NULL, PEER, &Session, request, records, LIMIT, &Progress) == 0);
        b = Payload(OP(EVENT_COMPLETIONS), MESSAGE_FLAG_EVENT, HEADER + 60 + COMPLETION_BYTES * LIMIT);
        Dispatch(OP(EVENT_COMPLETIONS), &b); assert(!b.error && b.index == b.limit);
    }
    // Every payload truncation must fail before an ownership callback. No state
    // machine is involved: malformed-wire rejection belongs in generated code.
    unsigned int calls = Calls;
    for (uint32_t limit = HEADER; limit < Length; ++limit) {
        b = (gracht_buffer_t){ .data = Wire, .index = HEADER, .limit = limit };
        Dispatch(OP(EVENT_COMPLETIONS), &b);
        assert(b.error && Calls == calls);
    }
    uint32_t malicious_count = UINT32_MAX;
    memcpy(Wire + HEADER + 24, &malicious_count, 4);
    b = (gracht_buffer_t){ .data = Wire, .index = HEADER, .limit = Length };
    Dispatch(OP(EVENT_COMPLETIONS), &b); assert(b.error && Calls == calls);
    assert(ctt_netadapter_event_completions_single(NULL, PEER, &Session, 9, records, TOO_MANY, &Progress) == -1);
    assert(errno == EMSGSIZE);
    assert(ctt_netadapter_event_drain_end_single(NULL, PEER, &Session, 9, OS_EOK, 5, 5 + LIMIT, LIMIT, 5 + LIMIT, &Link, OS_EDEVFAULT, &Progress) == 0);
    RequestId = 9;
    b = Payload(OP(EVENT_DRAIN_END), MESSAGE_FLAG_EVENT, HEADER + 116);
    Dispatch(OP(EVENT_DRAIN_END), &b); assert(!b.error && b.index == b.limit);
    assert(ctt_netadapter_event_ack_progress_single(NULL, PEER, &Session, &Ack, OS_EOK, &Progress) == 0);
    b = Payload(OP(EVENT_ACK_PROGRESS), MESSAGE_FLAG_EVENT, HEADER + 68);
    Dispatch(OP(EVENT_ACK_PROGRESS), &b); assert(!b.error && b.index == b.limit);
    assert(Calls == 5);
    puts("netadapter generated contract tests passed");
    return 0;
}
