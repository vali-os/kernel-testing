#include <internal/_shm_transfer.h>
#include <os/convert/grants.h>
/** Exercise the real driver, the common Ethernet code and the netd session engine
 * against a deterministic DMA boundary. Generated handlers are called directly;
 * virtio_ipc_test.c covers actual IPC, PCI transport and interrupt delivery in
 * the guest. virtio_registry_test.c covers main.c and interrupt.c.
 *
 * The packet cases use the netadapter contract only: the request handlers, the
 * events and the queue model. What needs the structures of the driver or of the
 * common code is in the __Driver functions, in the __TestDriver cases and in the
 * stand-ins for interrupt.c.
 */
#include "virtio-net.h"
#include "../../modules/eth/common/netadapter-private.h"
#include <ddk/utils.h>
#include <os/usched/mutex.h>
#include "fake.h"
#include <string.h>
#include "session.h"
#include "net_shm_mock.h"
#include "session_send.h"
#include "../virtio_dma_model.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "virtio_test:%d: %s\n", __LINE__, #x);                                 \
            abort();                                                                               \
        }                                                                                          \
    } while (0)
#define OP(name) SERVICE_CTT_NETADAPTER_##name##_ID
static NetAdapterReply_t     reply;
static NetAdapterEvent_t     events[128];
static unsigned              eventCount, txCount, rxCount;
static uint64_t              txSeen, now;
static NetAdapterSession_t*  adapter;
// RX packets that ReceivePacket accepted. Pump releases them after each event.
static NetAdapterRxPacket_t  held[ETHERNET_SLOTS];
static unsigned              heldCount;
static struct gracht_message message = {
    .client = 3,
    .security = {.source = GRACHT_SECURITY_KERNEL, .principal = 42}
};

// The network card behind the queue model.
struct TestCard {
    uint8_t  Mac[6];
    uint16_t LinkStatus;
    // Features the card offers.
    uint64_t Features;
    // Most descriptors the card allows in one queue. QEMU has 256.
    uint16_t QueueSize;
    // Every frame that is sent comes back through the receive queue.
    bool     Loopback;
};
#define __CARD_FEATURES (VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS)
#define __CARD_DEFAULT                                                                              \
    (struct TestCard){.Mac = {0x52, 1, 1, 1, 1, 1}, .LinkStatus = 1, .Features = __CARD_FEATURES,   \
                      .QueueSize = 256}
static struct TestCard g_card;
static unsigned        g_macReads;

static VirtioNetDevice_t* g_device;
static bool               g_failReset;
static bool               g_failNotify;
static bool               g_failSubmit;
static bool               g_failInterrupt;
static bool               g_failTransport;
// DRIVER_OK is set, so the device may use its queues.
static bool               g_driverOk;
static bool               g_failLink;
static unsigned           g_submissions;
static unsigned           g_resets;
static unsigned           g_signals;
static bool               g_dropEvents;
static bool               g_dropAdmission;
static unsigned           g_faults;
// Error lines of the driver. The common code logs its own.
static unsigned           g_errorLines;
static unsigned           g_linkEvents;
static unsigned           g_interruptTeardowns;
static unsigned           g_transportTeardowns;

// Session of the last successful open, and the progress in the last event.
static struct ctt_netadapter_session  g_identity;
static struct ctt_netadapter_progress g_progress;

// Packets of the transmit batch that is being submitted. The queue model
// compares each frame it sends with the next one.
static const struct ctt_netadapter_packet* g_transmits;
static unsigned                            g_transmitCount;

// The last frame that the card sent, with its Virtio header.
static unsigned char g_wire[1600];
static unsigned      g_wireLength;

void
OSSysLogWrite(
        enum OSSysLogLevel level,
        const char*        format, ...)
{
    g_errorLines += level == OSSYSLOGLEVEL_ERROR && !strncmp(format, "virtio-net", 10);
}

oserr_t
VirtioNetUnregisterInterrupt(
        VirtioNetDevice_t* device)
{
    CHECK(!device->ReceiveQueue && !device->TransmitQueue);
    if (device->EventDescriptor != -1) {
        CHECK(device->EventDescriptor == 42);
        device->EventDescriptor = -1;
        g_interruptTeardowns++;
    }
    return OS_EOK;
}

oserr_t
VirtioPciTransportDestroy(
        VirtioPciTransport_t* transport)
{
    oserr_t status;

    // The real one returns early for a transport that was never set up.
    if (transport->Device == NULL) {
        return OS_EOK;
    }
    g_transportTeardowns++;
    transport->Closing = true;
    status = DMAClose(&transport->DmaContext);
    if (status == OS_EOK) {
        *transport = (VirtioPciTransport_t){0};
    }
    return status;
}

oserr_t
VirtioPciTransportInitialize(
    _In_  BusDevice_t*          busDevice,
    _Out_ VirtioPciTransport_t* transport)
{
    if (g_failTransport) {
        return OS_ENOTSUPPORTED;
    }
    transport->Device = busDevice;
    transport->Regions[VIRTIO_PCI_CAP_DEVICE_CFG - 1].Length = 8;
    CHECK(DMAOpen(busDevice->Base.Id, UINT64_MAX, &transport->DmaContext) == OS_EOK);
    return OS_EOK;
}

oserr_t
VirtioPciRegionRead(
    _In_  const VirtioPciRegion_t* region,
    _In_  uint32_t                 offset,
    _In_  size_t                   width,
    _Out_ uint64_t*                value)
{
    *value = 0;
    if (region->Length == 8) {
        CHECK(offset < 6 ? width == 1 : offset == 6 && width == 2);
        if (g_failLink && offset == 6) {
            return OS_EDEVFAULT;
        }
        *value = offset < 6 ? g_card.Mac[offset] : g_card.LinkStatus;
        g_macReads += offset < 6;
    }
    return OS_EOK;
}

oserr_t
VirtioNetRegisterInterrupt(
    _InOut_ VirtioNetDevice_t* device)
{
    if (g_failInterrupt) {
        return OS_EUNKNOWN;
    }
    device->EventDescriptor = 42;
    return OS_EOK;
}

// Translate the deliberately nonadjacent DMA segments back to the CPU mapping.
static void*
__DmaPointer(uint64_t address)
{
    return __TestDmaPointer(address);
}

int
ctt_netadapter_event_link_changed_single(
    _In_ gracht_server_t*                     server,
    _In_ gracht_conn_t                        client,
    _In_ const struct ctt_netadapter_session* session,
    _In_ const struct ctt_netadapter_link*    link)
{
    CHECK(client == message.client && link->sequence > 1);
    g_linkEvents++;
    return 0;
}

// More chains than any ring of the tests has descriptors.
#define __TEST_CHAINS 256

struct TestChain {
    VirtioQueueBuffer_t Buffers[1];
    uint16_t            Count;
    void*               Context;
    bool                Used;
    bool                Done;
    uint32_t            Written;
    // Position in the available ring. The card takes chains in this order.
    uint64_t            Sequence;
    // The packet of the client that a transmit chain has to match.
    const struct ctt_netadapter_packet* Packet;
};

// A split queue as the driver sees it. Chains take descriptors out of the ring
// and give them back when they are polled or aborted.
struct VirtioSplitQueue {
    struct TestChain Chains[__TEST_CHAINS];
    uint16_t         Size;
    uint16_t         FreeDescriptors;
    bool             Receive;
    bool             Created;
    // Chains published so far, and how many of them the last notification covered.
    uint64_t         Published;
    uint64_t         Announced;
    // Writes to the notification register.
    unsigned         Notifications;
    // A failed notification blocks the queue until it is created again.
    bool             NotificationFailed;
};
static struct VirtioSplitQueue g_rxQueue, g_txQueue;

// Count the frames that the driver has in a queue.
static unsigned
__QueuedFrames(
    _In_ const struct VirtioSplitQueue* queue)
{
    unsigned count = 0;

    for (unsigned i = 0; i < __TEST_CHAINS; ++i) {
        count += queue->Chains[i].Used;
    }
    return count;
}

// Check that the device was notified about every chain in its queues. Before the
// start it must not be.
static bool
__QueuesAnnounced(void)
{
    return !g_driverOk ||
           (g_rxQueue.Announced == g_rxQueue.Published && g_txQueue.Announced == g_txQueue.Published);
}

// Check that the card can reach a range: it lies in one segment of a DMA
// buffer, or in one segment of a mapping that is given to the card.
static bool
__IsDeviceMemory(
    _In_ uint64_t address,
    _In_ uint32_t length)
{
    for (struct DMABuffer* buffer = g_dmaBuffers; buffer; buffer = buffer->Next) {
        for (uint32_t i = 0; i < buffer->Count; ++i) {
            const struct DMASegment* segment = &buffer->Segments[i];
            if (address >= segment->Address && address - segment->Address < segment->Length) {
                return length <= segment->Length - (address - segment->Address);
            }
        }
    }
    for (struct DMAMapping* mapping = g_dmaMappings; mapping; mapping = mapping->Next) {
        for (uint32_t i = 0; i < mapping->Count; ++i) {
            const struct DMASegment* segment = &mapping->Segments[i];
            if (address >= segment->Address && address - segment->Address < segment->Length) {
                return mapping->Active && length <= segment->Length - (address - segment->Address);
            }
        }
    }
    return false;
}

void
usched_mtx_lock(
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
}

void
usched_mtx_unlock(
    _In_ struct usched_mtx* mutex)
{
    (void)mutex;
}

