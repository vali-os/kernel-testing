#include <os/convert/grants.h>
/**
 * Software-only controller for trusted Vali test images.
 *
 * One serialized Gracht executor owns all state. Accepted RX descriptors remain
 * posted until a TX frame is copied into them or close ends their use. TX reads and
 * RX writes use attachments of netd's actual SHM, never addresses sent over IPC.
 * No DMA/hardware claim is made. Fixed replay/journal arrays make lost delivery
 * recoverable without allocating in the packet path.
 *
 * Session 1 is ordinary loopback. Session 2 deliberately loses the first TX
 * admission, every live completion, one drain chunk and one drain end. The same
 * protocol recovery used by a controller must get netd through this session.
 *
 * Once the frames of session 2 are done, the link goes down and the event about it is
 * lost. It comes up again with an event, and then the controller faults and that
 * event is lost too. Each step waits for the next drain. netd can learn the lost
 * two only from the end of a drain. It then closes the session and opens another
 * one, which has no losses.
 */
#include "fake.h"
#include <ctt_netadapter_service_server.h>
#include <os/shm.h>
#include <os/handle.h>
#include <string.h>
#ifndef NETADAPTER_FAKE_HOST_TEST
#include <ddk/service/service.h>
#include <os/syslog.h>
#include <gracht/link/vali.h>
#include <io.h>
#include <internal/_utils.h>
#include <threads.h>
#include <stdlib.h>
#endif

#define POOLS 2u
#define SLOTS 32u
#define BATCH 4u
#define WINDOW 4u
#define JOURNAL 128u
#define TX CTT_NETADAPTER_DIRECTION_TX
#define RX CTT_NETADAPTER_DIRECTION_RX
#define SUCCESS CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS

enum SessionState { CLOSED, PREPARED, RUNNING };
// The session with the losses.
#define LOSSY_SESSION 2
// How far the losses behind the frames of that session have come.
enum LossStep { LOSS_WAITING, LOSS_LINK_DOWN, LOSS_LINK_UP, LOSS_FAULT };
struct Slot {
    uint64_t Sequence;
    bool Owned;
    struct ctt_netadapter_packet Packet;
};
struct Pool {
    enum ctt_netadapter_direction Direction;
    struct ctt_netadapter_pool Description;
    OSHandle_t Memory;
    struct Slot Slots[SLOTS];
    bool Mapped;
};
struct Batch {
    uint64_t Id;
    enum ctt_netadapter_direction Direction;
    uint32_t Count;
    struct ctt_netadapter_packet Packets[BATCH];
    struct ctt_netadapter_admission Admissions[BATCH];
};
/** The endpoint and what outlives a session. Closed names the last session that was
 * closed, so its close can be repeated. */
static struct {
    gracht_server_t* Server;
    uint64_t Generation;
    uint64_t Sessions;
    struct { gracht_conn_t Owner; struct ctt_netadapter_session Session; } Closed;
    enum LossStep Loss;
} g_endpoint;
/** One session. Opening the next one starts from zero. */
static struct {
    gracht_conn_t Owner;
    struct ctt_netadapter_session Session;
    struct ctt_netadapter_link Link;
    struct ctt_netadapter_counters Counters;
    struct ctt_netadapter_progress Progress;
    struct Pool Pools[POOLS]; // TX comes first
    struct Batch Batches[WINDOW];
    struct ctt_netadapter_completion Journal[JOURNAL];
    uint64_t DrainId;
    uint32_t Outstanding;
    enum SessionState State;
    oserr_t Fault;
    bool LostAdmission;
    unsigned LostDrain;
} g_fake;

/** Routing identity is checked even for one-way calls. This test uses today's
 * endpoint metadata; it does not add kernel-authenticated principals. */
static bool Active(struct gracht_message* m, const struct ctt_netadapter_session* s)
{
    return g_fake.State != CLOSED && m->client == g_fake.Owner &&
        s->id == g_fake.Session.id && s->generation == g_fake.Session.generation;
}