void
spinlock_acquire(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

void
spinlock_release(
    _In_ spinlock_t* lock)
{
    (void)lock;
}

gracht_server_t*
__crt_get_module_server(void)
{
    return NULL;
}

int
__crt_get_server_iod(void)
{
    return 5;
}

uuid_t
GetNativeHandle(
    _In_ int descriptor)
{
    CHECK(descriptor == 5);
    return 100;
}

int
write(
        int          fd,
        const void*  data,
        unsigned int length)
{
    (void)data;
    CHECK(fd == 42);
    g_signals++;
    return length;
}
oserr_t
VirtioPciReset(
        VirtioPciTransport_t* t)
{
    CHECK(t->Device != NULL && !t->Closing);
    g_resets++;
    if (g_failReset) {
        return OS_EDEVFAULT;
    }
    g_driverOk = false;
    return OS_EOK;
}
oserr_t
VirtioPciNegotiateFeatures(
        VirtioPciTransport_t* t,
        uint64_t              supported,
        uint64_t              required,
        uint64_t*             out)
{
    (void)t;
    // The real one resets the device first.
    g_driverOk = false;
    *out = supported & g_card.Features;
    return (*out & required) == required ? OS_EOK : OS_ENOTSUPPORTED;
}
oserr_t
VirtioPciFinishInitialization(
        VirtioPciTransport_t* t)
{
    (void)t;
    g_driverOk = true;
    return OS_EOK;
}
oserr_t
VirtioSplitQueueCreate(
        VirtioPciTransport_t* t,
        uint16_t              index,
        uint16_t              size,
        VirtioSplitQueue_t**  out)
{
    (void)t;
    CHECK(!*out);
    *out = index ? &g_txQueue : &g_rxQueue;
    CHECK(!(*out)->Created);
    memset(*out, 0, sizeof(**out));
    // The transport takes the smaller of the two sizes. Both are powers of two.
    (*out)->Size = size < g_card.QueueSize ? size : g_card.QueueSize;
    (*out)->FreeDescriptors = (*out)->Size;
    (*out)->Receive = !index;
    (*out)->Created = true;
    return OS_EOK;
}
oserr_t
VirtioSplitQueueGetStats(
        VirtioSplitQueue_t* q,
        VirtioQueueStats_t* out)
{
    *out = (VirtioQueueStats_t){.QueueSize = q->Size};
    return OS_EOK;
}
oserr_t
VirtioSplitQueueDestroy(
        VirtioSplitQueue_t* q)
{
    CHECK(q->Created && !__QueuedFrames(q) && q->FreeDescriptors == q->Size);
    q->Created = false;
    return OS_EOK;
}

// Write a header and a frame into the first waiting receive chain, through the
// addresses the driver gave to the card. Returns NULL if no chain waits.
static struct TestChain*
__CardWriteReceive(
    _In_ const unsigned char* wire,
    _In_ unsigned             length)
{
    for (unsigned i = 0; i < __TEST_CHAINS; ++i) {
        struct TestChain* receive = &g_rxQueue.Chains[i];
        unsigned          offset = 0;

        if (!receive->Used || receive->Done) {
            continue;
        }
        for (unsigned j = 0; j < receive->Count && offset < length; ++j) {
            unsigned bytes = receive->Buffers[j].Length;
            if (bytes > length - offset) {
                bytes = length - offset;
            }
            memcpy(__DmaPointer(receive->Buffers[j].Address), wire + offset, bytes);
            offset += bytes;
        }
        CHECK(offset == length);
        receive->Done = true;
        receive->Written = length;
        return receive;
    }
    return NULL;
}

// Read a frame out of the chain the driver gave to the card, and check its
// header, length and padding against the packet the client asked to send.
static void
__CardTransmit(
    _In_ const VirtioQueueBuffer_t*          buffers,
    _In_ uint16_t                            count,
    _In_ const struct ctt_netadapter_packet* packet)
{
    VirtioNetHeader_t header = {0};

    g_wireLength = 0;
    for (unsigned i = 0; i < count; ++i) {
        CHECK(g_wireLength + buffers[i].Length <= sizeof(g_wire));
        memcpy(g_wire + g_wireLength, __DmaPointer(buffers[i].Address), buffers[i].Length);
        g_wireLength += buffers[i].Length;
    }

    // The header is zero unless the frame asks for a checksum, which the
    // device then fills from the start and offset in the header.
    if (packet->flags & CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM) {
        header.Flags = VIRTIO_NET_HDR_F_NEEDS_CSUM;
        header.ChecksumStart = packet->checksum_start;
        header.ChecksumOffset = packet->checksum_offset;
    }
    CHECK(!memcmp(g_wire, &header, sizeof(header)));
    CHECK(g_wireLength == 12 + (packet->length < 60 ? 60 : packet->length));
    for (unsigned i = 12 + packet->length; i < g_wireLength; ++i) {
        CHECK(g_wire[i] == 0);
    }

    if (g_card.Loopback) {
        // Cover the standard encoding and the QEMU non-mergeable zero value.
        g_wire[10] = packet->length < 60 ? 0 : 1;
        (void)__CardWriteReceive(g_wire, g_wireLength);
    }
}

oserr_t
VirtioSplitQueuePublish(
        VirtioSplitQueue_t*        q,
        const VirtioQueueBuffer_t* buffers,
        uint16_t                   count,
        void*                      context,
        uint16_t*                  head)
{
    (void)head;
    struct TestChain* chain = NULL;
    CHECK(q != NULL);
    // The Virtio header and the frame are one range, so one descriptor is enough.
    CHECK(q->Created && count == 1);
    for (unsigned i = 0; i < count; ++i) {
        CHECK(buffers[i].Length != 0);
        CHECK(buffers[i].Flags == (q->Receive ? VIRTIO_SPLIT_DESC_F_WRITE : 0));
        CHECK(__IsDeviceMemory(buffers[i].Address, buffers[i].Length));
    }
    if (g_failSubmit) return OS_EBUSY;
    if (q->NotificationFailed) {
        return OS_EDEVFAULT;
    }
    if (count > q->Size) {
        return OS_EINVALPARAMS;
    }
    if (count > q->FreeDescriptors) {
        return OS_EBUSY;
    }
    for (unsigned i = 0; i < __TEST_CHAINS && !chain; ++i) {
        if (!q->Chains[i].Used) {
            chain = &q->Chains[i];
        }
    }
    CHECK(chain);
    *chain = (struct TestChain){.Count = count, .Context = context, .Used = true, .Sequence = q->Published++};
    memcpy(chain->Buffers, buffers, count * sizeof(*buffers));
    if (!q->Receive) {
        CHECK(g_transmitCount != 0);
        chain->Packet = g_transmits++;
        g_transmitCount--;
    }
    q->FreeDescriptors -= count;
    g_submissions++;
    return OS_EOK;
}

// The card sends the frames it is notified about at once. It also writes received
// frames into chains it was not told about, as QEMU reads the ring for each frame.
oserr_t
VirtioSplitQueueNotify(
        VirtioSplitQueue_t* q)
{
    CHECK(q != NULL && q->Created);
    if (q->Announced == q->Published) {
        return OS_EOK;
    }
    CHECK(g_driverOk);
    q->Notifications++;
    if (g_failNotify) {
        q->Announced = q->Published;
        q->NotificationFailed = true;
        return OS_EUNKNOWN;
    }
    for (; q->Announced < q->Published; q->Announced++) {
        for (unsigned i = 0; i < __TEST_CHAINS && !q->Receive; ++i) {
            struct TestChain* chain = &q->Chains[i];
            if (chain->Used && chain->Sequence == q->Announced) {
                __CardTransmit(chain->Buffers, chain->Count, chain->Packet);
                chain->Done = true;
            }
        }
    }
    return OS_EOK;
}
oserr_t
VirtioSplitQueuePoll(
        VirtioSplitQueue_t*      q,
        VirtioQueueCompletion_t* out)
{
    for (unsigned i = 0; i < __TEST_CHAINS; ++i) {
        if (q->Chains[i].Used && q->Chains[i].Done) {
            *out = (VirtioQueueCompletion_t){.Context = q->Chains[i].Context,
                                             .Length = q->Chains[i].Written};
            q->Chains[i].Used = false;
            q->FreeDescriptors += q->Chains[i].Count;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}
oserr_t
VirtioSplitQueueAbort(
        VirtioSplitQueue_t*      q,
        VirtioQueueCompletion_t* out)
{
    for (unsigned i = 0; i < __TEST_CHAINS; ++i) {
        if (q->Chains[i].Used) {
            *out = (VirtioQueueCompletion_t){.Context = q->Chains[i].Context};
            q->Chains[i].Used = false;
            q->FreeDescriptors += q->Chains[i].Count;
            return OS_EOK;
        }
    }
    return OS_ENOENT;
}
oserr_t
SHMGetSGTable(
        OSHandle_t*   h,
        SHMSGTable_t* table,
        int           maximum)
{
    size_t capacity = SHMBufferCapacity(h);
    size_t stride = 4093;

    (void)maximum;
    // Committed SHM does not promise contiguous physical memory.
    // Odd pool boundaries separately exercise packets crossing SG entries.
    table->Count = (capacity + stride - 1) / stride;
    table->Entries = malloc(table->Count * sizeof(*table->Entries));
    CHECK(table->Entries);
    for (int i = 0; i < table->Count; ++i) {
        size_t offset = i * stride;
        size_t length = capacity - offset;
        if (length > stride) {
            length = stride;
        }
        table->Entries[i] = (SHMSG_t){(uintptr_t)SHMBuffer(h) + offset, length};
    }
    return OS_EOK;
}

int
ctt_netadapter_event_fault_single(
        gracht_server_t*                     server,
        gracht_conn_t                        owner,
        const struct ctt_netadapter_session* identity,
        const struct ctt_netadapter_fault*   fault)
{
    (void)server;
    (void)owner;
    (void)identity;
    CHECK(fault->status != OS_EOK);
    g_faults++;
    return 0;
}

int
gracht_server_register_client(
        const struct gracht_message* m)
{
    (void)m;
    return 0;
}
int
ctt_netadapter_get_info_response(
        struct gracht_message*      m,
        oserr_t                     s,
        struct ctt_netadapter_info* i)
{
    (void)m;
    reply.Status = s;
    reply.Info = *i;
    return 0;
}
int
ctt_netadapter_open_response(
        struct gracht_message*         m,
        oserr_t                        s,
        struct ctt_netadapter_session* session,
        uint64_t                       f,
        struct ctt_netadapter_link*    link)
{
    (void)m;
    reply.Status = s;
    reply.Session = *session;
    if (s == OS_EOK) {
        g_identity = *session;
    }
    reply.Value = f;
    reply.Link = *link;
    return 0;
}
#define STATUS_RESPONSE(name)                                                                      \
    int ctt_netadapter_##name##_response(struct gracht_message* m, oserr_t s)                      \
    {                                                                                              \
        (void)m;                                                                                   \
        reply.Status = s;                                                                          \
        return 0;                                                                                  \
    }
STATUS_RESPONSE(
        close)
STATUS_RESPONSE(
        start)
int
ctt_netadapter_get_counters_response(
        struct gracht_message*          m,
        oserr_t                         s,
        struct ctt_netadapter_counters* c)
{
    (void)m;
    reply.Status = s;
    reply.Counters = *c;
    return 0;
}
static NetAdapterEvent_t*
Event(
        gracht_server_t*                      server,
        gracht_conn_t                         owner,
        const struct ctt_netadapter_session*  s,
        const struct ctt_netadapter_progress* p,
        uint8_t                               op)
{
    (void)server;
    CHECK(owner == message.client && eventCount < 128);
    g_progress = *p;
    NetAdapterEvent_t* e = &events[eventCount++];
    *e = (NetAdapterEvent_t){.Session = *s, .Progress = *p, .Operation = op};
    return e;
}
int
ctt_netadapter_event_batch_admitted_single(
        gracht_server_t*                       server,
        gracht_conn_t                          owner,
        const struct ctt_netadapter_session*   s,
        uint64_t                               id,
        oserr_t                                status,
        const struct ctt_netadapter_admission* records,
        uint32_t                               count,
        const struct ctt_netadapter_progress*  p)
{
    if (g_dropAdmission) {
        g_dropAdmission = false;
        return -1;
    }
    NetAdapterEvent_t* e = Event(server, owner, s, p, OP(EVENT_BATCH_ADMITTED));
    e->Id = id;
    e->Status = status;
    e->Count = count;
    if (count) {
        memcpy(e->Admissions, records, count * sizeof(*records));
    }
    return 0;
}
int
ctt_netadapter_event_completions_single(
        gracht_server_t*                        server,
        gracht_conn_t                           owner,
        const struct ctt_netadapter_session*    s,
        uint64_t                                id,
        const struct ctt_netadapter_completion* records,
        uint32_t                                count,
        const struct ctt_netadapter_progress*   p)
{
    if (g_dropEvents && !id) {
        return -1;
    }
    NetAdapterEvent_t* e = Event(server, owner, s, p, OP(EVENT_COMPLETIONS));
    e->Id = id;
    e->Count = count;
    memcpy(e->Completions, records, count * sizeof(*records));
    return 0;
}
int
ctt_netadapter_event_drain_end_single(
        gracht_server_t*                      server,
        gracht_conn_t                         owner,
        const struct ctt_netadapter_session*  s,
        uint64_t                              id,
        oserr_t                               status,
        uint64_t                              after,
        uint64_t                              through,
        uint32_t                              count,
        uint64_t                              highest,
        const struct ctt_netadapter_link*     link,
        oserr_t                               fault,
        const struct ctt_netadapter_progress* p)
{
    NetAdapterEvent_t* e = Event(server, owner, s, p, OP(EVENT_DRAIN_END));
    e->Id = id;
    e->Status = status;
    e->After = after;
    e->Through = through;
    e->Count = count;
    e->Highest = highest;
    e->Link = *link;
    e->Fault = fault;
    return 0;
}
int
ctt_netadapter_event_ack_progress_single(
        gracht_server_t*                      server,
        gracht_conn_t                         owner,
        const struct ctt_netadapter_session*  s,
        const struct ctt_netadapter_ack*      ack,
        oserr_t                               status,
        const struct ctt_netadapter_progress* p)
{
    NetAdapterEvent_t* e = Event(server, owner, s, p, OP(EVENT_ACK_PROGRESS));
    e->Ack = *ack;
    e->Status = status;
    return 0;
}

/**
 * Driver access. These functions, the __TestDriver cases below them and the
 * stand-ins for interrupt.c above are the only places that use the structures
 * and functions of the driver and of the common code.
 */

// Create the device as main.c does. After a failure g_device keeps what is left
// of it, for a destroy.
static oserr_t
__DriverSetup(void)
{
    BusDevice_t* busDevice = calloc(1, sizeof(*busDevice));

    CHECK(busDevice != NULL && g_device == NULL);
    busDevice->Base.Id = NETADAPTER_FAKE_DEVICE;
    g_device = calloc(1, sizeof(*g_device));
    CHECK(g_device != NULL);
    return VirtioNetDeviceCreate(g_device, busDevice);
}

static bool
__DriverCreate(void)
{
    return __DriverSetup() == OS_EOK;
}

static oserr_t
__DriverDestroy(void)
{
    oserr_t status = VirtioNetDeviceDestroy(g_device);

    if (status == OS_EOK) {
        CHECK(g_device->Adapter.Common == NULL && g_device->EventDescriptor == -1);
        CHECK(g_device->Transport.Device == NULL && g_device->Transport.DmaContext == NULL);
        free(g_device->BusDevice);
        free(g_device);
        g_device = NULL;
    }
    return status;
}

static void
__DriverPoll(void)
{
    EthernetPoll(&g_device->Adapter);
}

// Read the link of the card again, as main.c does after the configuration interrupt.
static void
__DriverReadLink(void)
{
    CHECK(EthernetReadConfiguration(&g_device->Adapter) == OS_EOK);
}

// Stop the device the way a close does, and send the results that this gives. The
// session stays, so a case can look at them.
static oserr_t
__DriverStop(void)
{
    uint64_t before = g_device->Adapter.Common->Session.Progress.highest_completion_sequence;
    oserr_t  status = EthernetQueuesReset(&g_device->Adapter);

    if (status == OS_EOK) {
        EthernetPushCompletions(&g_device->Adapter, before);
    }
    return status;
}

// Whether the driver has asked for another pass over its queues. main.c takes
// the request when it handles the event.
static bool
__DriverTakePass(void)
{
    return atomic_exchange(&g_device->InterruptResource.PendingStatus, 0) == VIRTIO_ISR_QUEUE_INTERRUPT;
}

// Set what the common code thinks of the session, to reach the checks of the driver
// that the common code stands in front of.
static enum EthernetState
__DriverSetState(
    _In_ enum EthernetState state)
{
    enum EthernetState previous = g_device->Adapter.Common->Session.State;

    g_device->Adapter.Common->Session.State = state;
    return previous;
}

// A close must not need memory, so the open has to make room for its record.
static bool
__DriverHasCloseRoom(void)
{
    return g_device->Adapter.Common->ClosedCount < g_device->Adapter.Common->ClosedCapacity;
}

static size_t
__DriverCloseRecords(void)
{
    return g_device->Adapter.Common->ClosedCount;
}

// A destroy that failed must leave the tables of the alias check in place. The
// other resources are counted by the models.
static bool
__DriverMemoryKept(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        const EthernetPool_t* pool = &g_device->Adapter.Common->Session.Pools[i];
        if (!pool->Mapped || pool->AliasGeometry.Entries == NULL) {
            return false;
        }
    }
    return true;
}

static bool
__AdapterExists(void)
{
    ctt_netadapter_get_info_invocation(&message, NETADAPTER_FAKE_DEVICE, 0);
    CHECK(reply.Status == OS_EOK || reply.Status == OS_ENOENT);
    return reply.Status == OS_EOK;
}

/**
 * A creation can fail before the device was reached, before the adapter is
 * registered and after that. The teardown must release what there is, and must
 * not reset a device it cannot reach.
 */
static void
__TestDriverFailedCreate(void)
{
    unsigned resets = g_resets;
    unsigned interrupts = g_interruptTeardowns;
    unsigned transports = g_transportTeardowns;

    // Nothing was set up, so there is nothing to stop.
    g_failTransport = true;
    g_failReset = true;
    CHECK(__DriverSetup() == OS_ENOTSUPPORTED && !__AdapterExists());
    CHECK(__DriverDestroy() == OS_EOK && g_resets == resets);
    g_failTransport = false;
    g_failReset = false;

    // Without an interrupt the adapter is never registered. The device was
    // reached, so it is reset, and the transport is released.
    g_failInterrupt = true;
    CHECK(__DriverSetup() == OS_EUNKNOWN && !__AdapterExists());
    CHECK(__DriverDestroy() == OS_EOK);
    CHECK(g_resets == resets + 1 && g_transportTeardowns == transports + 1);

    // A teardown can already have entered transport cleanup. A retry must not
    // reset through register regions that may have been released.
    g_dmaFailClose = 1;
    CHECK(__DriverSetup() == OS_EUNKNOWN);
    CHECK(__DriverDestroy() == OS_EUNKNOWN && g_device->Transport.Closing);
    CHECK(g_resets == resets + 2);
    g_dmaFailClose = 0;
    g_failReset = true;
    CHECK(__DriverDestroy() == OS_EOK && g_resets == resets + 2);
    g_failReset = false;
    g_failInterrupt = false;

    // The first read of the link comes after the registration.
    g_failLink = true;
    CHECK(__DriverSetup() == OS_EDEVFAULT);
    CHECK(__DriverDestroy() == OS_EOK && !__AdapterExists());
    CHECK(g_interruptTeardowns == interrupts + 1 && g_transportTeardowns == transports + 4);
    g_failLink = false;
}

/**
 * A client without netd. It sends one packet per batch, reads the events and
 * acknowledges each result, so a case can look at one packet at a time.
 */
struct TestPool {
    OSHandle_t                 Memory;
    SHMTransfer_t              Transfer;
    struct ctt_netadapter_pool Description;
};

struct TestClient {
    struct ctt_netadapter_info    Info;
    struct ctt_netadapter_session Session;
    // Pool 0 is for TX and pool 1 for RX.
    struct TestPool               Pools[2];
    uint32_t                      DataOffset;
    uint64_t                      Batch;
    uint64_t                      Sequence;
    uint64_t                      Drain;
};

static struct ctt_netadapter_ack
__ClientAck(void)
{
    return (struct ctt_netadapter_ack){
        g_progress.consumed_batch_id, g_progress.highest_completion_sequence};
}

static void
__ClientGetInfo(
    _InOut_ struct TestClient* client)
{
    ctt_netadapter_get_info_invocation(&message, NETADAPTER_FAKE_DEVICE, 0);
    CHECK(reply.Status == OS_EOK);
    client->Info = reply.Info;
}

static void
__ClientCreatePools(
    _InOut_ struct TestClient* client,
    _In_    uint32_t           transmitSlots,
    _In_    uint32_t           receiveSlots,
    _In_    uint32_t           slotSize)
{
    for (unsigned i = 0; i < 2; ++i) {
        struct TestPool* pool = &client->Pools[i];
        uint32_t         slotCount = i == 0 ? transmitSlots : receiveSlots;
        size_t           bytes = (size_t)slotCount * slotSize;

        CHECK(SHMCreate(&(SHM_t){.Flags = SHM_COMMIT | SHM_CLEAN, .Access = 3, .Size = bytes},
                        &pool->Memory) == OS_EOK);
        CHECK(__SHMTransferCreate(pool->Memory.ID, 0, bytes,
                                  GrantTokenScopeRead | GrantTokenScopeWrite,
                                  &pool->Transfer) == OS_EOK);
        pool->Description = (struct ctt_netadapter_pool){
            .slot_size = slotSize,
            .slot_count = slotCount
        };
        CHECK(__ToSysSHMTransfer(&pool->Transfer, &pool->Description.buffer) == OS_EOK);
    }
}

// The grant token holds its own reference on the memory, so it must be revoked
// before the memory can go away.
static void
__ClientFreePools(
    _InOut_ struct TestClient* client)
{
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(OSGrantTokenRevoke(client->Pools[i].Transfer.Token.ControlHandleID) == OS_EOK);
        CHECK(SHMRelease(&client->Pools[i].Memory) == OS_EOK);
    }
}

static oserr_t
__ClientOpenWith(
    _InOut_ struct TestClient*                client,
    _In_    uint64_t                          features,
    _In_    const struct ctt_netadapter_pool* transmitPool,
    _In_    const struct ctt_netadapter_pool* receivePool)
{
    ctt_netadapter_open_invocation(
        &message, NETADAPTER_FAKE_DEVICE, 0, features, 1500,
        CTT_NETADAPTER_RX_FILTER_UNICAST | CTT_NETADAPTER_RX_FILTER_BROADCAST,
        transmitPool, receivePool);
    if (reply.Status == OS_EOK) {
        CHECK(reply.Value == features);
        client->Session = g_identity;
        g_progress = (struct ctt_netadapter_progress){0};
    }
    return reply.Status;
}

// Open a session with the pools of the client. A new session starts to count again.
static oserr_t
__ClientOpen(
    _InOut_ struct TestClient* client,
    _In_    uint64_t           features)
{
    client->Batch = client->Drain = 0;
    return __ClientOpenWith(client, features, &client->Pools[0].Description, &client->Pools[1].Description);
}

static oserr_t
__ClientStart(
    _In_ struct TestClient* client)
{
    ctt_netadapter_start_invocation(&message, &client->Session);
    return reply.Status;
}

static oserr_t
__ClientClose(
    _In_ struct TestClient* client)
{
    ctt_netadapter_close_invocation(&message, &client->Session);
    return reply.Status;
}

// Create the device and the pools of a client that has no session yet.
static void
__ClientCreate(
    _Out_ struct TestClient* client,
    _In_  uint32_t           transmitSlots,
    _In_  uint32_t           receiveSlots,
    _In_  uint32_t           slotSize)
{
    *client = (struct TestClient){0};
    message.client = 3;
    CHECK(__DriverCreate());
    __ClientGetInfo(client);
    client->DataOffset = client->Info.required_headroom;
    __ClientCreatePools(client, transmitSlots, receiveSlots, slotSize);
}

// Create the device and bring a client up to an open session.
static void
__ClientSetupPools(
    _Out_ struct TestClient* client,
    _In_  uint64_t           features,
    _In_  uint32_t           transmitSlots,
    _In_  uint32_t           receiveSlots,
    _In_  uint32_t           slotSize)
{
    __ClientCreate(client, transmitSlots, receiveSlots, slotSize);
    CHECK(__ClientOpen(client, features) == OS_EOK);
}

static void
__ClientSetup(
    _Out_ struct TestClient* client,
    _In_  uint64_t           features,
    _In_  uint32_t           slotCount,
    _In_  uint32_t           slotSize)
{
    __ClientSetupPools(client, features, slotCount, slotCount, slotSize);
}

// Destroy the device and the pools of a client that has no session.
static void
__ClientDestroy(
    _InOut_ struct TestClient* client)
{
    CHECK(__DriverDestroy() == OS_EOK);
    __ClientFreePools(client);
}

static void
__ClientTeardown(
    _InOut_ struct TestClient* client)
{
    CHECK(__ClientClose(client) == OS_EOK);
    eventCount = 0;
    __ClientDestroy(client);
}

static unsigned char*
__ClientFrame(
    _In_ struct TestClient*            client,
    _In_ enum ctt_netadapter_direction direction,
    _In_ uint32_t                      slot)
{
    struct TestPool* pool = &client->Pools[direction - 1];
    return (unsigned char*)SHMBuffer(&pool->Memory) + (size_t)slot * pool->Description.slot_size +
           client->DataOffset;
}

static struct ctt_netadapter_packet
__ClientPacket(
    _InOut_ struct TestClient*            client,
    _In_    enum ctt_netadapter_direction direction,
    _In_    uint32_t                      slot,
    _In_    uint32_t                      length)
{
    return (struct ctt_netadapter_packet){
        .id = {
            .slot_id = slot,
            .submission_sequence = ++client->Sequence
        },
        .data_offset = client->DataOffset,
        .length = length
    };
}

// Send a batch of one packet and return the admission of the packet.
static oserr_t
__ClientSubmit(
    _InOut_ struct TestClient*                  client,
    _In_    enum ctt_netadapter_direction       direction,
    _In_    const struct ctt_netadapter_packet* packet)
{
    struct ctt_netadapter_ack ack = __ClientAck();

    CHECK(eventCount == 0);
    if (direction == CTT_NETADAPTER_DIRECTION_TX) {
        g_transmits = packet;
        g_transmitCount = 1;
        ctt_netadapter_submit_tx_batch_invocation(
            &message, &client->Session, client->Batch + 1, &ack, packet, 1);
        g_transmitCount = 0;
    } else {
        ctt_netadapter_post_rx_batch_invocation(
            &message, &client->Session, client->Batch + 1, &ack, packet, 1);
    }
    CHECK(__QueuesAnnounced());
    CHECK(eventCount == 1 && events[0].Operation == OP(EVENT_BATCH_ADMITTED));
    CHECK(events[0].Status == OS_EOK && events[0].Id == client->Batch + 1 && events[0].Count == 1);
    CHECK(events[0].Admissions[0].id.submission_sequence == packet->id.submission_sequence);
    client->Batch++;
    eventCount = 0;
    return events[0].Admissions[0].status;
}

// Send a batch of several packets from consecutive slots, starting with the given
// one. Every packet must get the same admission, which is returned.
static oserr_t
__ClientSubmitSlots(
    _InOut_ struct TestClient*            client,
    _In_    enum ctt_netadapter_direction direction,
    _In_    uint32_t                      slot,
    _In_    uint32_t                      count)
{
    struct ctt_netadapter_ack    ack = __ClientAck();
    struct ctt_netadapter_packet packets[ETHERNET_BATCH];

    CHECK(eventCount == 0 && count != 0 && count <= ETHERNET_BATCH);
    for (uint32_t i = 0; i < count; ++i) {
        packets[i] = __ClientPacket(
            client, direction, slot + i, direction == CTT_NETADAPTER_DIRECTION_TX ? 64 : ETHERNET_FRAME_SIZE);
    }
    if (direction == CTT_NETADAPTER_DIRECTION_TX) {
        g_transmits = packets;
        g_transmitCount = count;
        ctt_netadapter_submit_tx_batch_invocation(
            &message, &client->Session, client->Batch + 1, &ack, packets, count);
        g_transmitCount = 0;
    } else {
        ctt_netadapter_post_rx_batch_invocation(
            &message, &client->Session, client->Batch + 1, &ack, packets, count);
    }
    CHECK(eventCount == 1 && events[0].Operation == OP(EVENT_BATCH_ADMITTED));
    CHECK(events[0].Status == OS_EOK && events[0].Count == count);
    for (uint32_t i = 1; i < count; ++i) {
        CHECK(events[0].Admissions[i].status == events[0].Admissions[0].status);
    }
    client->Batch++;
    eventCount = 0;
    return events[0].Admissions[0].status;
}

static oserr_t
__ClientPostReceive(
    _InOut_ struct TestClient* client,
    _In_    uint32_t           slot)
{
    struct ctt_netadapter_packet packet = __ClientPacket(
        client, CTT_NETADAPTER_DIRECTION_RX, slot, ETHERNET_FRAME_SIZE);
    return __ClientSubmit(client, CTT_NETADAPTER_DIRECTION_RX, &packet);
}

// Take the results out of the events that arrived, and acknowledge them.
static unsigned
__ClientTakeResults(
    _InOut_ struct TestClient*               client,
    _Out_   struct ctt_netadapter_completion records[ETHERNET_SLOTS])
{
    struct ctt_netadapter_ack ack = __ClientAck();
    unsigned                  count = 0;

    for (unsigned i = 0; i < eventCount; ++i) {
        CHECK(events[i].Operation == OP(EVENT_COMPLETIONS));
        CHECK(count + events[i].Count <= ETHERNET_SLOTS);
        memcpy(&records[count], events[i].Completions, events[i].Count * sizeof(records[0]));
        count += events[i].Count;
    }

    eventCount = 0;
    ctt_netadapter_acknowledge_invocation(&message, &client->Session, &ack);
    CHECK(eventCount == 1 && events[0].Operation == OP(EVENT_ACK_PROGRESS) && events[0].Status == OS_EOK);
    CHECK(g_progress.retired_completion_sequence == g_progress.highest_completion_sequence);
    CHECK(g_progress.retired_batch_id == g_progress.consumed_batch_id);
    eventCount = 0;
    return count;
}

// Let the driver look at its queues and return its only new result.
static struct ctt_netadapter_completion
__ClientTakeOne(
    _InOut_ struct TestClient* client)
{
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];

    CHECK(eventCount == 0);
    __DriverPoll();
    CHECK(__ClientTakeResults(client, records) == 1);
    return records[0];
}

// Poll the driver the way netd does, without results that are missing. Returns the
// end of the drain.
static NetAdapterEvent_t
__ClientDrain(
    _InOut_ struct TestClient* client)
{
    struct ctt_netadapter_ack ack = __ClientAck();

    CHECK(eventCount == 0);
    ctt_netadapter_drain_invocation(
        &message, &client->Session, ++client->Drain, ack.through_completion_sequence, ETHERNET_BATCH, &ack);
    CHECK(eventCount == 1 && events[0].Operation == OP(EVENT_DRAIN_END));
    CHECK(events[0].Status == OS_EOK && events[0].Id == client->Drain && events[0].Count == 0);
    eventCount = 0;
    return events[0];
}

// Let the card receive one frame. Returns the chain it was written to.
static struct TestChain*
__CardReceive(
    _In_ VirtioNetHeader_t    header,
    _In_ const unsigned char* frame,
    _In_ unsigned             length)
{
    unsigned char     wire[sizeof(header) + ETHERNET_FRAME_SIZE];
    struct TestChain* chain;

    CHECK(length <= ETHERNET_FRAME_SIZE);
    memcpy(wire, &header, sizeof(header));
    memcpy(wire + sizeof(header), frame, length);
    chain = __CardWriteReceive(wire, sizeof(header) + length);
    CHECK(chain != NULL);
    return chain;
}