static struct ctt_netadapter_info Info(void)
{
    struct ctt_netadapter_info info = {
        .port_count = 1, .medium = CTT_NETADAPTER_MEDIUM_VIRTUAL,
        .min_mtu = 1500, .max_mtu = 1500, .current_mtu = 1500, .max_frame_size = 1514,
        .buffer_alignment = 1, .max_pool_bytes = 128 * 1024, .max_slots_per_pool = SLOTS,
        .max_batch_size = BATCH, .max_pending_batches = WINDOW,
        .max_unacked_completions = JOURNAL, .min_rx_slots = 4
    };
    info.current_mac = info.permanent_mac = (struct ctt_netadapter_mac){ .octet0 = 2, .octet5 = 1 };
    return info;
}

/** Validate both ACKs before advancing either. Ring entries are overwritten only
 * after retirement; packet ownership is independently tracked in each slot. */
static oserr_t Acknowledge(const struct ctt_netadapter_ack* ack)
{
    if (ack->through_batch_id > g_fake.Progress.consumed_batch_id ||
        ack->through_completion_sequence > g_fake.Progress.highest_completion_sequence) return OS_EINVALPARAMS;
    if (ack->through_batch_id > g_fake.Progress.retired_batch_id)
        g_fake.Progress.retired_batch_id = ack->through_batch_id;
    if (ack->through_completion_sequence > g_fake.Progress.retired_completion_sequence)
        g_fake.Progress.retired_completion_sequence = ack->through_completion_sequence;
    return OS_EOK;
}

static void* Bytes(struct Pool* pool, const struct ctt_netadapter_packet* packet)
{
    return (char*)SHMBuffer(&pool->Memory) + (size_t)packet->id.slot_id * pool->Description.slot_size + packet->data_offset;
}

/** Admission reserves one journal record for each owned slot. Completion consumes
 * that reservation, so the ring cannot overflow.
 * The slot becomes idle before sending events; publication failure changes no
 * ownership and records remain available to drain until cumulatively ACKed. */
static void Complete(struct Pool* pool, struct Slot* slot, uint32_t length)
{
    uint64_t sequence = ++g_fake.Progress.highest_completion_sequence;
    g_fake.Journal[(sequence - 1) % JOURNAL] = (struct ctt_netadapter_completion){
        .completion_sequence = sequence, .direction = pool->Direction,
        .id = slot->Packet.id, .status = SUCCESS, .detail = OS_EOK, .length = length
    };
    slot->Owned = false;
    g_fake.Outstanding--;
}

static void Push(uint64_t after)
{
    if (g_fake.Session.id == LOSSY_SESSION) return; // deterministic lost-final-event recovery
    while (after < g_fake.Progress.highest_completion_sequence) {
        struct ctt_netadapter_completion records[BATCH];
        uint32_t count = 0;
        while (count < BATCH && after < g_fake.Progress.highest_completion_sequence)
            records[count++] = g_fake.Journal[after++ % JOURNAL];
        (void)ctt_netadapter_event_completions_single(g_endpoint.Server, g_fake.Owner,
            &g_fake.Session, 0, records, count, &g_fake.Progress);
    }
}

static bool SamePacket(const struct ctt_netadapter_packet* a, const struct ctt_netadapter_packet* b)
{
    return a->id.queue_id == b->id.queue_id &&
        a->id.slot_id == b->id.slot_id && a->id.submission_sequence == b->id.submission_sequence &&
        a->data_offset == b->data_offset && a->length == b->length && a->flags == b->flags &&
        a->checksum_start == b->checksum_start && a->checksum_offset == b->checksum_offset;
}
static bool SamePool(const struct ctt_netadapter_pool* a, const struct ctt_netadapter_pool* b)
{
    return __SameSysSHMTransfer(&a->buffer, &b->buffer) &&
        a->slot_size == b->slot_size && a->slot_count == b->slot_count;
}