// Post receive slots of an open session and start it.
static void
__ClientStartReceiving(
    _InOut_ struct TestClient* client,
    _In_    uint32_t           receiveSlots)
{
    for (uint32_t slot = 0; slot < receiveSlots; ++slot) {
        CHECK(__ClientPostReceive(client, slot) == OS_EOK);
    }
    CHECK(__ClientStart(client) == OS_EOK);
}

static bool
__SessionExists(
    _In_ const struct ctt_netadapter_session* session)
{
    ctt_netadapter_get_counters_invocation(&message, session);
    CHECK(reply.Status == OS_EOK || reply.Status == OS_ENOENT);
    return reply.Status == OS_EOK;
}

/**
 * A destroy whose reset fails must leave every resource in place, because the
 * card may still use it. The next attempt releases all of them.
 */
static void
__TestFailedDestroy(void)
{
    struct TestClient client;
    unsigned int      live = g_netShm.Live;
    unsigned int      maps = g_dmaLiveMappings;
    unsigned int      buffers = g_dmaLiveBuffers;
    unsigned int      interrupts = g_interruptTeardowns;
    unsigned int      transports = g_transportTeardowns;
    unsigned int      attached;
    unsigned int      allocated;

    __ClientSetup(&client, 0, 2, 4096);
    CHECK(g_dmaLiveMappings == maps + 4);
    attached = g_netShm.Live;
    allocated = g_dmaLiveBuffers;

    g_failReset = true;
    CHECK(__DriverDestroy() == OS_EDEVFAULT);
    CHECK(g_rxQueue.Created && g_txQueue.Created);
    CHECK(g_netShm.Live == attached && g_dmaLiveMappings == maps + 4 && g_dmaLiveBuffers == allocated);
    CHECK(g_interruptTeardowns == interrupts && g_transportTeardowns == transports);
    CHECK(__DriverMemoryKept());

    // Clients must not find the adapter any more, although it is still there.
    CHECK(!__AdapterExists() && !__SessionExists(&client.Session));

    g_failReset = false;
    CHECK(__DriverDestroy() == OS_EOK);
    CHECK(!g_rxQueue.Created && !g_txQueue.Created);
    CHECK(g_interruptTeardowns == interrupts + 1);
    CHECK(g_transportTeardowns == transports + 1);
    __ClientFreePools(&client);
    CHECK(g_netShm.Live == live && g_dmaLiveMappings == maps && g_dmaLiveBuffers == buffers);
}

static void
__TestDmaFailures(void)
{
    struct TestClient                client;
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];
    struct ctt_netadapter_pool*      transmit = &client.Pools[0].Description;
    struct ctt_netadapter_pool*      receive = &client.Pools[1].Description;
    struct ctt_netadapter_pool       invalid;
    struct ctt_netadapter_session    session;
    unsigned                         maps = g_dmaLiveMappings;
    unsigned                         buffers = g_dmaLiveBuffers;
    unsigned                         live = g_netShm.Live;
    unsigned                         faults = g_faults;

    __ClientCreate(&client, 2, 2, 4096);
    invalid = *receive;
    invalid.buffer.token.scope = GrantTokenScopeRead;
    CHECK(__ClientOpenWith(&client, 0, transmit, &invalid) == OS_EPERMISSIONS);
    invalid = *receive;
    invalid.buffer.relative_offset = 8192;
    CHECK(__ClientOpenWith(&client, 0, transmit, &invalid) == OS_EINVALPARAMS);
    CHECK(g_dmaLiveMappings == maps && !g_rxQueue.Created);

    // The second slot of the receive pool cannot be mapped, and nothing can be unmapped
    // again. There is no session then. The mappings that are left are released before
    // anything else can happen.
    g_dmaFailMap = 4;
    g_dmaFailUnmap = 1;
    CHECK(__ClientOpen(&client, 0) == OS_EOOM && !__SessionExists(&client.Session));
    CHECK(g_dmaLiveMappings == maps + 3);
    CHECK(__ClientOpen(&client, 0) != OS_EOK && g_dmaLiveMappings == maps + 3);
    g_dmaFailUnmap = 0;
    CHECK(__ClientOpen(&client, 0) == OS_EOK && g_dmaLiveMappings == maps + 4);

    // A repeat gets the same session, but not with another buffer.
    session = client.Session;
    invalid = *receive;
    invalid.buffer.token.secret0 ^= 1;
    CHECK(__ClientOpenWith(&client, 0, transmit, &invalid) == OS_EINVALPARAMS);
    CHECK(__ClientOpen(&client, 0) == OS_EOK && client.Session.id == session.id);
    CHECK(g_dmaLiveMappings == maps + 4);

    // A frame may start anywhere in its slot. A transfer that cannot begin
    // leaves the slot free for the next packet.
    client.DataOffset = client.Info.required_headroom + 17;
    g_dmaFailBegin = 1;
    CHECK(__ClientPostReceive(&client, 0) == OS_EUNKNOWN && __QueuedFrames(&g_rxQueue) == 0);
    g_dmaFailBegin = 0;

    // A failed rollback has no used-ring entry to find later. The packet stays
    // accepted and the session faults. The stop cancels the packet, also when the
    // transfer still cannot be ended. The pool stays mapped until it can.
    g_failSubmit = true;
    g_dmaFailEnd = 1;
    CHECK(__ClientPostReceive(&client, 0) == OS_EOK);
    CHECK(g_faults == faults + 1 && __QueuedFrames(&g_rxQueue) == 0);
    g_failSubmit = false;
    CHECK(__DriverStop() == OS_EOK);
    CHECK(__ClientTakeResults(&client, records) == 1);
    CHECK(records[0].status == CTT_NETADAPTER_COMPLETION_STATUS_CANCELLED);
    CHECK(records[0].direction == CTT_NETADAPTER_DIRECTION_RX && records[0].id.slot_id == 0);
    CHECK(__ClientClose(&client) != OS_EOK && __SessionExists(&client.Session));
    CHECK(g_dmaLiveMappings == maps + 2 && g_faults == faults + 1);
    g_dmaFailEnd = 0;
    CHECK(__ClientClose(&client) == OS_EOK && g_dmaLiveMappings == maps);

    // A pool whose release failed keeps its session, and the next close releases the
    // rest. A closed endpoint cannot open again, so the session is another client's.
    message.client = 4;
    CHECK(__ClientOpen(&client, 0) == OS_EOK && __ClientPostReceive(&client, 0) == OS_EOK);
    g_dmaFailUnmap = 1;
    CHECK(__ClientClose(&client) != OS_EOK && g_dmaLiveMappings == maps + 4);
    CHECK(__ClientStart(&client) == OS_EBUSY && !g_rxQueue.Created);
    g_dmaFailUnmap = 0;
    __ClientTeardown(&client);
    CHECK(g_dmaLiveMappings == maps && g_dmaLiveBuffers == buffers && g_netShm.Live == live);
}