static oserr_t Admit(enum ctt_netadapter_direction direction, const struct ctt_netadapter_packet* packet)
{
    struct Pool* pool = &g_fake.Pools[direction == TX ? 0 : 1];
    struct Pool* rx = &g_fake.Pools[1];
    if (packet->id.queue_id || packet->id.slot_id >= pool->Description.slot_count) return OS_EINVALPARAMS;
    struct Slot* slot = &pool->Slots[packet->id.slot_id];
    if (!packet->id.submission_sequence || packet->id.submission_sequence <= slot->Sequence) return OS_EINVALPARAMS;
    slot->Sequence = packet->id.submission_sequence; // rejected descriptors also consume slot sequence
    if (slot->Owned) return OS_EBUSY;
    if (packet->flags || packet->checksum_start || packet->checksum_offset ||
        packet->data_offset > pool->Description.slot_size ||
        packet->length > pool->Description.slot_size - packet->data_offset ||
        (direction == TX && (packet->length < 14 || packet->length > 1514)) ||
        (direction == RX && packet->length < 1514)) return OS_EINVALPARAMS;
    if (g_fake.Fault != OS_EOK) return OS_EDEVFAULT;
    if (direction == TX && g_fake.Link.status != CTT_NETADAPTER_LINK_STATUS_UP) return OS_ENOTCONNECTED;
    if (g_fake.Progress.highest_completion_sequence - g_fake.Progress.retired_completion_sequence +
        g_fake.Outstanding >= JOURNAL) return OS_EBUSY;
    slot->Packet = *packet; slot->Owned = true; g_fake.Outstanding++;
    if (direction == TX) {
        // Copy before completing either slot. Loopback never retains a pointer
        // after completion and therefore has no hidden references at close.
        bool delivered = false;
        for (uint32_t i = 0; i < rx->Description.slot_count; ++i) if (rx->Slots[i].Owned) {
            memcpy(Bytes(rx, &rx->Slots[i].Packet), Bytes(pool, packet), packet->length);
            Complete(rx, &rx->Slots[i], packet->length);
            g_fake.Counters.rx_packets++; g_fake.Counters.rx_bytes += packet->length;
            delivered = true; break;
        }
        if (!delivered) { g_fake.Counters.rx_no_buffer++; g_fake.Counters.rx_dropped++; }
        Complete(pool, slot, packet->length);
        g_fake.Counters.tx_packets++; g_fake.Counters.tx_bytes += packet->length;
    }
    return OS_EOK;
}

static void Submit(struct gracht_message* m, const struct ctt_netadapter_session* s,
    uint64_t id, const struct ctt_netadapter_ack* ack,
    const struct ctt_netadapter_packet* packets, uint32_t count, enum ctt_netadapter_direction direction)
{
    if (!Active(m, s)) return;
    oserr_t status = Acknowledge(ack);
    struct Batch* batch = &g_fake.Batches[id ? (id - 1) % WINDOW : 0];
    bool fresh = false;
    if (status == OS_EOK) {
        if (!id || id <= g_fake.Progress.retired_batch_id) status = OS_ENOENT;
        else if (!count || count > BATCH) status = OS_EINVALPARAMS;
        else if (id <= g_fake.Progress.consumed_batch_id) {
            if (batch->Id != id || batch->Direction != direction || batch->Count != count) status = OS_EPROTOCOL;
            else for (uint32_t i = 0; i < count; ++i)
                if (!SamePacket(&batch->Packets[i], &packets[i])) { status = OS_EPROTOCOL; break; }
        } else if (direction == TX && g_fake.State != RUNNING) status = OS_EBUSY;
        else if (id != g_fake.Progress.consumed_batch_id + 1 ||
            id - g_fake.Progress.retired_batch_id > WINDOW) status = OS_EBUSY;
        else fresh = true;
    }
    if (fresh) {
        *batch = (struct Batch){ .Id = id, .Direction = direction, .Count = count };
        memcpy(batch->Packets, packets, count * sizeof(*packets));
        uint64_t before = g_fake.Progress.highest_completion_sequence;
        // Cache every result before attempting delivery. A duplicate batch must
        // neither copy a TX twice nor acquire RX ownership a second time.
        for (uint32_t i = 0; i < count; ++i) {
            batch->Admissions[i].id = packets[i].id;
            batch->Admissions[i].status = Admit(direction, &packets[i]);
        }
        g_fake.Progress.consumed_batch_id = id;
        Push(before); // intentionally permits completions before admission
        if (g_fake.Session.id == LOSSY_SESSION && direction == TX && !g_fake.LostAdmission) {
            g_fake.LostAdmission = true;
            return;
        }
    }
    (void)ctt_netadapter_event_batch_admitted_single(g_endpoint.Server, g_fake.Owner, s, id, status,
        status == OS_EOK ? batch->Admissions : NULL, status == OS_EOK ? count : 0, &g_fake.Progress);
}