static void
__TestCloseHistory(
        void)
{
    struct TestClient             client = {0};
    struct ctt_netadapter_session oldest;
    size_t                        before = __DriverCloseRecords();

    __ClientCreatePools(&client, 2, 2, 4096);
    for (unsigned cycle = 0; cycle < 64; ++cycle) {
        uint64_t id;

        message.client = 100 + cycle;
        CHECK(__ClientOpen(&client, 0) == OS_EOK && __SessionExists(&client.Session));
        CHECK(__DriverHasCloseRoom());
        id = client.Session.id;
        if (!cycle) {
            oldest = client.Session;
        }
        CHECK(__ClientOpen(&client, 0) == OS_EOK && client.Session.id == id);
        CHECK(__ClientClose(&client) == OS_EOK && !__SessionExists(&client.Session));
        CHECK(__ClientClose(&client) == OS_EOK);
        CHECK(__ClientOpen(&client, 0) == OS_ENOENT && !__SessionExists(&client.Session));
        CHECK(__DriverCloseRecords() == before + cycle + 1);
    }
    message.client = 100;
    ctt_netadapter_close_invocation(&message, &oldest);
    CHECK(reply.Status == OS_EOK);
    CHECK(__ClientOpen(&client, 0) == OS_ENOENT);
    message.client = 200;
    ctt_netadapter_close_invocation(&message, &oldest);
    CHECK(reply.Status == OS_ENOENT);
    __ClientFreePools(&client);
}

/**
 * The device is notified once for each batch, once for all slots that a poll put
 * back into the receive queue, and once after the start for the slots that were
 * posted before. It is never notified before the start.
 */
static void
__TestNotifications(void)
{
    const VirtioNetHeader_t          header = {.NumBuffers = 1};
    const unsigned char              other[60] = {0x22, 0x22, 0x22, 0x22, 0x22, 0x22};
    const unsigned char              broadcast[60] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    struct TestClient                client;
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];

    __ClientSetup(&client, 0, 8, 2048);
    CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_RX, 0, 2) == OS_EOK);
    CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_RX, 2, 2) == OS_EOK);
    CHECK(__QueuedFrames(&g_rxQueue) == 4 && g_rxQueue.Notifications == 0);
    CHECK(__ClientStart(&client) == OS_EOK);
    CHECK(g_rxQueue.Notifications == 1 && g_rxQueue.Announced == 4);

    // One for each batch, in the queue of its direction.
    CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_RX, 4, 4) == OS_EOK);
    CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_TX, 0, 5) == OS_EOK);
    CHECK(g_txQueue.Notifications == 1 && g_txQueue.Announced == 5);
    CHECK(g_rxQueue.Notifications == 2 && g_rxQueue.Announced == 8);

    // A batch without an accepted packet leaves nothing to tell.
    client.DataOffset = 0;
    CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_TX, 5, 3) == OS_EINVALPARAMS);
    client.DataOffset = client.Info.required_headroom;
    CHECK(g_txQueue.Notifications == 1);

    // Three frames to another address. Their slots go back into the queue. The
    // sent frames only get their results.
    for (unsigned i = 0; i < 3; ++i) {
        __CardReceive(header, other, sizeof(other));
    }
    __CardReceive(header, broadcast, sizeof(broadcast));
    __DriverPoll();
    CHECK(__ClientTakeResults(&client, records) == 5 + 1);
    CHECK(g_rxQueue.Notifications == 3 && g_txQueue.Notifications == 1);
    CHECK(__QueuedFrames(&g_rxQueue) == 7 && g_rxQueue.Announced == 8 + 3);

    // A poll that puts nothing back.
    __DriverPoll();
    CHECK(eventCount == 0 && g_rxQueue.Notifications == 3);
    __ClientTeardown(&client);
}

/**
 * A failed notification can still have reached the device. The packets stay
 * accepted, the session faults once, and the stop cancels the packets.
 */
static void
__TestFailedNotifications(void)
{
    const VirtioNetHeader_t          header = {.NumBuffers = 1};
    const unsigned char              other[60] = {0x22, 0x22, 0x22, 0x22, 0x22, 0x22};
    struct TestClient                client;
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];
    unsigned                         faults = g_faults;
    unsigned                         errors = g_errorLines;

    // Batches of both directions, and the slots that a poll put back. A session that
    // faulted cannot run again, so each round has a new one.
    for (unsigned i = 0; i < 3; ++i) {
        __ClientSetup(&client, 0, 8, 2048);
        __ClientStartReceiving(&client, 4);
        g_failNotify = true;
        if (i == 0) {
            CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_TX, 0, 3) == OS_EOK);
        } else if (i == 1) {
            CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_RX, 4, 3) == OS_EOK);
        } else {
            __CardReceive(header, other, sizeof(other));
            __DriverPoll();
            CHECK(eventCount == 0);
        }
        CHECK(g_faults == faults + i + 1);
        CHECK(g_errorLines == errors + i + 1);

        // The next batch is refused, and the failure is not reported again.
        CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_TX, 4, 1) == OS_EDEVFAULT);
        g_failNotify = false;
        CHECK(g_faults == faults + i + 1 && g_errorLines == errors + i + 1);
        CHECK(__QueuedFrames(&g_rxQueue) + __QueuedFrames(&g_txQueue) == (i == 2 ? 4 : 7));
        CHECK(__DriverStop() == OS_EOK);
        CHECK(__ClientTakeResults(&client, records) == (i == 2 ? 4 : 7));
        CHECK(records[0].status == CTT_NETADAPTER_COMPLETION_STATUS_CANCELLED);
        __ClientTeardown(&client);
    }

    // The notification after the start.
    __ClientSetup(&client, 0, 8, 2048);
    CHECK(__ClientSubmitSlots(&client, CTT_NETADAPTER_DIRECTION_RX, 0, 4) == OS_EOK);
    g_failNotify = true;
    CHECK(__ClientStart(&client) == OS_EUNKNOWN);
    g_failNotify = false;
    CHECK(g_faults == faults + 4 && g_errorLines == errors + 4);
    CHECK(__QueuedFrames(&g_rxQueue) == 4);
    __ClientTeardown(&client);
}

// Descriptors that the driver uses for one full-size frame.
#define __DESCRIPTORS_PER_FRAME 1

/**
 * The driver writes the Virtio header in front of the frame and the padding
 * behind it, into the slot of the client. All of the slot holds old bytes here,
 * so any byte that the driver does not write reaches the wire. The model gives
 * the card a copy of the range that was handed over, like a bounce buffer, so a
 * range that is too short shows as well.
 */
static void
__TestTransmitSlots(void)
{
    const uint32_t               slotSize = 2048;
    const uint32_t               lengths[] = {ETHERNET_FRAME_SIZE, 14, 42, 59, 60, 61};
    struct TestClient            client;
    struct ctt_netadapter_packet packet;
    struct ctt_netadapter_completion record;
    unsigned char*               frame;
    unsigned char*               slotBytes;
    unsigned char                old[2048];

    __ClientSetup(&client, 0, 4, slotSize);
    CHECK(client.Info.required_headroom == sizeof(VirtioNetHeader_t));
    CHECK(client.Info.required_tailroom == 0 && client.Info.buffer_alignment == 1);
    __ClientStartReceiving(&client, 4);
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        uint32_t length = lengths[i];
        uint32_t used = length < 60 ? 60 : length;

        // The headroom is the smallest offset. A frame can start further back too.
        client.DataOffset = client.Info.required_headroom + (i % 2) * 17;
        frame = __ClientFrame(&client, CTT_NETADAPTER_DIRECTION_TX, 1);
        slotBytes = frame - client.DataOffset;
        memset(slotBytes, 0xa5, slotSize);
        for (uint32_t j = 0; j < length; ++j) {
            frame[j] = (unsigned char)(j * 7 + i + 1);
        }
        memcpy(old, slotBytes, slotSize);

        packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 1, length);
        CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EOK);
        CHECK(!memcmp(g_wire + sizeof(VirtioNetHeader_t), old + client.DataOffset, length));
        record = __ClientTakeOne(&client);
        CHECK(record.status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS && record.length == length);

        // The frame and the bytes outside of the header and the padding are unchanged.
        CHECK(!memcmp(frame, old + client.DataOffset, length));
        CHECK(!memcmp(slotBytes, old, client.DataOffset - sizeof(VirtioNetHeader_t)));
        CHECK(!memcmp(frame + used, old + client.DataOffset + used, slotSize - client.DataOffset - used));
    }

    // Without room for the header in front of it a packet is refused, and the
    // slot in front of it is not touched.
    slotBytes = __ClientFrame(&client, CTT_NETADAPTER_DIRECTION_TX, 1) - client.DataOffset;
    memset(slotBytes - 16, 0xa5, slotSize + 32);
    client.DataOffset = client.Info.required_headroom - 1;
    packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 1, 64);
    CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EINVALPARAMS);
    for (int i = 1; i <= 16; ++i) {
        CHECK(slotBytes[-i] == 0xa5);
    }

    // The padding of a short frame must fit behind it, and not reach into the
    // next slot.
    client.DataOffset = slotSize - 59;
    packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 1, 14);
    CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EINVALPARAMS);
    for (unsigned i = 0; i < 16; ++i) {
        CHECK(slotBytes[slotSize + i] == 0xa5);
    }
    client.DataOffset = slotSize - 60;
    packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 0, 14);
    CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EOK);
    CHECK(__ClientTakeOne(&client).status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS);
    __ClientTeardown(&client);
}

/**
 * A received frame lies behind its header in the slot. The client gets the
 * length of the frame without the header, and every byte of the frame.
 */
static void
__TestReceiveSlots(void)
{
    const uint32_t                   lengths[] = {ETHERNET_FRAME_SIZE, 14, 60, 1000};
    const VirtioNetHeader_t          header = {.NumBuffers = 1};
    struct TestClient                client;
    struct ctt_netadapter_completion record;
    unsigned char                    frame[ETHERNET_FRAME_SIZE];

    __ClientSetup(&client, 0, 4, 2048);
    client.DataOffset = client.Info.required_headroom - 1;
    CHECK(__ClientPostReceive(&client, 0) == OS_EINVALPARAMS);
    client.DataOffset = client.Info.required_headroom;
    for (uint32_t slot = 0; slot < 4; ++slot) {
        CHECK(__ClientPostReceive(&client, slot) == OS_EOK);
    }
    CHECK(__ClientStart(&client) == OS_EOK);

    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        for (uint32_t j = 0; j < sizeof(frame); ++j) {
            frame[j] = (unsigned char)(j * 3 + i + 1);
        }
        // To everyone and to this card in turn.
        memset(frame, 0xff, 6);
        if (i % 2) {
            memcpy(frame, g_card.Mac, 6);
        }
        memset(__ClientFrame(&client, CTT_NETADAPTER_DIRECTION_RX, 0), 0, sizeof(frame));
        __CardReceive(header, frame, lengths[i]);
        record = __ClientTakeOne(&client);
        CHECK(record.status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS && record.id.slot_id == 0);
        CHECK(record.length == lengths[i]);
        CHECK(!memcmp(__ClientFrame(&client, CTT_NETADAPTER_DIRECTION_RX, 0), frame, lengths[i]));
        CHECK(__ClientPostReceive(&client, 0) == OS_EOK);
    }

    // A frame to another address is dropped, and the card gets the slot again.
    memset(frame, 0x22, 6);
    __CardReceive(header, frame, 60);
    __DriverPoll();
    CHECK(eventCount == 0 && __QueuedFrames(&g_rxQueue) == 4);
    ctt_netadapter_get_counters_invocation(&message, &client.Session);
    CHECK(reply.Status == OS_EOK && reply.Counters.rx_dropped == 1);
    memset(frame, 0xff, 6);
    __CardReceive(header, frame, 61);
    record = __ClientTakeOne(&client);
    CHECK(record.status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS && record.length == 61);
    CHECK(__ClientPostReceive(&client, 0) == OS_EOK);

    // A frame without a whole Ethernet header, no header at all, and a length
    // that is larger than what the card was given.
    for (unsigned i = 0; i < 3; ++i) {
        struct TestChain* chain = __CardReceive(header, frame, i == 0 ? 13 : 60);
        if (i != 0) {
            chain->Written = i == 1 ? 11 : sizeof(header) + ETHERNET_FRAME_SIZE + 1;
        }
        record = __ClientTakeOne(&client);
        CHECK(record.status == CTT_NETADAPTER_COMPLETION_STATUS_ERROR && record.detail == OS_EPROTOCOL);
        CHECK(record.length == 0 && __ClientPostReceive(&client, 0) == OS_EOK);
    }
    __ClientTeardown(&client);
}

/**
 * The driver writes into the slots of both pools, and the card gets each slot as
 * one range. A pool that does not allow this is refused. The pages of a pool need
 * not be next to each other, so a slot must lie within one page.
 */
static void
__TestPoolLayouts(void)
{
    struct TestClient          client;
    struct ctt_netadapter_pool pools[2];
    SHMTransfer_t              readOnly;
    unsigned                   maps = g_dmaLiveMappings;

    __ClientCreate(&client, 2, 2, 8192);
    for (unsigned i = 0; i < 2; ++i) {
        // One pool is bad each time. The other one would do.
        pools[0] = client.Pools[0].Description;
        pools[1] = client.Pools[1].Description;
        pools[0].slot_size = pools[1].slot_size = 4096;
        // A valid token that allows only reads.
        CHECK(__SHMTransferCreate(client.Pools[i].Memory.ID, 0, 2 * 8192, GrantTokenScopeRead,
                                  &readOnly) == OS_EOK);
        CHECK(__ToSysSHMTransfer(&readOnly, &pools[i].buffer) == OS_EOK);
        CHECK(__ClientOpenWith(&client, 0, &pools[0], &pools[1]) == OS_EPERMISSIONS);
        CHECK(OSGrantTokenRevoke(readOnly.Token.ControlHandleID) == OS_EOK);
        pools[i] = client.Pools[i].Description;
        pools[i].slot_size = ETHERNET_FRAME_SIZE - 1;
        CHECK(__ClientOpenWith(&client, 0, &pools[0], &pools[1]) == OS_EINVALPARAMS);
        // Two slots of two pages each.
        pools[i] = client.Pools[i].Description;
        CHECK(__ClientOpenWith(&client, 0, &pools[0], &pools[1]) == OS_EINVALPARAMS);
        CHECK(g_dmaLiveMappings == maps && !g_rxQueue.Created);
    }
    __ClientDestroy(&client);

    // A session can have slots with room for the frame but not for the header.
    // No full-size packet fits in one.
    __ClientCreate(&client, 2, 2, 2048);
    for (unsigned i = 0; i < 2; ++i) {
        client.Pools[i].Description.slot_size = sizeof(VirtioNetHeader_t) + ETHERNET_FRAME_SIZE - 1;
    }
    CHECK(__ClientOpen(&client, 0) == OS_EOK);
    for (client.DataOffset = 11; client.DataOffset < 14; client.DataOffset++) {
        CHECK(__ClientPostReceive(&client, 0) == OS_EINVALPARAMS);
    }
    CHECK(__QueuedFrames(&g_rxQueue) == 0);
    __ClientTeardown(&client);
}

/**
 * The MAC address is read once, when the device is created. Clients read it once
 * per session, so the receive filter must not follow a later change. The link
 * state is read again after each configuration interrupt.
 */
static void
__TestCardConfiguration(void)
{
    const VirtioNetHeader_t          header = {.NumBuffers = 1};
    struct TestClient                client;
    struct ctt_netadapter_info       info;
    struct ctt_netadapter_packet     packet;
    struct ctt_netadapter_completion record;
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];
    NetAdapterEvent_t                end;
    unsigned char                    frame[60] = {0};
    unsigned                         links = g_linkEvents;
    unsigned                         reads;

    __ClientCreate(&client, 4, 4, 2048);
    info = client.Info;
    reads = g_macReads;
    CHECK(info.current_mac.octet0 == 0x52 && info.current_mac.octet5 == 1);
    CHECK(!memcmp(&info.current_mac, &info.permanent_mac, sizeof(info.current_mac)));
    CHECK(info.medium == CTT_NETADAPTER_MEDIUM_VIRTUAL);
    CHECK(info.max_slots_per_pool == ETHERNET_SLOTS && info.min_rx_slots == 4);

    // The session is opened and the link is read with another address in the card.
    g_card.Mac[5] = 9;
    CHECK(__ClientOpen(&client, 0) == OS_EOK);
    __ClientStartReceiving(&client, 4);
    __DriverReadLink();
    end = __ClientDrain(&client);
    CHECK(end.Link.status == CTT_NETADAPTER_LINK_STATUS_UP && end.Link.speed_bps == 0);
    CHECK(end.Link.duplex == CTT_NETADAPTER_DUPLEX_FULL);
    CHECK(end.Fault == OS_EOK && g_linkEvents == links);
    __ClientGetInfo(&client);
    CHECK(!memcmp(&client.Info.current_mac, &info.current_mac, sizeof(info.current_mac)));
    CHECK(g_macReads == reads);

    memcpy(frame, g_card.Mac, 6);
    __CardReceive(header, frame, sizeof(frame));
    __DriverPoll();
    CHECK(eventCount == 0);
    frame[5] = 1;
    __CardReceive(header, frame, sizeof(frame));
    record = __ClientTakeOne(&client);
    CHECK(record.status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS);

    // One event for each change of the link, and no frame leaves while it is down. A
    // poll carries the link too.
    for (unsigned up = 0; up < 2; ++up) {
        g_card.LinkStatus = up;
        for (unsigned i = 0; i < 2; ++i) {
            __DriverReadLink();
            end = __ClientDrain(&client);
            CHECK(g_linkEvents == links + up + 1);
            CHECK(end.Link.status == (up ? CTT_NETADAPTER_LINK_STATUS_UP : CTT_NETADAPTER_LINK_STATUS_DOWN));
            CHECK(end.Link.duplex == (up ? CTT_NETADAPTER_DUPLEX_FULL : CTT_NETADAPTER_DUPLEX_UNKNOWN));
        }
        packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 0, 64);
        CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == (up ? OS_EOK : OS_ENOTCONNECTED));
    }
    CHECK(__ClientTakeOne(&client).status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS);

    // A stopped card reports no change, so the next open looks for one. The client gets
    // the link with the reply and not as an event.
    CHECK(__DriverStop() == OS_EOK);
    CHECK(__ClientTakeResults(&client, records) == 4 - 1);
    CHECK(__ClientClose(&client) == OS_EOK);
    g_card.LinkStatus = 0;
    message.client = 4;
    CHECK(__ClientOpen(&client, 0) == OS_EOK && g_linkEvents == links + 2);
    CHECK(reply.Link.status == CTT_NETADAPTER_LINK_STATUS_DOWN && reply.Link.sequence == 1);
    g_card.LinkStatus = 1;
    __ClientTeardown(&client);

    // A card without the status field is always connected.
    g_card = __CARD_DEFAULT;
    g_card.Features &= ~VIRTIO_NET_F_STATUS;
    g_card.LinkStatus = 0;
    __ClientSetup(&client, 0, 4, 2048);
    CHECK(__ClientDrain(&client).Link.status == CTT_NETADAPTER_LINK_STATUS_UP);
    __ClientTeardown(&client);
    g_card = __CARD_DEFAULT;
}

/**
 * A card may offer a small ring. When it cannot hold every receive slot of the
 * client, the session is refused. Frames to send that do not fit
 * are refused one by one and can be sent again later.
 */
static void
__TestSmallRing(void)
{
    const uint32_t                   fitting = 4;
    struct TestClient                client;
    struct ctt_netadapter_packet     packet;
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];
    unsigned                         faults = g_faults;
    unsigned                         errors = g_errorLines;

    g_card.QueueSize = ETHERNET_SLOTS * __DESCRIPTORS_PER_FRAME / 2;
    __ClientCreate(&client, ETHERNET_SLOTS, ETHERNET_SLOTS, 2048);
    CHECK(__ClientOpen(&client, 0) == OS_ENOTSUPPORTED);
    CHECK(g_faults == faults && g_errorLines == errors + 1);
    CHECK(!g_rxQueue.Created && !g_txQueue.Created && !g_dmaLiveMappings);
    __ClientDestroy(&client);

    // A ring with one descriptor for each slot is enough.
    g_card.QueueSize = ETHERNET_SLOTS * __DESCRIPTORS_PER_FRAME;
    __ClientSetup(&client, 0, ETHERNET_SLOTS, 2048);
    __ClientStartReceiving(&client, ETHERNET_SLOTS);
    CHECK(__QueuedFrames(&g_rxQueue) == ETHERNET_SLOTS && g_rxQueue.FreeDescriptors == 0);
    __ClientTeardown(&client);

    // A smaller pool fits in a smaller ring.
    g_card.QueueSize = fitting * __DESCRIPTORS_PER_FRAME;
    __ClientSetupPools(&client, 0, 2 * fitting, fitting, 2048);
    __ClientStartReceiving(&client, fitting);
    for (uint32_t slot = 0; slot < 2 * fitting; ++slot) {
        packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, slot, 64);
        CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == (slot < fitting ? OS_EOK : OS_EBUSY));
    }
    CHECK(__QueuedFrames(&g_txQueue) == fitting && g_txQueue.FreeDescriptors == 0);
    ctt_netadapter_get_counters_invocation(&message, &client.Session);
    CHECK(reply.Status == OS_EOK && reply.Counters.tx_queue_full == fitting);
    __DriverPoll();
    CHECK(__ClientTakeResults(&client, records) == fitting);
    packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, fitting, 64);
    CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EOK);
    CHECK(__ClientTakeOne(&client).status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS);
    __ClientTeardown(&client);
    g_card = __CARD_DEFAULT;
}

/**
 * Nothing is sent and nothing is received before the start. After a stop the
 * queues are gone, no slot is left in one, and every packet has its result.
 */