void ctt_netadapter_get_info_invocation(struct gracht_message* m, uuid_t device, uint32_t port)
{
    struct ctt_netadapter_info info = Info();
    ctt_netadapter_get_info_response(m, device == NETADAPTER_FAKE_DEVICE && !port ? OS_EOK : OS_ENOENT, &info);
}
/** Attach the pool of one direction. Restrict the fake to whole, nonaliased pools
 * starting at zero. This subset matches netd; it avoids pretending to validate
 * storage aliases. */
static oserr_t Attach(struct Pool* pool, enum ctt_netadapter_direction direction, const struct ctt_netadapter_pool* description)
{
    SHMTransfer_t transfer;
    if (description->buffer.relative_offset || !description->slot_count || description->slot_count > SLOTS ||
        description->slot_size < 1514 || description->buffer.requested_length > 128 * 1024 ||
        (uint64_t)description->slot_count * description->slot_size > description->buffer.requested_length) return OS_EINVALPARAMS;
    oserr_t status = __FromSysSHMTransfer(&description->buffer, &transfer);
    if (status == OS_EOK) status = SHMAttachToken(&transfer.Token, &pool->Memory);
    if (status != OS_EOK) return status;
    if (description->buffer.requested_length > SHMBufferCapacity(&pool->Memory)) status = OS_EINVALPARAMS;
    else status = SHMMap(&pool->Memory, 0, (size_t)description->buffer.requested_length,
        direction == TX ? SHM_ACCESS_READ : SHM_ACCESS_READ | SHM_ACCESS_WRITE);
    if (status != OS_EOK) { OSHandleDestroy(&pool->Memory); return status; }
    pool->Direction = direction; pool->Description = *description; pool->Mapped = true;
    return OS_EOK;
}
static void Detach(void)
{
    for (uint32_t i = 0; i < POOLS; ++i) if (g_fake.Pools[i].Mapped) {
        OSHandleDestroy(&g_fake.Pools[i].Memory); g_fake.Pools[i].Mapped = false;
    }
}
void ctt_netadapter_open_invocation(struct gracht_message* m, const uuid_t device, const uint32_t port,
    const uint64_t features, const uint32_t mtu, const uint32_t filter,
    const struct ctt_netadapter_pool* txPool, const struct ctt_netadapter_pool* rxPool)
{
    oserr_t status = OS_EOK;
    if (device != NETADAPTER_FAKE_DEVICE || port) status = OS_ENOENT;
    else if (features || mtu != 1500 ||
        filter != (CTT_NETADAPTER_RX_FILTER_UNICAST | CTT_NETADAPTER_RX_FILTER_BROADCAST)) status = OS_ENOTSUPPORTED;
    else if (g_fake.State != CLOSED) {
        // A repeat by the owner gets the session again if it asks for the same pools.
        if (m->client != g_fake.Owner) status = OS_EBUSY;
        else if (!SamePool(&g_fake.Pools[0].Description, txPool) ||
            !SamePool(&g_fake.Pools[1].Description, rxPool)) status = OS_EINVALPARAMS;
    } else if (g_endpoint.Sessions && m->client == g_endpoint.Closed.Owner) status = OS_ENOENT;
    else if (txPool->buffer.token.export_id == rxPool->buffer.token.export_id) status = OS_EINVALPARAMS;
    else if (gracht_server_register_client(m)) status = OS_EOOM;
    else {
        memset(&g_fake, 0, sizeof(g_fake));
        status = Attach(&g_fake.Pools[0], TX, txPool);
        if (status == OS_EOK) status = Attach(&g_fake.Pools[1], RX, rxPool);
        if (status != OS_EOK) Detach();
        else {
            g_fake.State = PREPARED; g_fake.Owner = m->client;
            g_fake.Session = (struct ctt_netadapter_session){ .id = ++g_endpoint.Sessions, .generation = g_endpoint.Generation };
            g_fake.Link = (struct ctt_netadapter_link){ .sequence = 1,
                .status = CTT_NETADAPTER_LINK_STATUS_UP, .duplex = CTT_NETADAPTER_DUPLEX_FULL, .speed_bps = 1000000000 };
        }
    }
    struct ctt_netadapter_session session = status == OS_EOK ? g_fake.Session : (struct ctt_netadapter_session){0};
    ctt_netadapter_open_response(m, status, &session, 0, &g_fake.Link);
}
void ctt_netadapter_get_counters_invocation(struct gracht_message* m, const struct ctt_netadapter_session* s)
{ ctt_netadapter_get_counters_response(m, Active(m, s) ? OS_EOK : OS_ENOENT, &g_fake.Counters); }
void ctt_netadapter_close_invocation(struct gracht_message* m, const struct ctt_netadapter_session* s)
{
    if (!Active(m, s)) {
        bool repeated = g_endpoint.Sessions && m->client == g_endpoint.Closed.Owner &&
            s->id == g_endpoint.Closed.Session.id && s->generation == g_endpoint.Closed.Session.generation;
        ctt_netadapter_close_response(m, repeated ? OS_EOK : OS_ENOENT); return;
    }
    // No asynchronous backend exists: returning from the last copy quiesced all
    // accesses. Detach before replying, and retain the closed identity for retry.
    g_endpoint.Closed.Owner = g_fake.Owner; g_endpoint.Closed.Session = g_fake.Session;
    g_fake.State = CLOSED;
    Detach();
    g_fake.Outstanding = 0;
    ctt_netadapter_close_response(m, OS_EOK);
}
void ctt_netadapter_post_rx_batch_invocation(struct gracht_message* m, const struct ctt_netadapter_session* s,
    uint64_t id, const struct ctt_netadapter_ack* ack, const struct ctt_netadapter_packet* p, uint32_t n)
{ Submit(m, s, id, ack, p, n, RX); }
void ctt_netadapter_submit_tx_batch_invocation(struct gracht_message* m, const struct ctt_netadapter_session* s,
    uint64_t id, const struct ctt_netadapter_ack* ack, const struct ctt_netadapter_packet* p, uint32_t n)
{ Submit(m, s, id, ack, p, n, TX); }
void ctt_netadapter_acknowledge_invocation(struct gracht_message* m, const struct ctt_netadapter_session* s, const struct ctt_netadapter_ack* ack)
{
    if (!Active(m, s)) return;
    oserr_t status = Acknowledge(ack);
    ctt_netadapter_event_ack_progress_single(g_endpoint.Server, g_fake.Owner, s, ack, status, &g_fake.Progress);
}
/** The steps behind the frames of the lossy session. Each needs a drain of its own, and none starts
 * before netd has taken every completion. The link event that is sent goes out before
 * the end of the drain, as it would from a real controller. */
static void Lose(void)
{
    if (g_fake.Session.id != LOSSY_SESSION || g_fake.Counters.tx_packets != NETADAPTER_TEST_FRAMES ||
        g_fake.Progress.retired_completion_sequence != g_fake.Progress.highest_completion_sequence) return;
    switch (g_endpoint.Loss) {
        case LOSS_WAITING: // no event
            g_fake.Link = (struct ctt_netadapter_link){ .sequence = 2, .status = CTT_NETADAPTER_LINK_STATUS_DOWN };
            g_endpoint.Loss = LOSS_LINK_DOWN; break;
        case LOSS_LINK_DOWN:
            g_fake.Link = (struct ctt_netadapter_link){ .sequence = 3, .status = CTT_NETADAPTER_LINK_STATUS_UP,
                .duplex = CTT_NETADAPTER_DUPLEX_FULL, .speed_bps = 1000000000 };
            (void)ctt_netadapter_event_link_changed_single(g_endpoint.Server, g_fake.Owner, &g_fake.Session, &g_fake.Link);
            g_endpoint.Loss = LOSS_LINK_UP; break;
        case LOSS_LINK_UP: // no event
            g_fake.Fault = OS_EDEVFAULT; g_endpoint.Loss = LOSS_FAULT; break;
        case LOSS_FAULT: break;
    }
}
void ctt_netadapter_drain_invocation(struct gracht_message* m, const struct ctt_netadapter_session* s,
    uint64_t id, uint64_t after, uint32_t limit, const struct ctt_netadapter_ack* ack)
{
    if (!Active(m, s) || id <= g_fake.DrainId) return;
    g_fake.DrainId = id;
    oserr_t status = Acknowledge(ack);
    Lose();
    uint64_t highest = g_fake.Progress.highest_completion_sequence;
    uint32_t count = 0;
    struct ctt_netadapter_completion records[BATCH];
    if (status == OS_EOK) {
        if (after < g_fake.Progress.retired_completion_sequence) status = OS_ENOENT;
        else if (after > highest || !limit || limit > BATCH) status = OS_EINVALPARAMS;
        else {
            count = (uint32_t)(highest - after < limit ? highest - after : limit);
            for (uint32_t i = 0; i < count; ++i) records[i] = g_fake.Journal[(after + i) % JOURNAL];
        }
    }
    // Snapshot copied before sending. A failed publication doesn't retain a
    // request buffer or block future drains. The journal is the recovery source.
    unsigned loss = g_fake.Session.id == LOSSY_SESSION && count && g_fake.LostDrain < 2 ? ++g_fake.LostDrain : 0;
    if (count && loss != 1) ctt_netadapter_event_completions_single(g_endpoint.Server, g_fake.Owner, s, id, records, count, &g_fake.Progress);
    if (loss != 2) ctt_netadapter_event_drain_end_single(g_endpoint.Server, g_fake.Owner, s, id, status,
        after, after + count, count, highest, &g_fake.Link, g_fake.Fault, &g_fake.Progress);
}
void ctt_netadapter_start_invocation(struct gracht_message* m, const struct ctt_netadapter_session* s)
{
    oserr_t status = Active(m, s) ? OS_EOK : OS_ENOENT;
    if (status == OS_EOK && g_fake.State == PREPARED) {
        if (g_fake.Fault != OS_EOK || g_fake.Outstanding < 4) status = OS_EBUSY;
        else g_fake.State = RUNNING;
    }
    ctt_netadapter_start_response(m, status);
}