static void
__TestSessionBoundaries(void)
{
    const VirtioNetHeader_t          header = {.NumBuffers = 1};
    const unsigned char              frame[60] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    struct TestClient                client;
    struct ctt_netadapter_packet     packet;
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];
    enum EthernetState               state;

    __ClientSetup(&client, 0, 4, 2048);
    for (uint32_t slot = 0; slot < 4; ++slot) {
        CHECK(__ClientPostReceive(&client, slot) == OS_EOK);
    }

    // The common code refuses this too, so it is told that the session runs.
    state = __DriverSetState(ETHERNET_RUNNING);
    packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 0, 64);
    CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EBUSY);
    CHECK(__QueuedFrames(&g_txQueue) == 0);
    __CardReceive(header, frame, sizeof(frame));
    __DriverPoll();
    CHECK(eventCount == 0 && __QueuedFrames(&g_rxQueue) == 4);
    __DriverSetState(state);

    // The frame is delivered once the session has started.
    CHECK(__ClientStart(&client) == OS_EOK);
    CHECK(__ClientTakeOne(&client).status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS);

    // Three receive slots wait and one frame was sent, but not polled.
    packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 0, 64);
    CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EOK);
    CHECK(__DriverStop() == OS_EOK);
    CHECK(!g_rxQueue.Created && !g_txQueue.Created);
    CHECK(__QueuedFrames(&g_rxQueue) == 0 && __QueuedFrames(&g_txQueue) == 0);
    CHECK(__ClientTakeResults(&client, records) == 4);
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(records[i].status == CTT_NETADAPTER_COMPLETION_STATUS_CANCELLED);
    }

    // The common code still thinks that the session runs.
    CHECK(__ClientPostReceive(&client, 0) == OS_EBUSY);
    __ClientTeardown(&client);
}

/**
 * One pass takes a limited number of results. The driver asks for another pass
 * when there can be more, as no interrupt comes for them.
 */
static void
__TestPollBudget(void)
{
    const VirtioNetHeader_t          header = {.NumBuffers = 1};
    const unsigned char              frame[60] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    struct TestClient                client;
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];
    unsigned                         signals;

    __ClientSetup(&client, 0, ETHERNET_SLOTS, 2048);
    __ClientStartReceiving(&client, ETHERNET_SLOTS);
    for (unsigned i = 0; i < 70; ++i) {
        __CardReceive(header, frame, sizeof(frame));
    }
    signals = g_signals;
    CHECK(!__DriverTakePass());
    __DriverPoll();
    CHECK(__ClientTakeResults(&client, records) == 64);
    CHECK(g_signals == signals + 1 && __DriverTakePass());
    __DriverPoll();
    CHECK(__ClientTakeResults(&client, records) == 6);
    CHECK(g_signals == signals + 1 && !__DriverTakePass());
    __ClientTeardown(&client);
}

/**
 * A slot that cannot be taken back from the card gets an error as its result, and
 * the session faults. A session that has faulted takes no further results until
 * it stops, which cancels them.
 */
static void
__TestFailedCompletion(void)
{
    const VirtioNetHeader_t          header = {.NumBuffers = 1};
    const unsigned char              frame[60] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    struct TestClient                client;
    struct ctt_netadapter_completion records[ETHERNET_SLOTS];
    unsigned                         faults = g_faults;

    __ClientSetup(&client, 0, 4, 2048);
    __ClientStartReceiving(&client, 4);
    __CardReceive(header, frame, sizeof(frame));
    __CardReceive(header, frame, sizeof(frame));
    g_dmaFailEnd = 1;
    records[0] = __ClientTakeOne(&client);
    CHECK(records[0].status == CTT_NETADAPTER_COMPLETION_STATUS_ERROR && records[0].detail == OS_EUNKNOWN);
    CHECK(records[0].id.slot_id == 0 && g_faults == faults + 1);
    g_dmaFailEnd = 0;
    __DriverPoll();
    CHECK(eventCount == 0 && __QueuedFrames(&g_rxQueue) == 3);
    CHECK(__ClientPostReceive(&client, 0) == OS_EDEVFAULT);
    CHECK(__DriverStop() == OS_EOK && __ClientTakeResults(&client, records) == 3);
    CHECK(records[0].status == CTT_NETADAPTER_COMPLETION_STATUS_CANCELLED);
    __ClientTeardown(&client);
}

// Reference RFC 1071 checksum of frame[start..length), inverted.
static uint16_t
__ReferenceChecksum(
        const unsigned char* frame,
        uint32_t             start,
        uint32_t             length)
{
    uint32_t sum = 0;
    for (uint32_t i = start; i < length; ++i) {
        sum += (i - start) % 2 ? frame[i] : (uint32_t)frame[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

/**
 * TX frames that ask for a checksum carry it in the Virtio header. A received
 * frame the device checked is reported as verified, and one whose checksum
 * still has to be filled is filled before it is completed. Checksum flags
 * without the negotiated feature are a device error.
 */
static void
__TestChecksumHeaders(void)
{
    const uint32_t                   verified = CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED;
    struct TestClient                client;
    struct ctt_netadapter_packet     packet;
    struct ctt_netadapter_completion record;
    VirtioNetHeader_t                header;
    unsigned char                    frame[64];
    unsigned char                    expected[64];
    struct {
        uint8_t  Flags;
        uint64_t Offered;
        uint64_t Session;
        enum ctt_netadapter_completion_status Status;
        uint32_t Reported;
    } cases[] = {
        { VIRTIO_NET_HDR_F_DATA_VALID, VIRTIO_NET_F_GUEST_CSUM, CTT_NETADAPTER_FEATURE_RX_CHECKSUM,
          CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS, verified },
        { VIRTIO_NET_HDR_F_DATA_VALID, VIRTIO_NET_F_GUEST_CSUM, 0,
          CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS, 0 },
        { VIRTIO_NET_HDR_F_NEEDS_CSUM, VIRTIO_NET_F_GUEST_CSUM, CTT_NETADAPTER_FEATURE_RX_CHECKSUM,
          CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS, verified },
        { VIRTIO_NET_HDR_F_DATA_VALID, 0, 0, CTT_NETADAPTER_COMPLETION_STATUS_ERROR, 0 }
    };

    // The card fills the checksum of a frame to send.
    g_card.Features = __CARD_FEATURES | VIRTIO_NET_F_CSUM;
    __ClientSetup(&client, CTT_NETADAPTER_FEATURE_TX_CHECKSUM, 4, 2048);
    CHECK(client.Info.supported_features == CTT_NETADAPTER_FEATURE_TX_CHECKSUM);
    __ClientStartReceiving(&client, 4);
    packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 0, 64);
    packet.flags = CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM;
    packet.checksum_start = 34;
    packet.checksum_offset = 16;
    CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EOK);
    memcpy(&header, g_wire, sizeof(header));
    CHECK(header.Flags == VIRTIO_NET_HDR_F_NEEDS_CSUM && header.ChecksumStart == 34 && header.ChecksumOffset == 16);
    CHECK(__ClientTakeOne(&client).status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS);

    // The next frame in the same slot asks for nothing, so its header is zero.
    packet = __ClientPacket(&client, CTT_NETADAPTER_DIRECTION_TX, 0, 64);
    CHECK(__ClientSubmit(&client, CTT_NETADAPTER_DIRECTION_TX, &packet) == OS_EOK);
    CHECK(__ClientTakeOne(&client).status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS);

    __ClientTeardown(&client);

    // A card that stops offering the checksum after it was announced gets no session
    // that uses it.
    __ClientCreate(&client, 4, 4, 2048);
    g_card.Features = __CARD_FEATURES;
    CHECK(__ClientOpen(&client, CTT_NETADAPTER_FEATURE_TX_CHECKSUM) == OS_ENOTSUPPORTED);
    __ClientDestroy(&client);

    // Each receive goes through the poll of a running session.
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        g_card.Features = __CARD_FEATURES | cases[i].Offered;
        __ClientSetup(&client, cases[i].Session, 4, 2048);
        CHECK(client.Info.supported_features ==
              (cases[i].Offered ? CTT_NETADAPTER_FEATURE_RX_CHECKSUM : 0));
        __ClientStartReceiving(&client, 4);

        // A broadcast frame whose checksum field holds only a pseudo-header sum.
        for (unsigned j = 0; j < sizeof(frame); ++j) {
            frame[j] = (unsigned char)(j * 5 + 1);
        }
        memset(frame, 0xff, 6);
        frame[50] = 0x12;
        frame[51] = 0x34;
        memcpy(expected, frame, sizeof(expected));
        header = (VirtioNetHeader_t){ .Flags = cases[i].Flags, .NumBuffers = 1 };
        if (cases[i].Flags & VIRTIO_NET_HDR_F_NEEDS_CSUM) {
            header.ChecksumStart = 34;
            header.ChecksumOffset = 16;
            uint16_t sum = __ReferenceChecksum(expected, 34, sizeof(expected));
            expected[50] = (unsigned char)(sum >> 8);
            expected[51] = (unsigned char)sum;
        }
        __CardReceive(header, frame, sizeof(frame));

        record = __ClientTakeOne(&client);
        CHECK(record.direction == CTT_NETADAPTER_DIRECTION_RX && record.id.slot_id == 0);
        CHECK(record.status == cases[i].Status && record.flags == cases[i].Reported && !record.checksum);
        if (cases[i].Status == CTT_NETADAPTER_COMPLETION_STATUS_SUCCESS) {
            CHECK(record.length == sizeof(frame));
            CHECK(!memcmp(__ClientFrame(&client, CTT_NETADAPTER_DIRECTION_RX, 0), expected, sizeof(expected)));
        }
        CHECK(__QueuedFrames(&g_rxQueue) == 3 && __ClientPostReceive(&client, 0) == OS_EOK);
        __ClientTeardown(&client);
    }
    g_card = __CARD_DEFAULT;
    puts("virtio-net: checksum headers, verified and filled receives passed");
}

static void
__TestDriver(void)
{
    g_card = __CARD_DEFAULT;
    __TestDriverFailedCreate();
    __TestTransmitSlots();
    __TestReceiveSlots();
    __TestNotifications();
    __TestFailedNotifications();
    __TestPoolLayouts();
    __TestCardConfiguration();
    __TestFailedDestroy();
    __TestDmaFailures();
    __TestSmallRing();
    __TestSessionBoundaries();
    __TestPollBudget();
    __TestFailedCompletion();
    __TestChecksumHeaders();
}

#ifdef VIRTIO_NET_SESSION_TEST_ONLY
int
main(
        void)
{
    __TestDriver();
    CHECK(__DriverCreate());
    __TestCloseHistory();
    CHECK(__DriverDestroy() == OS_EOK);
    CHECK(!g_netShm.Live && !g_dmaLiveMappings && !g_dmaLiveBuffers);
    // The session cases make no transmit checks, so only the full build reads
    // the submission count.
    (void)g_submissions;
    puts("virtio-net: failed-destroy retention/retry, 64 open/close cycles and retained endpoint retries passed");
    return 0;
}
#else
static uint64_t
__TransmittedPackets(void)
{
    ctt_netadapter_get_counters_invocation(&message, &g_identity);
    CHECK(reply.Status == OS_EOK);
    return reply.Counters.tx_packets;
}

// Every transmit batch is sent again, unchanged and changed.
static bool g_replaySubmits;

static void
Handle(
        const NetAdapterRequest_t* input)
{
    NetAdapterRequest_t r = *input;
    reply = (NetAdapterReply_t){0};
    switch (r.Operation) {
        case OP(GET_INFO):
            ctt_netadapter_get_info_invocation(&message, r.Device, r.Port);
            break;
        case OP(OPEN):
            ctt_netadapter_open_invocation(&message, r.Device, r.Port, r.Value, r.Mtu, 3, &r.TxPool, &r.RxPool);
            break;
        case OP(START):
            ctt_netadapter_start_invocation(&message, &r.Session);
            break;
        case OP(CLOSE):
            ctt_netadapter_close_invocation(&message, &r.Session);
            break;
        case OP(GET_COUNTERS):
            ctt_netadapter_get_counters_invocation(&message, &r.Session);
            break;
        case OP(POST_RX_BATCH):
            ctt_netadapter_post_rx_batch_invocation(
                    &message, &r.Session, r.Value, &r.Ack, r.Packets, r.Count);
            break;
        case OP(SUBMIT_TX_BATCH):
            g_transmits = r.Packets;
            g_transmitCount = r.Count;
            ctt_netadapter_submit_tx_batch_invocation(
                    &message, &r.Session, r.Value, &r.Ack, r.Packets, r.Count);
            g_transmitCount = 0;
            break;
        case OP(ACKNOWLEDGE):
            ctt_netadapter_acknowledge_invocation(&message, &r.Session, &r.Ack);
            break;
        case OP(DRAIN):
            ctt_netadapter_drain_invocation(
                    &message, &r.Session, r.Value, r.After, r.Count, &r.Ack);
            break;
        default:
            CHECK(false);
    }
    if (r.Operation == OP(SUBMIT_TX_BATCH) && g_replaySubmits) {
        uint64_t packets = __TransmittedPackets();
        unsigned submissions = g_submissions;
        unsigned queued = eventCount;
        // Identical replay keeps cached admission and never repeats payload
        // access. A changed descriptor is a non-consuming protocol error.
        ctt_netadapter_submit_tx_batch_invocation(
                &message, &r.Session, r.Value, &r.Ack, r.Packets, r.Count);
        CHECK(g_submissions == submissions && __TransmittedPackets() == packets &&
              eventCount == queued + 1 && events[queued].Status == OS_EOK);
        eventCount = queued;
        r.Packets[0].flags = 1;
        ctt_netadapter_submit_tx_batch_invocation(
                &message, &r.Session, r.Value, &r.Ack, r.Packets, r.Count);
        CHECK(g_submissions == submissions && __TransmittedPackets() == packets &&
              eventCount == queued + 1 && events[queued].Status == OS_EPROTOCOL);
        eventCount = queued;
    }
    if (NetAdapterRequestIsControl(&r)) {
        if (reply.Status) {
            fprintf(stderr, "operation %u status %u\n", r.Operation, reply.Status);
        }
        oserr_t result = NetAdapterHandleRequest(adapter, 2, r.Serial, &reply, now);
        if (result) {
            fprintf(stderr, "core reply operation=%u status=%u\n", r.Operation, result);
        }
        CHECK(result == OS_EOK);
    }
}
static void
Pump(
        void)
{
    const NetAdapterRequest_t* r;
    for (unsigned i = 0; i < 16 && NetAdapterNextRequest(adapter, now, &r) == OS_EOK; ++i) {
        Handle(r);
    }
    __DriverPoll();
    // The device knows about every frame of a session that has started.
    CHECK(__QueuesAnnounced());
    for (unsigned i = 0; i < eventCount; ++i) {
        CHECK(NetAdapterEvent(adapter, 2, &events[i], now) == OS_EOK);
        while (heldCount) {
            CHECK(NetAdapterRxRelease(adapter, &held[--heldCount]) == OS_EOK);
        }
    }
    eventCount = 0;
    now += 10;
}
static void
State(
        enum NetAdapterState state)
{
    NetAdapterSnapshot_t s;
    for (unsigned i = 0; i < 3000; ++i) {
        NetAdapterSnapshot(adapter, &s);
        if (s.State == state) {
            return;
        }
        CHECK(s.State != NET_ADAPTER_FAILED && s.State != NET_ADAPTER_QUARANTINED);
        Pump();
    }
    fprintf(stderr, "state %u wanted %u error %u\n", s.State, state, s.LastError);
    CHECK(false);
}
// Checks the bytes and keeps the packet. It must not call into the session,
// so Pump releases it.
static bool
ReceivePacket(
        void*                       unused,
        const NetAdapterRxPacket_t* packet)
{
    const unsigned char* bytes = packet->Data;
    unsigned             payload = rxCount % 2 ? 42 : NETADAPTER_TEST_FRAME_BYTES;
    (void)unused;
    CHECK(packet->Length == (payload < 60 ? 60 : payload));
    for (unsigned i = 6; i < payload; ++i) {
        CHECK(bytes[i] == (unsigned char)(rxCount + i));
    }
    for (unsigned i = payload; i < packet->Length; ++i) {
        CHECK(bytes[i] == 0);
    }
    CHECK(heldCount < ETHERNET_SLOTS);
    held[heldCount++] = *packet;
    rxCount++;
    return true;
}
static void
Transmitted(
        void*    unused,
        uint64_t cookie,
        oserr_t  status)
{
    (void)unused;
    if (cookie == 32) {
        CHECK(status == OS_ECANCELLED);
        return;
    }
    CHECK(status == OS_EOK && cookie < 32 && !(txSeen & (1ull << cookie)));
    txSeen |= 1ull << cookie;
    txCount++;
}
// Wait until the session runs and the driver has every receive slot. netd needs
// several rounds when the slots do not fit in one window of batches.
static void
__WaitForSession(
    _In_ unsigned receiveSlots)
{
    State(NET_ADAPTER_RUNNING);
    for (unsigned i = 0; i < 100 && __QueuedFrames(&g_rxQueue) != receiveSlots; ++i) {
        Pump();
    }
    CHECK(__QueuedFrames(&g_rxQueue) == receiveSlots);
}

// Start a session of netd. Every session needs a client of its own.
static void
__StartNetd(
    _In_ const NetAdapterConfig_t* config,
    _In_ gracht_conn_t             client)
{
    NetAdapterCallbacks_t callbacks = {.ReceivePacket = ReceivePacket, .Transmitted = Transmitted};

    message.client = client;
    CHECK(NetAdapterCreate(NETADAPTER_FAKE_DEVICE, 2, 0, config, &callbacks, &adapter) == OS_EOK);
}

/**
 * netd gives every slot cache lines of its own. Slots are 2048 bytes, so only a
 * machine with larger lines can show a slot that shares a line with the next
 * one. The card then cannot get both, and the driver refuses the second one.
 */
static void
__TestLargeCacheLines(void)
{
    NetAdapterConfig_t config;

    NetAdapterConfigInitializeDefault(&config);
    config.RxSlots = 32;
    g_netCpu.CacheLineSize = 4096;
    g_dmaCacheLine = 4096;
    CHECK(__DriverCreate());
    __StartNetd(&config, 3);
    __WaitForSession(32);
    NetAdapterClose(adapter);
    State(NET_ADAPTER_CLOSED);
    CHECK(NetAdapterDestroy(&adapter) == OS_EOK);
    CHECK(__DriverDestroy() == OS_EOK);
    CHECK(!g_netShm.Live);
    g_netCpu.CacheLineSize = 64;
    g_dmaCacheLine = 64;
}

int
main(
        void)
{
    NetAdapterConfig_t   config;
    NetAdapterSnapshot_t snapshot;

    __TestDriver();
    __TestLargeCacheLines();

    g_card.Loopback = true;
    NetAdapterConfigInitializeDefault(&config);
    CHECK(__DriverCreate());
    for (unsigned run = 1; run <= 2; ++run) {
        __StartNetd(&config, run + 2);
        // Adjacent receive slots must all be admitted at the same time.
        __WaitForSession(ETHERNET_SLOTS);
        g_replaySubmits = run == 1;
        NetAdapterSnapshot(adapter, &snapshot);
        CHECK(snapshot.Info.max_slots_per_pool == ETHERNET_SLOTS);
        CHECK(g_rxQueue.Size == 256 && g_txQueue.Size == 256);
        g_dropEvents = run == 2;
        g_dropAdmission = run == 2;
        for (unsigned id = (run - 1) * 16; id < run * 16; ++id) {
            unsigned char frame[NETADAPTER_TEST_FRAME_BYTES];
            for (unsigned i = 0; i < sizeof(frame); ++i) {
                frame[i] = (unsigned char)(id + i);
            }
            memset(frame, 0xff, 6);
            CHECK(NetTestSessionSend(adapter, frame, id % 2 ? 42 : sizeof(frame), id) == OS_EOK);
        }
        for (unsigned i = 0; i < 3000 && (txCount < run * 16 || rxCount < run * 16); ++i) {
            Pump();
        }
        CHECK(txCount == run * 16 && rxCount == run * 16);

        // Every result is acknowledged and retired, and the slots are back at the card.
        for (unsigned i = 0; i < 100; ++i) {
            Pump();
        }
        NetAdapterSnapshot(adapter, &snapshot);
        CHECK(!snapshot.Buffers.TxOutstanding && snapshot.Buffers.RxOutstanding == ETHERNET_SLOTS);
        CHECK(!snapshot.PendingBatches && !snapshot.Buffers.UnackedCompletions);
        CHECK(g_progress.retired_batch_id == g_progress.consumed_batch_id);
        CHECK(g_progress.retired_completion_sequence == g_progress.highest_completion_sequence);
        g_dropEvents = false;
        if (run == 1) {
            NetAdapterClose(adapter);
            State(NET_ADAPTER_CLOSED);
            CHECK(!g_rxQueue.Created && !g_txQueue.Created && !g_dmaLiveMappings);
            CHECK(NetAdapterDestroy(&adapter) == OS_EOK && !g_netShm.Live);
        }
    }

    // An acknowledgement of work that never happened changes nothing.
    struct ctt_netadapter_progress before = g_progress;
    struct ctt_netadapter_session  identity = g_identity;
    CHECK(eventCount == 0);
    ctt_netadapter_acknowledge_invocation(&message, &identity, &(struct ctt_netadapter_ack){UINT64_MAX, 0});
    CHECK(eventCount == 1 && events[0].Status == OS_EINVALPARAMS);
    CHECK(!memcmp(&before, &g_progress, sizeof(before)));
    eventCount = 0;
    message.client = 9;
    ctt_netadapter_close_invocation(&message, &identity);
    CHECK(reply.Status == OS_ENOENT);
    message.client = 4;
    // A failed notify occurs after publication. The driver must admit and keep
    // the lease until a successful reset, even though no completion will arrive.

    // The link and the fault events are never delivered here, as if they were lost. The
    // polls of the session find what they would have said.
    for (unsigned up = 0; up < 2; ++up) {
        const enum ctt_netadapter_link_status status = up ? CTT_NETADAPTER_LINK_STATUS_UP
                                                          : CTT_NETADAPTER_LINK_STATUS_DOWN;
        g_card.LinkStatus = up;
        __DriverReadLink();
        NetAdapterSnapshot(adapter, &snapshot);
        CHECK(snapshot.Link.status != status);
        for (unsigned i = 0; i < 300 && snapshot.Link.status != status; ++i) {
            Pump();
            NetAdapterSnapshot(adapter, &snapshot);
        }
        CHECK(snapshot.Link.status == status && snapshot.State == NET_ADAPTER_RUNNING);
    }

    unsigned faults = g_faults;
    unsigned mappings = g_dmaLiveMappings;
    g_failNotify = true;
    unsigned char finalFrame[42] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    CHECK(NetTestSessionSend(adapter, finalFrame, sizeof(finalFrame), 32) == OS_EOK);
    for (unsigned i = 0; i < 100 && __QueuedFrames(&g_txQueue) == 0; ++i) {
        Pump();
    }
    CHECK(g_faults == faults + 1 && __QueuedFrames(&g_txQueue) == 1);
    g_failReset = true;
    ctt_netadapter_close_invocation(&message, &identity);
    CHECK(reply.Status == OS_EDEVFAULT);
    CHECK(__SessionExists(&identity) && g_dmaLiveMappings == mappings);
    CHECK(__QueuedFrames(&g_txQueue) == 1);
    g_failReset = false;
    g_failNotify = false;
    State(NET_ADAPTER_CLOSED);
    NetAdapterSnapshot(adapter, &snapshot);
    CHECK(snapshot.LastError == OS_EUNKNOWN);
    ctt_netadapter_close_invocation(&message, &identity);
    CHECK(reply.Status == OS_EOK);
    CHECK(NetAdapterDestroy(&adapter) == OS_EOK);
    __TestCloseHistory();
    message.client = 4;
    ctt_netadapter_close_invocation(&message, &identity);
    CHECK(reply.Status == OS_EOK);
    CHECK(__DriverDestroy() == OS_EOK);
    CHECK(!g_netShm.Live && !g_dmaLiveMappings && !g_dmaLiveBuffers);
    puts("virtio-net: real driver, session and pool code, replay, event loss, reopen and failed-reset "
         "retention passed");
    return 0;
}
#endif