#ifndef NETADAPTER_FAKE_HOST_TEST
static int Serve(void* unused)
{
    (void)unused;
    struct gracht_link_vali* link;
    gracht_server_configuration_t config;
    gracht_server_configuration_init(&config);
    gracht_server_configuration_set_num_workers(&config, 0); // ordered controller executor
    gracht_server_configuration_set_max_msg_size(&config, CTT_NETADAPTER_LIMIT_FRAME_BYTES);
    if (gracht_link_vali_create(&link)) goto fail;
    gracht_link_vali_set_listen(link, 1);
    gracht_link_vali_set_address(link, &(IPCAddress_t){ .Type = IPC_ADDRESS_PATH, .Data.Path = NETADAPTER_FAKE_PATH });
    if (gracht_server_create(&config, &g_endpoint.Server) ||
        gracht_server_register_protocol(g_endpoint.Server, &ctt_netadapter_server_protocol) ||
        gracht_server_add_link(g_endpoint.Server, (struct gracht_link*)link)) goto fail;
    // The endpoint identifies the lifetime of the process. Session IDs count up in it.
    g_endpoint.Generation = GetNativeHandle(gracht_link_get_handle((struct gracht_link*)link));
    NOTICE("NETADAPTER FAKE ready at %s", NETADAPTER_FAKE_PATH);
    if (!gracht_server_main_loop(g_endpoint.Server)) return 0;
fail:
    ERROR("NETADAPTER FAKE startup/executor failure");
    exit(-1);
    return -1;
}
void ServiceInitialize(struct ServiceStartupOptions* options)
{
    (void)options;
    thrd_t thread;
    if (thrd_create(&thread, Serve, NULL) != thrd_success) { ERROR("NETADAPTER FAKE thread failure"); exit(-1); }
    thrd_detach(thread);
}
#endif
