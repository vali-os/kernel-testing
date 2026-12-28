#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../modules/eth/common/netadapter-private.h"
#include <os/convert/grants.h>
#include <os/usched/mutex.h>

static unsigned g_submissions;
static unsigned g_completions;
static oserr_t g_batchStatus;
static oserr_t g_admission;
static int g_stopFails;
static unsigned g_stops;
static int g_callocFails;
static void* g_trackedCommon;
static void* g_trackedClosed;
static unsigned g_commonFrees;
static unsigned g_closedFrees;
static oserr_t g_linkStatus;
static struct PhyLink g_link;
static unsigned g_linkEvents;
static unsigned g_faults;
static oserr_t g_responseStatus;
static struct ctt_netadapter_session g_identity;
static struct ctt_netadapter_link g_openLink;
static uint64_t g_openFeatures;
static int g_registrationFails;
static unsigned g_registrations;
static oserr_t g_prepareResult;
static unsigned g_prepares;
// What the MAC does while it prepares, or NULL.
static void (*g_prepareAction)(EthernetDevice_t* device);
static oserr_t g_startResult;
static unsigned g_starts;
static unsigned g_polls;
static int g_releaseFails;
static OSHandle_t* g_releaseFailureHandle;
static unsigned g_releasedPools;
static int g_completionFails = 1;
static unsigned g_completionEvents;
static uint64_t g_firstCompletion;
static uint64_t g_lastCompletion;
static unsigned g_drainEvents;
static EthernetDrain_t g_drain;
static struct ctt_netadapter_link g_drainLink;
static oserr_t g_drainFault;
// What the next poll of the MAC finds out.
static void (*g_pollAction)(EthernetDevice_t* device);
static struct ctt_netadapter_info g_info;
static const struct EthernetRegistrationConfig g_configuration = {
    .MinRxSlots = 4
};

extern void* __real_calloc(size_t count, size_t size);
extern void __real_free(void* pointer);

void*
__wrap_calloc(
    _In_ size_t count,
    _In_ size_t size)
{
    return g_callocFails ? NULL : __real_calloc(count, size);
}

void
__wrap_free(
    _In_ void* pointer)
{
    if (pointer != NULL) {
        if (pointer == g_trackedCommon) {
            g_commonFrees++;
        }
        if (pointer == g_trackedClosed) {
            g_closedFrees++;
        }
    }
    __real_free(pointer);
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
    assert(descriptor == 5);
    return 12;
}

int
gracht_server_register_client(
    _In_ const struct gracht_message* message)
{
    assert(message->security.source == GRACHT_SECURITY_KERNEL);
    assert(message->security.principal != 0);
    g_registrations++;
    return g_registrationFails ? -1 : 0;
}

oserr_t
SHMRelease(
    _In_ OSHandle_t* handle)
{
    if (g_releaseFails || handle == g_releaseFailureHandle) {
        return OS_EBUSY;
    }
    if (handle->Payload != NULL) {
        free(handle->Payload);
        handle->Payload = NULL;
        g_releasedPools++;
    }
    return OS_EOK;
}

void*
SHMBuffer(
    _In_ OSHandle_t* handle)
{
    return handle->Payload;
}

int
ctt_netadapter_get_info_response(
    _In_ struct gracht_message*      message,
    _In_ oserr_t                     status,
    _In_ struct ctt_netadapter_info* info)
{
    g_responseStatus = status;
    g_info = *info;
    return 0;
}

int
ctt_netadapter_open_response(
    _In_ struct gracht_message*         message,
    _In_ oserr_t                       status,
    _In_ struct ctt_netadapter_session* identity,
    _In_ uint64_t                      features,
    _In_ struct ctt_netadapter_link*    link)
{
    g_openFeatures = features;
    g_responseStatus = status;
    g_identity = *identity;
    g_openLink = *link;
    // Lost replies must not undo the completed operation.
    return -1;
}

int
ctt_netadapter_start_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                status)
{
    g_responseStatus = status;
    return -1;
}

int
ctt_netadapter_close_response(
    _In_ struct gracht_message* message,
    _In_ oserr_t                status)
{
    g_responseStatus = status;
    return -1;
}

int
ctt_netadapter_event_batch_admitted_single(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t client,
    _In_ const struct ctt_netadapter_session* session,
    _In_ uint64_t batch,
    _In_ oserr_t status,
    _In_ const struct ctt_netadapter_admission* admissions,
    _In_ uint32_t count,
    _In_ const struct ctt_netadapter_progress* progress)
{
    g_batchStatus = status;
    g_admission = count ? admissions[0].status : OS_ENOENT;
    assert((status == OS_EOK) == (count != 0));
    return 0;
}

int
ctt_netadapter_event_completions_single(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t client,
    _In_ const struct ctt_netadapter_session* session,
    _In_ uint64_t request,
    _In_ const struct ctt_netadapter_completion* records,
    _In_ uint32_t count,
    _In_ const struct ctt_netadapter_progress* progress)
{
    uint32_t i;

    assert(count > 0 && count <= ETHERNET_BATCH);
    for (i = 1; i < count; ++i) {
        assert(records[i].completion_sequence == records[i - 1].completion_sequence + 1);
    }
    if (!g_completionEvents) {
        g_firstCompletion = records[0].completion_sequence;
    }
    g_lastCompletion = records[count - 1].completion_sequence;
    g_completionEvents++;
    g_completions += count;
    // Lost notifications leave the journal available for recovery.
    return g_completionFails ? -1 : 0;
}

int
ctt_netadapter_event_drain_end_single(
    _In_ gracht_server_t*                      server,
    _In_ gracht_conn_t                         client,
    _In_ const struct ctt_netadapter_session*  session,
    _In_ uint64_t                             request,
    _In_ oserr_t                              status,
    _In_ uint64_t                             after,
    _In_ uint64_t                             through,
    _In_ uint32_t                             count,
    _In_ uint64_t                             highest,
    _In_ const struct ctt_netadapter_link*     link,
    _In_ oserr_t                              fault,
    _In_ const struct ctt_netadapter_progress* progress)
{
    assert(through == after + count);
    assert(highest == progress->highest_completion_sequence);
    g_drainEvents++;
    g_drain.Status = status;
    g_drain.Count = count;
    g_drain.Highest = highest;
    g_drainLink = *link;
    g_drainFault = fault;
    return -1;
}

int
ctt_netadapter_event_fault_single(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t client,
    _In_ const struct ctt_netadapter_session* session,
    _In_ const struct ctt_netadapter_fault* fault)
{
    g_faults++;
    return 0;
}

int
ctt_netadapter_event_link_changed_single(
    _In_ gracht_server_t* server,
    _In_ gracht_conn_t client,
    _In_ const struct ctt_netadapter_session* session,
    _In_ const struct ctt_netadapter_link* link)
{
    g_linkEvents++;
    return 0;
}

static oserr_t
__Submit(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t* slot)
{
    assert(slot->Owned);
    assert(device->Common->Session.Outstanding[slot->Pool->Direction == CTT_NETADAPTER_DIRECTION_TX ? 0 : 1] != 0);
    assert(EthernetPacketIsReceive(slot) == (slot->Pool->Direction == CTT_NETADAPTER_DIRECTION_RX));
    assert(EthernetPacketLength(slot) == slot->Packet.length);
    g_submissions++;
    return OS_EOK;
}

static oserr_t
__Stop(
    _In_ EthernetDevice_t* device)
{
    g_stops++;
    return g_stopFails ? OS_ETIMEOUT : OS_EOK;
}

static oserr_t
__Prepare(
    _In_ EthernetDevice_t* device)
{
    // The MAC finds the features and both pools of the session here.
    assert(!g_prepareAction || device->Common->Session.State == ETHERNET_OPENING);
    g_prepares++;
    if (g_prepareAction != NULL) {
        g_prepareAction(device);
    }
    return g_prepareResult;
}

static oserr_t
__Start(
    _In_ EthernetDevice_t* device)
{
    assert(device->Common->Session.State == ETHERNET_PREPARED);
    g_starts++;
    return g_startResult;
}

static void
__Poll(
    _In_ EthernetDevice_t* device)
{
    g_polls++;
    if (g_pollAction != NULL) {
        g_pollAction(device);
    }
}

static oserr_t
__ReadLink(
    _In_  EthernetDevice_t* device,
    _Out_ struct PhyLink*   link)
{
    // Even a failed callback may have partially changed its output.
    *link = g_link;
    return g_linkStatus;
}

// Shared memory and device mappings for the pools of an open. An attached
// buffer is page-aligned host memory. A slot mapping gets g_segments device
// ranges, starting at the slot's offset plus g_deviceBase. Mappings count
// their open transfers so the test can see what is still with the card.
struct DMAMapping {
    size_t            Offset;
    size_t            Length;
    enum DMADirection Direction;
    bool              Open;
    size_t            OpenOffset;
    size_t            OpenLength;
    uint32_t          Count;
    struct DMASegment Segments[2];
};

#define TEST_PAGE_SIZE 4096U
static const uint64_t g_deviceBase = 0x80000000ULL;
static size_t         g_shmCapacity;
static unsigned int   g_shmAccess;
static uint32_t       g_segments = 1;
static unsigned       g_liveMappings;
static unsigned       g_mapCalls;
static oserr_t        g_endResult;
// The DMAMapSHM call that fails, counted from the last reset of g_mapCalls. Zero fails none.
static unsigned       g_failMapCall;

size_t
MemoryPageSize(void)
{
    return TEST_PAGE_SIZE;
}

oserr_t
SHMAttachToken(
    _In_  const GrantToken_t* token,
    _Out_ OSHandle_t*         handle)
{
    (void)token;
    memset(handle, 0, sizeof(*handle));
    handle->Payload = aligned_alloc(TEST_PAGE_SIZE, g_shmCapacity);
    assert(handle->Payload);
    memset(handle->Payload, 0, g_shmCapacity);
    return OS_EOK;
}

size_t
SHMBufferCapacity(
    _In_ OSHandle_t* handle)
{
    return handle->Payload ? g_shmCapacity : 0;
}

oserr_t
SHMMap(
    _In_ OSHandle_t*  handle,
    _In_ size_t       offset,
    _In_ size_t       length,
    _In_ unsigned int flags)
{
    assert(handle->Payload && offset == 0 && length == g_shmCapacity);
    g_shmAccess = flags;
    return OS_EOK;
}

oserr_t
SHMGetSGTable(
    _In_ OSHandle_t*   handle,
    _In_ SHMSGTable_t* table,
    _In_ int           maximum)
{
    (void)maximum;
    table->Count = 1;
    table->Entries = malloc(sizeof(SHMSG_t));
    assert(table->Entries);
    table->Entries[0] = (SHMSG_t){ (uintptr_t)handle->Payload, g_shmCapacity };
    return OS_EOK;
}

oserr_t
DMAMapSHM(
    _In_    struct DMAContext*               context,
    _In_    const OSHandle_t*                buffer,
    _In_    size_t                           offset,
    _In_    size_t                           length,
    _In_    enum DMADirection                direction,
    _In_    const struct DMAMapRequirements* requirements,
    _InOut_ struct DMAMapping**              mappingOut)
{
    struct DMAMapping* mapping;

    assert(context && buffer->Payload && !requirements && *mappingOut == NULL);
    assert(offset + length <= g_shmCapacity);
    g_mapCalls++;
    if (g_mapCalls == g_failMapCall) {
        return OS_EOOM;
    }
    mapping = calloc(1, sizeof(*mapping));
    assert(mapping);
    *mapping = (struct DMAMapping){ .Offset = offset, .Length = length, .Direction = direction, .Count = g_segments };
    for (uint32_t i = 0; i < g_segments; i++) {
        mapping->Segments[i].Address = g_deviceBase + offset + i * (length / g_segments);
        mapping->Segments[i].Length = length / g_segments;
    }
    g_liveMappings++;
    *mappingOut = mapping;
    return OS_EOK;
}

const struct DMASegment*
DMAMappingSegments(
    _In_  const struct DMAMapping* mapping,
    _Out_ uint32_t*                countOut)
{
    *countOut = mapping->Count;
    return mapping->Segments;
}

oserr_t
DMABeginTransfer(
    _In_ struct DMAMapping*   mapping,
    _In_ size_t               offset,
    _In_ size_t               length,
    _In_ enum SHMWaitMode     mode,
    _In_ const OSTimestamp_t* deadline)
{
    // The adapter lock is held, so the common code must never wait.
    assert(mode == SHMWaitNonBlocking && deadline == NULL);
    assert(length && offset + length <= mapping->Length);
    if (mapping->Open) {
        return OS_EBUSY;
    }
    mapping->Open = true;
    mapping->OpenOffset = offset;
    mapping->OpenLength = length;
    return OS_EOK;
}

oserr_t
DMAEndTransfer(
    _In_ struct DMAMapping* mapping,
    _In_ size_t             completedLength)
{
    assert(mapping->Open && completedLength <= mapping->OpenLength);
    if (g_endResult != OS_EOK) {
        return g_endResult;
    }
    mapping->Open = false;
    return OS_EOK;
}

oserr_t
DMAUnmap(
    _InOut_ struct DMAMapping** mapping)
{
    if (*mapping == NULL) {
        return OS_EOK;
    }
    if ((*mapping)->Open) {
        return OS_EBUSY;
    }
    free(*mapping);
    *mapping = NULL;
    g_liveMappings--;
    return OS_EOK;
}

// Build the description of a pool whose buffer covers count slots of size
// bytes, with the given token access.
static struct ctt_netadapter_pool
__PoolDescription(
    _In_ uint32_t     size,
    _In_ uint32_t     count,
    _In_ uuid_t       export,
    _In_ unsigned int scope)
{
    struct ctt_netadapter_pool description = { .slot_size = size, .slot_count = count };
    SHMTransfer_t transfer = {
        .Token = {
            .Version = GRANT_TOKEN_VERSION,
            .ExportGlobalHandleID = export,
            .ControlHandleID = export,
            .Options = {
                .ResourceType = GrantTokenResourceTypeSHM,
                .TargetType = GrantTokenTargetTypeAny,
                .TargetGlobalHandleID = UUID_INVALID,
                .Scope = scope,
                .Data.SHM = { 0, ((size * count + TEST_PAGE_SIZE - 1) / TEST_PAGE_SIZE) * TEST_PAGE_SIZE }
            }
        },
        .RangeMode = SHMTransferRangeFull
    };

    g_shmCapacity = transfer.Token.Options.Data.SHM.Length;
    assert(__ToSysSHMTransfer(&transfer, &description.buffer) == OS_EOK);
    return description;
}

// The pools of the opens below. A description names the same buffer each time, as a
// repeated request of netd does.
static struct ctt_netadapter_pool g_txPool;
static struct ctt_netadapter_pool g_rxPool;

static void
__CreatePools(void)
{
    g_txPool = __PoolDescription(2048, 4, 30, GrantTokenScopeRead | GrantTokenScopeWrite);
    g_rxPool = __PoolDescription(2048, 4, 31, GrantTokenScopeRead | GrantTokenScopeWrite);
}

// Opens a session through the request handler, with the values that netd uses.
static void
__OpenRequest(
    _In_ struct gracht_message* message,
    _In_ uuid_t                 deviceId,
    _In_ uint64_t               features)
{
    ctt_netadapter_open_invocation(
        message,
        deviceId,
        0,
        features,
        ETHERNET_MTU,
        CTT_NETADAPTER_RX_FILTER_UNICAST | CTT_NETADAPTER_RX_FILTER_BROADCAST,
        &g_txPool,
        &g_rxPool
    );
}

static oserr_t
__OpenWith(
    _In_ EthernetDevice_t*                 device,
    _In_ struct gracht_message*            message,
    _In_ uint64_t                          features,
    _In_ const struct ctt_netadapter_pool* transmitPool,
    _In_ const struct ctt_netadapter_pool* receivePool)
{
    struct EthernetOpenRequest request = {
        .Features = features,
        .Mtu = ETHERNET_MTU,
        .Filter = CTT_NETADAPTER_RX_FILTER_UNICAST | CTT_NETADAPTER_RX_FILTER_BROADCAST,
        .Pools = { transmitPool, receivePool }
    };
    return EthernetOpen(device, message, &request);
}

static oserr_t
__Open(
    _In_ EthernetDevice_t*      device,
    _In_ struct gracht_message* message,
    _In_ uint64_t               features)
{
    return __OpenWith(device, message, features, &g_txPool, &g_rxPool);
}

static unsigned g_batchEnds;
static unsigned g_submissionsAtBatchEnd;

static void
__BatchEnd(
    _In_ EthernetDevice_t* device)
{
    (void)device;
    g_batchEnds++;
    g_submissionsAtBatchEnd = g_submissions;
}

// The optional BatchEnd callback, and what a MAC can ask about a pool and an
// accepted packet when another program moves its frames.
static void
__TestBatchEndAndPoolMemory(void)
{
    EthernetDevice_t device = {0};
    const struct ctt_netadapter_admission* admissions;
    struct ctt_netadapter_packet packets[3] = {0};
    struct ctt_netadapter_ack ack = {0};
    struct EthernetPoolMemory memory;
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 3};
    const struct EthernetOperations operations = {
        .Submit = __Submit, .Stop = __Stop, .Prepare = __Prepare,
        .ReadLink = __ReadLink, .BatchEnd = __BatchEnd
    };
    EthernetPool_t* pool;
    unsigned submissions = g_submissions;
    uint32_t slotIndex = 99;
    uint32_t offset = 99;
    uint32_t i;

    device.Operations = &operations;
    assert(EthernetRegister(&device, 12, mac, &g_configuration) == OS_EOK);
    pool = &device.Common->Session.Pools[0];
    device.Common->Link.status = CTT_NETADAPTER_LINK_STATUS_UP;
    device.Common->QueuesPrepared = true;
    device.Common->Session.State = ETHERNET_RUNNING;
    pool->Mapped = true;
    pool->Direction = CTT_NETADAPTER_DIRECTION_TX;
    pool->Description.slot_size = 2048;
    pool->Description.slot_count = 4;
    for (i = 0; i < 4; ++i) {
        pool->Slots[i].Pool = pool;
    }

    // The second packet names a slot the pool does not have. BatchEnd comes
    // once, after the last Submit, also with a refused packet in the batch.
    g_batchEnds = 0;
    for (i = 0; i < 3; ++i) {
        packets[i] = (struct ctt_netadapter_packet) { .id = {0, i, 1}, .length = 60 };
    }
    packets[1].id.slot_id = 9;
    assert(EthernetAdmitBatch(&device, 1, &ack, packets, 3, CTT_NETADAPTER_DIRECTION_TX, &admissions) == OS_EOK);
    assert(admissions[0].status == OS_EOK && admissions[1].status != OS_EOK && admissions[2].status == OS_EOK);
    assert(g_submissions == submissions + 2);
    assert(g_batchEnds == 1 && g_submissionsAtBatchEnd == submissions + 2);

    // The same batch again is answered from the saved results. Nothing is
    // submitted, so the MAC is not told either.
    assert(EthernetAdmitBatch(&device, 1, &ack, packets, 3, CTT_NETADAPTER_DIRECTION_TX, &admissions) == OS_EOK);
    assert(g_submissions == submissions + 2 && g_batchEnds == 1);

    // A batch whose packets are all refused still ends.
    for (i = 0; i < 3; ++i) {
        packets[i].id = (struct ctt_netadapter_packet_id) {0, 9, 2};
    }
    assert(EthernetAdmitBatch(&device, 2, &ack, packets, 3, CTT_NETADAPTER_DIRECTION_TX, &admissions) == OS_EOK);
    assert(admissions[0].status != OS_EOK && admissions[2].status != OS_EOK);
    assert(g_submissions == submissions + 2 && g_batchEnds == 2 && g_submissionsAtBatchEnd == submissions + 2);

    // A batch that is refused as a whole, here for its ID, never started.
    assert(EthernetAdmitBatch(&device, 7, &ack, packets, 3, CTT_NETADAPTER_DIRECTION_TX, &admissions) == OS_EBUSY);
    assert(admissions == NULL && g_batchEnds == 2);

    // An accepted packet tells its slot and where its frame starts in it.
    packets[0] = (struct ctt_netadapter_packet) { .id = {0, 3, 1}, .data_offset = 64, .length = 60 };
    assert(EthernetAdmitBatch(&device, 3, &ack, packets, 1, CTT_NETADAPTER_DIRECTION_TX, &admissions) == OS_EOK);
    assert(admissions[0].status == OS_EOK && g_batchEnds == 3);
    EthernetPacketPosition(&pool->Slots[3], &slotIndex, &offset);
    assert(slotIndex == 3 && offset == 64);

    // The pool of a direction: the handle of its memory, where slot 0 starts
    // in it, and the slot layout. A direction without a pool is an error.
    pool->Memory.ID = 31;
    pool->BufferOffset = 4096;
    memset(&memory, 0xA5, sizeof(memory));
    assert(EthernetPoolMemory(&device, false, &memory) == OS_EOK);
    assert(memory.Handle == 31 && memory.Offset == 4096 && memory.SlotSize == 2048 && memory.SlotCount == 4);
    memset(&memory, 0xA5, sizeof(memory));
    assert(EthernetPoolMemory(&device, true, &memory) == OS_ENOENT);
    assert(memory.Handle == 0 && memory.Offset == 0 && memory.SlotSize == 0 && memory.SlotCount == 0);

    // Each direction has its own pool.
    device.Common->Session.Pools[1].Mapped = true;
    device.Common->Session.Pools[1].Memory.ID = 32;
    device.Common->Session.Pools[1].Direction = CTT_NETADAPTER_DIRECTION_RX;
    device.Common->Session.Pools[1].Description.slot_size = 2048;
    device.Common->Session.Pools[1].Description.slot_count = 16;
    assert(EthernetPoolMemory(&device, true, &memory) == OS_EOK);
    assert(memory.Handle == 32 && memory.Offset == 0 && memory.SlotCount == 16);
    assert(EthernetPoolMemory(&device, false, &memory) == OS_EOK && memory.Handle == 31);

    assert(EthernetCleanup(&device) == OS_EOK);
}

static void
__TestTransitions(void)
{
    EthernetDevice_t device = {0};
    struct EthernetRegistrationConfig configuration = g_configuration;
    struct gracht_message message = { .client = 17 };
    struct ctt_netadapter_session identity;
    struct ctt_netadapter_session closedIdentity;
    struct ctt_netadapter_ack ack = {0};
    struct ctt_netadapter_packet packets[4] = {0};
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 2};
    const uint32_t filter = CTT_NETADAPTER_RX_FILTER_UNICAST | CTT_NETADAPTER_RX_FILTER_BROADCAST;
    const struct EthernetOperations operations = {
        .Submit = __Submit, .Stop = __Stop, .Prepare = __Prepare,
        .Start = __Start, .Poll = __Poll, .ReadLink = __ReadLink
    };
    unsigned prepares = g_prepares;
    uint32_t i;

    device.Operations = &operations;
    assert(EthernetRegister(&device, 10, mac, &configuration) == OS_EOK);
    __OpenRequest(&message, 11, 0);
    assert(g_responseStatus == OS_ENOENT);
    __OpenRequest(&message, 10, 0);
    assert(g_responseStatus == OS_EPERMISSIONS && device.Common->Session.State == ETHERNET_CLOSED);
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 42;
    ctt_netadapter_open_invocation(&message, 10, 1, 0, ETHERNET_MTU, filter, &g_txPool, &g_rxPool);
    assert(g_responseStatus == OS_ENOENT);

    // A value the MAC cannot serve is refused before anything is set up.
    __OpenRequest(&message, 10, 1);
    assert(g_responseStatus == OS_ENOTSUPPORTED && g_registrations == 0);
    ctt_netadapter_open_invocation(&message, 10, 0, 0, ETHERNET_MTU + 1, filter, &g_txPool, &g_rxPool);
    assert(g_responseStatus == OS_ENOTSUPPORTED);
    ctt_netadapter_open_invocation(&message, 10, 0, 0, ETHERNET_MTU, CTT_NETADAPTER_RX_FILTER_UNICAST,
        &g_txPool, &g_rxPool);
    assert(g_responseStatus == OS_ENOTSUPPORTED);
    assert(g_registrations == 0 && g_prepares == prepares && device.Common->Session.State == ETHERNET_CLOSED);

    device.Common->Link.sequence = 9;
    g_registrationFails = 1;
    __OpenRequest(&message, 10, 0);
    assert(g_responseStatus == OS_EOOM && device.Common->Session.State == ETHERNET_CLOSED);
    assert(device.Common->Link.sequence == 9 && g_identity.id == 0 && g_openLink.sequence == 0);
    assert(device.Common->ClosedCapacity > 0 && device.Common->ClosedCount == 0 && g_prepares == prepares);
    g_registrationFails = 0;
    __OpenRequest(&message, 10, 0);
    assert(g_responseStatus == OS_EOK && device.Common->Session.State == ETHERNET_PREPARED);
    assert(g_identity.id != 0 && g_identity.generation == 12 && g_openLink.sequence == 1);
    assert(g_prepares == prepares + 1 && device.Common->QueuesPrepared);
    assert(device.Common->Session.Pools[0].Mapped && device.Common->Session.Pools[1].Mapped);
    identity = g_identity;

    // A repeat returns the session as it is now, and prepares nothing again.
    device.Common->Link.sequence = 4;
    __OpenRequest(&message, 10, 0);
    assert(g_responseStatus == OS_EOK && g_identity.id == identity.id && g_openLink.sequence == 4);
    assert(g_prepares == prepares + 1);
    message.security.principal++;
    __OpenRequest(&message, 10, 0);
    assert(g_responseStatus == OS_EBUSY);
    ctt_netadapter_start_invocation(&message, &identity);
    assert(g_responseStatus == OS_ENOENT);
    message.security.principal--;

    // The start needs the minimum of receive slots. Nothing is sent before it.
    for (i = 0; i < 4; ++i) {
        packets[i].id = (struct ctt_netadapter_packet_id){0, i, 1};
        packets[i].length = ETHERNET_FRAME_SIZE;
    }
    ctt_netadapter_start_invocation(&message, &identity);
    assert(g_responseStatus == OS_EBUSY && g_starts == 0);
    ctt_netadapter_submit_tx_batch_invocation(&message, &identity, 1, &ack, packets, 1);
    assert(g_batchStatus == OS_EBUSY && device.Common->Session.Progress.consumed_batch_id == 0);
    ctt_netadapter_post_rx_batch_invocation(&message, &identity, 1, &ack, packets, 3);
    assert(g_batchStatus == OS_EOK && device.Common->Session.Outstanding[1] == 3);
    ctt_netadapter_start_invocation(&message, &identity);
    assert(g_responseStatus == OS_EBUSY && g_starts == 0);
    ctt_netadapter_post_rx_batch_invocation(&message, &identity, 2, &ack, &packets[3], 1);
    assert(device.Common->Session.Outstanding[1] == 4);
    ctt_netadapter_start_invocation(&message, &identity);
    assert(g_responseStatus == OS_EOK && device.Common->Session.State == ETHERNET_RUNNING && g_starts == 1);
    ctt_netadapter_start_invocation(&message, &identity);
    assert(g_responseStatus == OS_EOK && g_starts == 1);

    // A close that fails keeps the session and every slot. New work is refused.
    g_stopFails = 1;
    ctt_netadapter_close_invocation(&message, &identity);
    assert(g_responseStatus == OS_ETIMEOUT && device.Common->Session.State == ETHERNET_STOPPING);
    assert(device.Common->Session.Outstanding[1] == 4 && device.Common->ClosedCount == 0);
    ctt_netadapter_start_invocation(&message, &identity);
    assert(g_responseStatus == OS_EBUSY && g_starts == 1);
    ctt_netadapter_post_rx_batch_invocation(&message, &identity, 3, &ack, packets, 1);
    assert(g_batchStatus == OS_EBUSY);
    // A batch that was answered before is still answered, and not queued again.
    ctt_netadapter_post_rx_batch_invocation(&message, &identity, 2, &ack, &packets[3], 1);
    assert(g_batchStatus == OS_EOK && device.Common->Session.Outstanding[1] == 4);
    g_stopFails = 0;
    g_releaseFails = 1;
    ctt_netadapter_close_invocation(&message, &identity);
    assert(g_responseStatus == OS_EBUSY && device.Common->Session.State == ETHERNET_STOPPING);
    assert(device.Common->ClosedCount == 0);
    g_releaseFails = 0;
    ctt_netadapter_close_invocation(&message, &identity);
    assert(g_responseStatus == OS_EOK && device.Common->Session.State == ETHERNET_CLOSED);
    assert(device.Common->ClosedCount == 1);
    ctt_netadapter_close_invocation(&message, &identity);
    assert(g_responseStatus == OS_EOK && device.Common->ClosedCount == 1);
    __OpenRequest(&message, 10, 0);
    assert(g_responseStatus == OS_ENOENT && device.Common->Session.State == ETHERNET_CLOSED);

    closedIdentity = identity;
    message.client++;
    __OpenRequest(&message, 10, 0);
    assert(g_responseStatus == OS_EOK && g_identity.id == identity.id + 1);
    // Nothing of the last session is left.
    assert(device.Common->Session.Outstanding[1] == 0 && device.Common->Session.Pools[1].Slots[3].Sequence == 0);
    identity = g_identity;
    message.client--;
    ctt_netadapter_close_invocation(&message, &closedIdentity);
    assert(g_responseStatus == OS_EOK && device.Common->Session.Identity.id == identity.id);
    message.client++;
    ctt_netadapter_close_invocation(&message, &identity);
    assert(g_responseStatus == OS_EOK && device.Common->Session.State == ETHERNET_CLOSED);
    EthernetUnregister(&device);
    assert(EthernetCleanup(&device) == OS_EOK);

    // A failed start leaves the session prepared, but it can only be closed.
    device = (EthernetDevice_t){0};
    device.Operations = &operations;
    // Exercise the start callback failure independently of RX admission.
    configuration.MinRxSlots = 0;
    assert(EthernetRegister(&device, 10, mac, &configuration) == OS_EOK);
    device.Common->Session.State = ETHERNET_PREPARED;
    g_startResult = OS_EDEVFAULT;
    assert(EthernetStart(&device) == OS_EDEVFAULT);
    assert(device.Common->Session.Fault != OS_EOK && device.Common->Session.State == ETHERNET_PREPARED);
    assert(EthernetStart(&device) == OS_EBUSY);
    g_startResult = OS_EOK;
    assert(EthernetCleanup(&device) == OS_EOK);
}

static void
__TestRegistration(void)
{
    const struct EthernetOperations operations = { .Start = __Start, .Stop = __Stop };
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 5};
    const uint32_t minimums[] = {0, 1, 8, ETHERNET_SLOTS};
    // Zero is what a driver gets that does not name a medium.
    const struct {
        enum ctt_netadapter_medium Registered;
        enum ctt_netadapter_medium Reported;
    } mediums[] = {
        {0, CTT_NETADAPTER_MEDIUM_WIRED},
        {CTT_NETADAPTER_MEDIUM_WIRED, CTT_NETADAPTER_MEDIUM_WIRED},
        {CTT_NETADAPTER_MEDIUM_VIRTUAL, CTT_NETADAPTER_MEDIUM_VIRTUAL}
    };
    struct EthernetRegistrationConfig configuration = {0};
    EthernetDevice_t device = { .Operations = &operations };
    struct gracht_message message = {0};
    unsigned starts;
    size_t i;

    // Reject an impossible requirement before allocation or publication.
    g_callocFails = 1;
    configuration.MinRxSlots = ETHERNET_SLOTS + 1;
    assert(EthernetRegister(&device, 13, mac, &configuration) == OS_EINVALPARAMS);
    assert(device.Common == NULL && EthernetFindDevice(13) == NULL);
    configuration.MinRxSlots = UINT32_MAX;
    assert(EthernetRegister(&device, 13, mac, &configuration) == OS_EINVALPARAMS);
    assert(device.Common == NULL && EthernetFindDevice(13) == NULL);
    assert(EthernetCleanup(&device) == OS_EOK);
    g_callocFails = 0;

    for (i = 0; i < sizeof(minimums) / sizeof(minimums[0]); ++i) {
        configuration.MinRxSlots = minimums[i];
        assert(EthernetRegister(&device, 13, mac, &configuration) == OS_EOK);
        assert(EthernetFindDevice(13) == &device);

        // Registration copies the requirement; caller storage can be reused.
        configuration.MinRxSlots = UINT32_MAX;
        ctt_netadapter_get_info_invocation(&message, 13, 0);
        assert(g_responseStatus == OS_EOK && g_info.min_rx_slots == minimums[i]);
        assert(g_info.max_slots_per_pool == ETHERNET_SLOTS);
        assert(g_info.max_batch_size == ETHERNET_BATCH);
        assert(g_info.max_pending_batches == ETHERNET_WINDOW);
        assert(g_info.max_unacked_completions == ETHERNET_JOURNAL);

        device.Common->Session.State = ETHERNET_PREPARED;
        starts = g_starts;
        if (minimums[i] != 0) {
            device.Common->Session.Outstanding[1] = minimums[i] - 1;
            assert(EthernetStart(&device) == OS_EBUSY);
            assert(g_starts == starts && device.Common->Session.State == ETHERNET_PREPARED);
        }
        device.Common->Session.Outstanding[1] = minimums[i];
        assert(EthernetStart(&device) == OS_EOK);
        assert(g_starts == starts + 1 && device.Common->Session.State == ETHERNET_RUNNING);
        assert(EthernetCleanup(&device) == OS_EOK);
        assert(device.Common == NULL && EthernetFindDevice(13) == NULL);
    }

    configuration.MinRxSlots = 0;
    for (i = 0; i < sizeof(mediums) / sizeof(mediums[0]); ++i) {
        configuration.Medium = mediums[i].Registered;
        assert(EthernetRegister(&device, 13, mac, &configuration) == OS_EOK);
        ctt_netadapter_get_info_invocation(&message, 13, 0);
        assert(g_responseStatus == OS_EOK && g_info.medium == mediums[i].Reported);
        assert(EthernetCleanup(&device) == OS_EOK);
    }
}

static void
__TestCleanup(void)
{
    const struct EthernetOperations operations = {
        .Submit = __Submit,
        .Stop = __Stop,
        .Prepare = __Prepare
    };
    EthernetDevice_t device = { .Operations = &operations };
    struct EthernetAdapterState* common;
    EthernetPool_t* pool;
    EthernetPool_t* incomplete;
    EthernetClosedSession_t* closed;
    struct gracht_message message = { .client = 37 };
    struct ctt_netadapter_packet packet = {
        .id = {0, 0, 1}, .length = 60, .data_offset = 7
    };
    struct ctt_netadapter_ack ack = {0};
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 4};
    unsigned stops = g_stops;

    // Teardown must also work before common registration can allocate state.
    assert(EthernetCleanup(&device) == OS_EOK && g_stops == stops);
    g_stopFails = 1;
    assert(EthernetQueuesReset(&device) == OS_ETIMEOUT);
    g_stopFails = 0;
    assert(EthernetQueuesReset(&device) == OS_EOK);
    g_callocFails = 1;
    assert(EthernetRegister(&device, 12, mac, &g_configuration) == OS_EOOM);
    assert(device.Common == NULL && EthernetFindDevice(12) == NULL);
    assert(EthernetCleanup(&device) == OS_EOK);
    g_callocFails = 0;
    assert(EthernetRegister(&device, 12, mac, &g_configuration) == OS_EOK);

    // Keep close history from an earlier session while a new one has packets.
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 42;
    assert(__Open(&device, &message, 0) == OS_EOK);
    assert(EthernetClose(&device) == OS_EOK);
    message.client++;
    assert(__Open(&device, &message, 0) == OS_EOK);
    // The rest of the test brings its own pools.
    assert(EthernetPoolsDetach(&device) == OS_EOK);
    device.Common->QueuesPrepared = false;
    g_releasedPools = 0;
    common = device.Common;
    closed = common->Closed;
    g_trackedCommon = common;
    g_trackedClosed = closed;
    assert(common->ClosedCount == 1);
    pool = &common->Session.Pools[0];
    pool->Memory.Payload = calloc(1, 2048);
    pool->AliasGeometry.Entries = malloc(sizeof(SHMSG_t));
    assert(pool->Memory.Payload && pool->AliasGeometry.Entries);
    pool->Mapped = true;
    pool->Direction = CTT_NETADAPTER_DIRECTION_TX;
    pool->Description.slot_size = 2048;
    pool->Description.slot_count = 1;
    pool->Slots[0].Pool = pool;
    common->Session.State = ETHERNET_RUNNING;
    common->Link.status = CTT_NETADAPTER_LINK_STATUS_UP;
    assert(EthernetQueuesPrepare(&device) == OS_EOK);
    EthernetSubmit(&device, 1, &ack, &packet, 1, CTT_NETADAPTER_DIRECTION_TX);
    assert(g_admission == OS_EOK && pool->Slots[0].Owned);
    assert(EthernetPacketLength(&pool->Slots[0]) == 60);
    assert(EthernetPacketBytes(&pool->Slots[0]) == (uint8_t*)pool->Memory.Payload + 7);
    assert(!EthernetPacketIsReceive(&pool->Slots[0]));
    EthernetReportReceiveDrop(&device, EthernetReceiveFiltered);
    EthernetReportReceiveDrop(&device, EthernetReceiveNoBuffer);
    EthernetReportReceiveDrop(&device, EthernetReceiveError);
    assert(common->Session.Counters.rx_dropped == 1);
    assert(common->Session.Counters.rx_no_buffer == 1);
    assert(common->Session.Counters.rx_errors == 1);

    // A failed attach can leave a handle and geometry in a pool that is not mapped.
    incomplete = &common->Session.Pools[1];
    incomplete->Memory.Payload = calloc(1, 2048);
    incomplete->AliasGeometry.Entries = malloc(sizeof(SHMSG_t));
    assert(incomplete->Memory.Payload && incomplete->AliasGeometry.Entries);
    assert(!incomplete->Mapped);
    stops = g_stops;
    g_stopFails = 1;
    assert(EthernetCleanup(&device) == OS_ETIMEOUT);
    assert(EthernetFindDevice(12) == NULL && device.Common == common);
    assert(!common->Registered && common->QueuesPrepared);
    assert(pool->Mapped && pool->Slots[0].Owned && g_releasedPools == 0);
    assert(common->Closed == closed && common->ClosedCount == 1);
    assert(common->Session.Progress.highest_completion_sequence == 0);
    assert(g_commonFrees == 0 && g_closedFrees == 0);

    // Successful stop cancels once; a later SHM error keeps remaining state.
    g_stopFails = 0;
    g_releaseFailureHandle = &incomplete->Memory;
    assert(EthernetCleanup(&device) == OS_EBUSY);
    assert(device.Common == common && !common->QueuesPrepared);
    assert(!pool->Slots[0].Owned && !pool->Memory.Payload && !pool->AliasGeometry.Entries);
    assert(incomplete->Memory.Payload && incomplete->AliasGeometry.Entries);
    assert(common->Session.Outstanding[0] == 0 && g_releasedPools == 1);
    assert(common->Session.Progress.highest_completion_sequence == 1);
    assert(common->Session.Journal[0].status == CTT_NETADAPTER_COMPLETION_STATUS_CANCELLED);
    assert(common->Closed == closed && common->ClosedCount == 1);
    assert(EthernetCleanup(&device) == OS_EBUSY);
    assert(g_stops == stops + 2 && g_releasedPools == 1);
    assert(common->Session.Progress.highest_completion_sequence == 1);
    assert(g_commonFrees == 0 && g_closedFrees == 0);
    g_releaseFailureHandle = NULL;
    assert(EthernetCleanup(&device) == OS_EOK);
    assert(device.Common == NULL && g_releasedPools == 2);
    assert(EthernetCleanup(&device) == OS_EOK);
    assert(g_stops == stops + 2 && g_releasedPools == 2);
    assert(g_commonFrees == 1 && g_closedFrees == 1);
    g_trackedCommon = NULL;
    g_trackedClosed = NULL;

    // Reusing the handle starts clean. Failed Prepare still requires MAC stop.
    assert(EthernetRegister(&device, 12, mac, &g_configuration) == OS_EOK);
    assert(device.Common->Session.State == ETHERNET_CLOSED && !device.Common->Closed);
    g_prepareResult = OS_EDEVFAULT;
    assert(EthernetQueuesPrepare(&device) == OS_EDEVFAULT);
    assert(EthernetCleanup(&device) == OS_EOK);
    assert(device.Common == NULL && g_stops == stops + 3);
    g_prepareResult = OS_EOK;
}

static void
__TestJournalSelection(void)
{
    EthernetDevice_t device = {0};
    struct ctt_netadapter_completion records[ETHERNET_BATCH];
    struct ctt_netadapter_ack ack = {0};
    struct gracht_message message = { .client = 27 };
    struct ctt_netadapter_session identity = {50, 12};
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 3};
    const struct EthernetOperations operations = { .Poll = __Poll, .Stop = __Stop };
    uint64_t retired = ETHERNET_JOURNAL - 2;
    uint64_t highest = ETHERNET_JOURNAL + ETHERNET_BATCH + 3;
    uint64_t sequence;
    uint32_t count;
    unsigned polls;

    device.Operations = &operations;
    assert(EthernetRegister(&device, 11, mac, &g_configuration) == OS_EOK);
    device.Common->QueuesPrepared = true;
    device.Common->Session.State = ETHERNET_RUNNING;
    device.Common->Session.Owner = message.client;
    device.Common->Session.Principal = 42;
    device.Common->Session.Identity = identity;
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 42;
    device.Common->Session.Progress.retired_completion_sequence = retired;
    device.Common->Session.Progress.highest_completion_sequence = highest;
    for (sequence = retired + 1; sequence <= highest; ++sequence) {
        device.Common->Session.Journal[(sequence - 1) % ETHERNET_JOURNAL].completion_sequence = sequence;
    }

    assert(EthernetReadCompletions(&device, retired, ETHERNET_BATCH, records, &count) == OS_EOK);
    assert(count == ETHERNET_BATCH && records[0].completion_sequence == retired + 1);
    assert(records[count - 1].completion_sequence == retired + count);
    assert(EthernetReadCompletions(&device, highest, 1, records, &count) == OS_EOK && count == 0);
    assert(EthernetReadCompletions(&device, retired - 1, 1, records, &count) == OS_ENOENT && count == 0);
    assert(EthernetReadCompletions(&device, highest + 1, 1, records, &count) == OS_EINVALPARAMS && count == 0);
    assert(EthernetReadCompletions(&device, retired, 0, records, &count) == OS_EINVALPARAMS && count == 0);
    assert(EthernetReadCompletions(&device, retired, ETHERNET_BATCH + 1, records, &count) == OS_EINVALPARAMS);

    g_completions = 0;
    g_completionEvents = 0;
    EthernetPushCompletions(&device, retired);
    assert(g_completions == ETHERNET_BATCH && g_completionEvents == 1);
    assert(device.Common->Session.Progress.retired_completion_sequence == retired);
    g_completions = 0;
    g_completionEvents = 0;
    g_completionFails = 0;
    EthernetPushCompletions(&device, retired);
    assert(g_completions == highest - retired && g_completionEvents == 2);
    assert(g_firstCompletion == retired + 1 && g_lastCompletion == highest);
    g_completionFails = 1;

    polls = g_polls;
    ctt_netadapter_drain_invocation(&message, &identity, 1, retired, ETHERNET_BATCH, &ack);
    assert(g_polls == polls + 1 && g_drainEvents == 1);
    assert(g_drain.Status == OS_EOK && g_drain.Count == ETHERNET_BATCH && g_drain.Highest == highest);
    assert(device.Common->Session.Progress.retired_completion_sequence == retired);
    ack.through_completion_sequence = highest;
    ctt_netadapter_drain_invocation(&message, &identity, 1, retired, ETHERNET_BATCH, &ack);
    assert(g_polls == polls + 1 && g_drainEvents == 1);
    assert(device.Common->Session.Progress.retired_completion_sequence == retired);
    ctt_netadapter_drain_invocation(&message, &identity, 2, retired, ETHERNET_BATCH, &ack);
    assert(g_drainEvents == 2 && g_drain.Status == OS_ENOENT && g_drain.Count == 0);
    assert(device.Common->Session.Progress.retired_completion_sequence == highest);
    ack.through_completion_sequence++;
    ctt_netadapter_drain_invocation(&message, &identity, 3, highest, ETHERNET_BATCH, &ack);
    assert(g_drainEvents == 3 && g_drain.Status == OS_EINVALPARAMS && g_drain.Count == 0);
    assert(device.Common->Session.Progress.retired_completion_sequence == highest);
    assert(EthernetCleanup(&device) == OS_EOK);
}

static void
__ReadNewLink(
    _In_ EthernetDevice_t* device)
{
    assert(EthernetReadConfiguration(device) == OS_EOK);
}

static void
__FindFault(
    _In_ EthernetDevice_t* device)
{
    EthernetFault(device, OS_ETIMEOUT);
}

/**
 * The end of a drain tells the client the link and the fault that the session has
 * after the poll of the drain. The events about them are not needed for that.
 */
static void
__TestDrainState(void)
{
    const struct EthernetOperations operations = { .Poll = __Poll, .Stop = __Stop, .ReadLink = __ReadLink };
    const uint8_t                   mac[6] = {2, 0, 0, 0, 0, 8};
    EthernetDevice_t                device = { .Operations = &operations };
    struct gracht_message           message = { .client = 28 };
    struct ctt_netadapter_session   identity = {51, 12};
    struct ctt_netadapter_ack       ack = {0};
    struct ctt_netadapter_ack       invalid = {9, 9};
    unsigned                        polls;
    unsigned                        faults = g_faults;

    assert(EthernetRegister(&device, 16, mac, &g_configuration) == OS_EOK);
    device.Common->QueuesPrepared = true;
    device.Common->Session.State = ETHERNET_RUNNING;
    device.Common->Session.Owner = message.client;
    device.Common->Session.Principal = 42;
    device.Common->Session.Identity = identity;
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 42;

    // No packet is with the MAC. The drain is answered like any other.
    polls = g_polls;
    ctt_netadapter_drain_invocation(&message, &identity, 1, 0, ETHERNET_BATCH, &ack);
    assert(g_polls == polls + 1 && g_drain.Status == OS_EOK && g_drain.Count == 0);
    assert(g_drainLink.sequence == 1 && g_drainLink.status == CTT_NETADAPTER_LINK_STATUS_DOWN);
    assert(g_drainFault == OS_EOK);

    // The poll of the drain sees the cable come in. The answer has the new link.
    g_linkStatus = OS_EOK;
    g_link = (struct PhyLink){ .Speed = 100, .FullDuplex = 0, .Carrier = 1 };
    g_pollAction = __ReadNewLink;
    ctt_netadapter_drain_invocation(&message, &identity, 2, 0, ETHERNET_BATCH, &ack);
    assert(g_drainLink.sequence == 2 && g_drainLink.status == CTT_NETADAPTER_LINK_STATUS_UP);
    assert(g_drainLink.duplex == CTT_NETADAPTER_DUPLEX_HALF && g_drainLink.speed_bps == 100000000);
    assert(g_drainFault == OS_EOK);

    // The poll of the drain finds a fault. The same answer has its status, and so
    // has each one after it, also the answer to a drain that is refused. The first
    // fault stays. A session with a fault is not polled.
    g_pollAction = __FindFault;
    ctt_netadapter_drain_invocation(&message, &identity, 3, 0, ETHERNET_BATCH, &ack);
    assert(g_drainFault == OS_ETIMEOUT && g_faults == faults + 1);
    EthernetFault(&device, OS_EDEVFAULT);
    polls = g_polls;
    ctt_netadapter_drain_invocation(&message, &identity, 4, 0, ETHERNET_BATCH, &invalid);
    assert(g_drain.Status == OS_EINVALPARAMS && g_drainFault == OS_ETIMEOUT);
    assert(g_drainLink.sequence == 2 && g_drainLink.status == CTT_NETADAPTER_LINK_STATUS_UP);
    assert(g_polls == polls && g_faults == faults + 1);
    g_pollAction = NULL;
    g_link = (struct PhyLink){0};
    assert(EthernetCleanup(&device) == OS_EOK);
}

// The MAC side of the DMA test: a receive slot is given to the card the way
// GENET does it, with the status block in front of the frame.
static oserr_t
__SubmitWithDma(
    _In_ EthernetDevice_t* device,
    _In_ EthernetSlot_t*   slot)
{
    uint64_t address;

    g_submissions++;
    if (!EthernetPacketIsReceive(slot)) {
        return OS_EOK;
    }
    return EthernetPacketBeginDma(slot, 66, 1584, &address);
}

/**
 * Layout requirements and checksum features reach the client in get_info,
 * open negotiates features, and admission checks packets against both.
 */
static void
__TestLayoutAndChecksums(void)
{
    const uint64_t both = CTT_NETADAPTER_FEATURE_TX_CHECKSUM | CTT_NETADAPTER_FEATURE_RX_CHECKSUM;
    const struct EthernetOperations operations = {
        .Submit = __Submit, .Stop = __Stop, .Prepare = __Prepare, .Start = __Start, .Poll = __Poll
    };
    struct EthernetRegistrationConfig configuration = {
        .MinRxSlots = 1, .Headroom = 66, .Tailroom = 4, .BufferAlignment = 2,
        .Features = CTT_NETADAPTER_FEATURE_TX_CHECKSUM | CTT_NETADAPTER_FEATURE_RX_CHECKSUM
    };
    EthernetDevice_t          device = { .Operations = &operations };
    struct gracht_message     message = { .client = 61 };
    struct ctt_netadapter_ack ack = {0};
    struct ctt_netadapter_packet tx = { .id = {0, 0, 1}, .data_offset = 66, .length = 60 };
    struct ctt_netadapter_packet rx = { .id = {0, 0, 1}, .data_offset = 66, .length = ETHERNET_FRAME_SIZE };
    struct EthernetTxChecksum checksum;
    struct EthernetRxChecksum result = {
        CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED | CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE,
        0xBEEF
    };
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 6};
    EthernetPool_t* pools;
    uint64_t        batch = 0;

    // Bad layouts and unknown features never publish the adapter.
    configuration.BufferAlignment = 3;
    assert(EthernetRegister(&device, 14, mac, &configuration) == OS_EINVALPARAMS && !device.Common);
    configuration.BufferAlignment = 2;
    configuration.Headroom = ETHERNET_ROOM_MAX + 1;
    assert(EthernetRegister(&device, 14, mac, &configuration) == OS_EINVALPARAMS && !device.Common);
    configuration.Headroom = 66;
    configuration.Features |= CTT_NETADAPTER_FEATURE_PROMISCUOUS;
    assert(EthernetRegister(&device, 14, mac, &configuration) == OS_ENOTSUPPORTED && !device.Common);
    configuration.Features = both;
    assert(EthernetRegister(&device, 14, mac, &configuration) == OS_EOK);
    ctt_netadapter_get_info_invocation(&message, 14, 0);
    assert(g_info.required_headroom == 66 && g_info.required_tailroom == 4 && g_info.buffer_alignment == 2);
    assert(g_info.supported_features == both);

    // Open enables only offered features. A repeat must ask for the same ones.
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 42;
    __OpenRequest(&message, 14, both | CTT_NETADAPTER_FEATURE_PROMISCUOUS);
    assert(g_responseStatus == OS_ENOTSUPPORTED && device.Common->Session.State == ETHERNET_CLOSED);
    __OpenRequest(&message, 14, CTT_NETADAPTER_FEATURE_TX_CHECKSUM);
    assert(g_responseStatus == OS_EOK && g_openFeatures == CTT_NETADAPTER_FEATURE_TX_CHECKSUM);
    assert(EthernetFeatureEnabled(&device, CTT_NETADAPTER_FEATURE_TX_CHECKSUM));
    assert(!EthernetFeatureEnabled(&device, CTT_NETADAPTER_FEATURE_RX_CHECKSUM));
    __OpenRequest(&message, 14, both);
    assert(g_responseStatus == OS_EINVALPARAMS && device.Common->Session.Features == CTT_NETADAPTER_FEATURE_TX_CHECKSUM);
    __OpenRequest(&message, 14, CTT_NETADAPTER_FEATURE_TX_CHECKSUM);
    assert(g_responseStatus == OS_EOK && g_openFeatures == CTT_NETADAPTER_FEATURE_TX_CHECKSUM);

    // Two pools whose buffers start on a page, as netd lays them out.
    assert(EthernetPoolsDetach(&device) == OS_EOK);
    pools = device.Common->Session.Pools;
    for (int i = 0; i < 2; i++) {
        pools[i].Mapped = true;
        pools[i].Direction = i ? CTT_NETADAPTER_DIRECTION_RX : CTT_NETADAPTER_DIRECTION_TX;
        pools[i].Description.slot_size = 2048;
        pools[i].Description.slot_count = 2;
        pools[i].Memory.Payload = aligned_alloc(TEST_PAGE_SIZE, 4096);
        pools[i].Slots[0].Pool = pools[i].Slots[1].Pool = &pools[i];
    }
    device.Common->Session.State = ETHERNET_RUNNING;
    device.Common->Link.status = CTT_NETADAPTER_LINK_STATUS_UP;

    // Each case gets a fresh slot sequence. The admission result is checked.
#define ADMIT(packet, direction, expected) do {                          \
        (packet).id.submission_sequence++;                              \
        EthernetSubmit(&device, ++batch, &ack, &(packet), 1, direction); \
        assert(g_batchStatus == OS_EOK && g_admission == (expected));   \
        ack.through_batch_id = batch;                                   \
    } while (0)

    // The frame must leave the MAC's headroom free and keep its alignment.
    tx.data_offset = 64;
    ADMIT(tx, CTT_NETADAPTER_DIRECTION_TX, OS_EINVALPARAMS);
    tx.data_offset = 67;
    ADMIT(tx, CTT_NETADAPTER_DIRECTION_TX, OS_EINVALPARAMS);
    // A short frame needs room for its padding within the slot.
    tx.data_offset = 2048 - 58;
    tx.length = 20;
    ADMIT(tx, CTT_NETADAPTER_DIRECTION_TX, OS_EINVALPARAMS);
    tx.data_offset = 66;
    tx.length = 60;

    // Checksum requests need the flag, the feature and a field in the frame.
    tx.checksum_start = 34;
    ADMIT(tx, CTT_NETADAPTER_DIRECTION_TX, OS_EINVALPARAMS);
    tx.flags = CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM;
    tx.checksum_start = 13;
    ADMIT(tx, CTT_NETADAPTER_DIRECTION_TX, OS_EINVALPARAMS);
    tx.checksum_start = 34;
    tx.checksum_offset = 25;
    ADMIT(tx, CTT_NETADAPTER_DIRECTION_TX, OS_EINVALPARAMS);
    tx.checksum_offset = 6;
    tx.flags |= 4;
    ADMIT(tx, CTT_NETADAPTER_DIRECTION_TX, OS_EINVALPARAMS);
    tx.flags = CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM | CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM_UDP;
    ADMIT(tx, CTT_NETADAPTER_DIRECTION_TX, OS_EOK);
    assert(EthernetPacketTxChecksum(&pools[0].Slots[0], &checksum));
    assert(checksum.Start == 34 && checksum.Offset == 6 && checksum.Udp);
    assert(EthernetPacketSpace(&pools[0].Slots[0]) == 2048 - 66);
    EthernetComplete(&device, &pools[0].Slots[0], OS_EOK, 60);

    // RX descriptors carry no checksum request and need the MAC's tailroom.
    rx.flags = CTT_NETADAPTER_PACKET_FLAG_TX_CHECKSUM;
    rx.checksum_start = 34;
    ADMIT(rx, CTT_NETADAPTER_DIRECTION_RX, OS_EINVALPARAMS);
    rx.flags = 0;
    rx.checksum_start = 0;
    rx.data_offset = 2048 - ETHERNET_FRAME_SIZE - 3;
    ADMIT(rx, CTT_NETADAPTER_DIRECTION_RX, OS_EINVALPARAMS);
    rx.data_offset = 66;
    ADMIT(rx, CTT_NETADAPTER_DIRECTION_RX, OS_EOK);
    assert(!EthernetPacketTxChecksum(&pools[1].Slots[0], &checksum) && !checksum.Start);

    // A checksum result is dropped when the session did not ask for one.
    EthernetCompleteReceive(&device, &pools[1].Slots[0], 60, &result);
    assert(!device.Common->Session.Journal[1].flags && !device.Common->Session.Journal[1].checksum);
    assert(EthernetCleanup(&device) == OS_EOK);

    // With RX_CHECKSUM the result reaches the journal. A sum without the
    // RX_CHECKSUM_COMPLETE flag does not.
    device = (EthernetDevice_t){ .Operations = &operations };
    assert(EthernetRegister(&device, 14, mac, &configuration) == OS_EOK);
    message.client++;
    assert(__Open(&device, &message, both) == OS_EOK);
    assert(EthernetPoolsDetach(&device) == OS_EOK);
    pools = device.Common->Session.Pools;
    pools[1].Mapped = true;
    pools[1].Direction = CTT_NETADAPTER_DIRECTION_RX;
    pools[1].Description.slot_size = 2048;
    pools[1].Description.slot_count = 2;
    pools[1].Memory.Payload = aligned_alloc(TEST_PAGE_SIZE, 4096);
    pools[1].Slots[0].Pool = pools[1].Slots[1].Pool = &pools[1];
    device.Common->Session.State = ETHERNET_RUNNING;
    batch = 0;
    ack = (struct ctt_netadapter_ack){0};
    rx.id.submission_sequence = 0;
    ADMIT(rx, CTT_NETADAPTER_DIRECTION_RX, OS_EOK);
    EthernetCompleteReceive(&device, &pools[1].Slots[0], 60, &result);
    assert(device.Common->Session.Journal[0].flags == result.Flags);
    assert(device.Common->Session.Journal[0].checksum == 0xBEEF);
    rx.id.slot_id = 1;
    rx.id.submission_sequence = 0;
    ADMIT(rx, CTT_NETADAPTER_DIRECTION_RX, OS_EOK);
    result.Flags = CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED;
    EthernetCompleteReceive(&device, &pools[1].Slots[1], 60, &result);
    assert(device.Common->Session.Journal[1].flags == result.Flags);
    assert(device.Common->Session.Journal[1].checksum == 0);
#undef ADMIT
    assert(EthernetCleanup(&device) == OS_EOK);
    puts("Ethernet layout, feature and checksum tests passed");
}

// The MAC reports a fault while it prepares, and goes on.
static void
__FaultInPrepare(
    _In_ EthernetDevice_t* device)
{
    EthernetFault(device, OS_ETIMEOUT);
}

/**
 * An open that fails leaves no session and keeps nothing: no pool, no mapping, no
 * prepared queue and no session ID. What cannot be released at once goes with the next
 * open or with the cleanup.
 */
static void
__TestFailedOpen(void)
{
    const struct EthernetOperations operations = {
        .Submit = __Submit, .Stop = __Stop, .Prepare = __Prepare, .Start = __Start, .Poll = __Poll,
        .ReadLink = __ReadLink
    };
    const unsigned int             readWrite = GrantTokenScopeRead | GrantTokenScopeWrite;
    const uint8_t                  mac[6] = {2, 0, 0, 0, 0, 9};
    EthernetDevice_t               device = { .Operations = &operations, .Dma = (struct DMAContext*)&g_deviceBase };
    struct gracht_message          message = { .client = 81 };
    struct ctt_netadapter_session  none = {0};
    struct ctt_netadapter_pool     pool;
    uint64_t                       identity;
    unsigned                       prepares = g_prepares;
    unsigned                       stops = g_stops;
    unsigned                       faults = g_faults;
    unsigned                       links = g_linkEvents;
    unsigned                       polls;

    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 42;
    assert(EthernetRegister(&device, 17, mac, &g_configuration) == OS_EOK);

    // The TX pool, the RX pool behind it, and one buffer for both. The MAC was not
    // prepared, so it is not stopped either.
    pool = __PoolDescription(2048, 4, 41, GrantTokenScopeRead);
    assert(__OpenWith(&device, &message, 0, &pool, &g_rxPool) == OS_EPERMISSIONS && g_liveMappings == 0);
    assert(__OpenWith(&device, &message, 0, &g_txPool, &pool) == OS_EPERMISSIONS && g_liveMappings == 0);
    assert(__OpenWith(&device, &message, 0, &g_txPool, &g_txPool) == OS_EINVALPARAMS && g_liveMappings == 0);
    // A slot across a page boundary, or one the kernel splits, cannot be one range for
    // the card. A slot in the middle of the second pool cannot be mapped.
    pool = __PoolDescription(1600, 4, 42, readWrite);
    assert(__OpenWith(&device, &message, 0, &g_txPool, &pool) == OS_EINVALPARAMS && g_liveMappings == 0);
    g_segments = 2;
    assert(__Open(&device, &message, 0) == OS_ENOTSUPPORTED && g_liveMappings == 0);
    g_segments = 1;
    g_mapCalls = 0;
    g_failMapCall = 7;
    assert(__Open(&device, &message, 0) == OS_EOOM && g_liveMappings == 0 && g_mapCalls == 7);
    g_failMapCall = 0;
    assert(g_prepares == prepares && g_stops == stops && !device.Common->QueuesPrepared);
    assert(device.Common->Session.State == ETHERNET_CLOSED && !device.Common->Session.Pools[0].Memory.Payload);

    // The MAC cannot prepare. It is stopped before the pools go, and the client hears
    // of it by the reply alone.
    g_prepareResult = OS_EDEVFAULT;
    __OpenRequest(&message, 17, 0);
    assert(g_responseStatus == OS_EDEVFAULT && g_identity.id == 0 && g_prepares == prepares + 1);
    assert(g_stops == stops + 1 && g_liveMappings == 0 && !device.Common->QueuesPrepared);
    assert(device.Common->Session.State == ETHERNET_CLOSED && device.Common->ClosedCount == 0);
    assert(EthernetFindSession(&message, &none) == NULL);

    // The MAC reports a fault while it prepares. A session with a fault could never
    // start, so the open fails with that status.
    g_prepareResult = OS_EOK;
    g_prepareAction = __FaultInPrepare;
    assert(__Open(&device, &message, 0) == OS_ETIMEOUT && g_faults == faults && g_stops == stops + 2);
    assert(device.Common->Session.State == ETHERNET_CLOSED && device.Common->Session.Fault == OS_EOK);

    // The MAC reads its link while it prepares. The reply has the new link, and no event
    // goes to a client that has no session yet.
    g_prepareAction = __ReadNewLink;
    g_link = (struct PhyLink){ .Speed = 1000, .FullDuplex = 1, .Carrier = 1 };
    g_linkStatus = OS_EOK;
    __OpenRequest(&message, 17, 0);
    identity = g_identity.id;
    assert(g_responseStatus == OS_EOK && g_linkEvents == links && g_liveMappings == 8);
    assert(g_openLink.sequence == 1 && g_openLink.status == CTT_NETADAPTER_LINK_STATUS_UP);
    g_prepareAction = NULL;

    // A repeat of the owner must ask for the same pools.
    pool = g_rxPool;
    pool.slot_count = 3;
    assert(__OpenWith(&device, &message, 0, &g_txPool, &pool) == OS_EINVALPARAMS);
    assert(__OpenWith(&device, &message, 0, &g_rxPool, &g_txPool) == OS_EINVALPARAMS);
    assert(__Open(&device, &message, 0) == OS_EOK && device.Common->Session.Identity.id == identity);
    assert(EthernetClose(&device) == OS_EOK && g_liveMappings == 0);

    // The MAC neither prepares nor stops. Nobody has a session, and both pools stay for a
    // card that may still use them. Neither a poll nor a request reaches it.
    message.client++;
    stops = g_stops;
    polls = g_polls;
    g_prepareResult = OS_EDEVFAULT;
    g_stopFails = 1;
    assert(__Open(&device, &message, 0) == OS_EDEVFAULT && g_stops == stops + 1 && g_liveMappings == 8);
    assert(device.Common->Session.State == ETHERNET_OPENING && device.Common->QueuesPrepared);
    assert(EthernetFindSession(&message, &none) == NULL && !EthernetFeatureEnabled(&device, 1));
    EthernetPoll(&device);
    assert(g_polls == polls);
    // The next open fails while the MAC does not stop, and succeeds after that.
    prepares = g_prepares;
    assert(__Open(&device, &message, 0) == OS_ETIMEOUT && g_prepares == prepares && g_liveMappings == 8);
    g_stopFails = 0;
    g_prepareResult = OS_EOK;
    message.client++;
    assert(__Open(&device, &message, 0) == OS_EOK && g_liveMappings == 8 && g_prepares == prepares + 1);
    assert(device.Common->Session.Identity.id == identity + 1 && device.Common->Session.Fault == OS_EOK);
    assert(EthernetClose(&device) == OS_EOK);

    // The device goes after an open that could not clean up. The cleanup releases it.
    message.client++;
    g_prepareResult = OS_EDEVFAULT;
    g_stopFails = 1;
    assert(__Open(&device, &message, 0) == OS_EDEVFAULT);
    assert(EthernetCleanup(&device) == OS_ETIMEOUT && g_liveMappings == 8);
    g_stopFails = 0;
    g_prepareResult = OS_EOK;
    assert(EthernetCleanup(&device) == OS_EOK && g_liveMappings == 0 && device.Common == NULL);
    g_link = (struct PhyLink){0};
    puts("Ethernet failed open tests passed");
}

/**
 * With a DMA context, an open maps every slot for the card, and a close
 * releases the mappings again.
 */
static void
__TestSlotDma(void)
{
    const struct EthernetOperations operations = {
        .Submit = __SubmitWithDma, .Stop = __Stop, .Prepare = __Prepare, .Poll = __Poll
    };
    const struct EthernetRegistrationConfig configuration = {
        .MinRxSlots = 1, .Headroom = 66, .Tailroom = 4, .BufferAlignment = 2
    };
    EthernetDevice_t             device = { .Operations = &operations, .Dma = (struct DMAContext*)&g_deviceBase };
    struct gracht_message        message = { .client = 71 };
    struct ctt_netadapter_packet rx = { .id = {0, 0, 1}, .data_offset = 66, .length = ETHERNET_FRAME_SIZE };
    struct ctt_netadapter_ack    ack = {0};
    const uint8_t                mac[6] = {2, 0, 0, 0, 0, 7};
    EthernetSlot_t*              slot;
    uint64_t                     address;
    unsigned                     faults;

    assert(EthernetRegister(&device, 15, mac, &configuration) == OS_EOK);
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 42;
    assert(__Open(&device, &message, 0) == OS_EOK);

    // Both pools are writable for the MAC, and each slot is one range for the card.
    assert(g_shmAccess == (SHM_ACCESS_READ | SHM_ACCESS_WRITE) && g_liveMappings == 8);
    for (uint32_t i = 0; i < 8; i++) {
        slot = &device.Common->Session.Pools[i / 4].Slots[i % 4];
        assert(slot->DmaState == ETHERNET_SLOT_DMA_IDLE && EthernetPacketHasDma(slot));
        assert(slot->DmaAddress == g_deviceBase + (i % 4) * 2048);
        assert(slot->Mapping->Direction == (i < 4 ? DMAToDevice : DMAFromDevice));
    }

    // The MAC opens a range that starts in the headroom. Completion ends it.
    EthernetSubmit(&device, 1, &ack, &rx, 1, CTT_NETADAPTER_DIRECTION_RX);
    assert(g_batchStatus == OS_EOK && g_admission == OS_EOK);
    slot = &device.Common->Session.Pools[1].Slots[0];
    assert(slot->DmaState == ETHERNET_SLOT_DMA_OPEN && slot->Mapping->Open);
    assert(slot->Mapping->OpenOffset == 0 && slot->Mapping->OpenLength == 1584);
    assert(EthernetPacketBeginDma(slot, 66, 1584, &address) == OS_EBUSY && !address);
    assert(EthernetPacketEndDma(slot, 1585) == OS_EINVALPARAMS);
    assert(EthernetPacketEndDma(slot, 1584) == OS_EOK && !slot->Mapping->Open);
    assert(EthernetPacketEndDma(slot, 0) == OS_ENOENT);
    assert(EthernetPacketBeginDma(slot, 67, 16, &address) == OS_EINVALPARAMS);
    assert(EthernetPacketBeginDma(slot, 0, 2048 - 66 + 1, &address) == OS_EINVALPARAMS);
    assert(EthernetPacketBeginDma(slot, 0, 2048 - 66, &address) == OS_EOK);
    assert(address == g_deviceBase + 66 && slot->Mapping->OpenOffset == 66);
    EthernetComplete(&device, slot, OS_EOK, 60);
    assert(slot->DmaState == ETHERNET_SLOT_DMA_IDLE && !slot->Mapping->Open && !slot->Owned);

    // If the range cannot be ended, the session faults and the slot keeps
    // its range. Releasing the pools ends it before unmapping.
    rx.id.submission_sequence++;
    ack.through_batch_id = 1;
    EthernetSubmit(&device, 2, &ack, &rx, 1, CTT_NETADAPTER_DIRECTION_RX);
    assert(g_admission == OS_EOK && slot->DmaState == ETHERNET_SLOT_DMA_OPEN);
    faults = g_faults;
    g_endResult = OS_EBUSY;
    EthernetComplete(&device, slot, OS_EOK, 60);
    assert(!slot->Owned && slot->DmaState == ETHERNET_SLOT_DMA_OPEN && device.Common->Session.Fault != OS_EOK);
    assert(g_faults == faults + 1);
    // The next admission of the slot ends the leftover range first, and
    // refuses the slot while that still fails.
    rx.id.submission_sequence++;
    ack.through_batch_id = 2;
    EthernetSubmit(&device, 3, &ack, &rx, 1, CTT_NETADAPTER_DIRECTION_RX);
    assert(g_admission == OS_EBUSY && slot->DmaState == ETHERNET_SLOT_DMA_OPEN && !slot->Owned);

    // Once the range can be ended, admission goes on. The session is still
    // faulted, so the packet itself is refused.
    g_endResult = OS_EOK;
    rx.id.submission_sequence++;
    ack.through_batch_id = 3;
    EthernetSubmit(&device, 4, &ack, &rx, 1, CTT_NETADAPTER_DIRECTION_RX);
    assert(g_admission == OS_EDEVFAULT && slot->DmaState == ETHERNET_SLOT_DMA_IDLE && !slot->Mapping->Open);

    // Releasing the pools ends a range that is still open before unmapping.
    // If that fails, the TX pool is released and the RX pool keeps its
    // mappings for the retry.
    assert(EthernetPacketBeginDma(slot, 66, 1584, &address) == OS_EOK);
    g_endResult = OS_EBUSY;
    assert(EthernetClose(&device) == OS_EBUSY && device.Common->Session.State == ETHERNET_STOPPING);
    assert(g_liveMappings == 4);
    assert(slot->Mapping && slot->DmaState == ETHERNET_SLOT_DMA_OPEN);
    g_endResult = OS_EOK;
    assert(EthernetClose(&device) == OS_EOK && g_liveMappings == 0);
    assert(EthernetCleanup(&device) == OS_EOK);
    puts("Ethernet slot DMA tests passed");
}

int
main(void)
{
    EthernetDevice_t device = {0};
    EthernetPool_t* pool;
    struct ctt_netadapter_packet packet = { .id = {0, 0, 1}, .length = 60 };
    struct ctt_netadapter_ack ack = {0};
    struct ctt_netadapter_session identity = {1, 2};
    struct gracht_message message = {0};
    struct ctt_netadapter_link savedLink;
    const uint8_t mac[6] = {2, 0, 0, 0, 0, 1};
    const struct EthernetOperations operations = {
        .Submit = __Submit, .Stop = __Stop, .Prepare = __Prepare,
        .ReadLink = __ReadLink
    };

    device.Operations = &operations;
    assert(EthernetRegister(&device, 9, mac, &g_configuration) == OS_EOK);
    pool = &device.Common->Session.Pools[0];
    device.Common->Link.status = CTT_NETADAPTER_LINK_STATUS_UP;
    device.Common->QueuesPrepared = true;
    device.Common->Session.Owner = 7;
    device.Common->Session.Principal = 42;
    device.Common->Session.Identity = identity;
    device.Common->Session.State = ETHERNET_RUNNING;
    pool->Mapped = true;
    pool->Direction = CTT_NETADAPTER_DIRECTION_TX;
    pool->Description.slot_size = 2048;
    pool->Description.slot_count = 2;
    pool->Slots[0].Pool = pool;
    pool->Slots[1].Pool = pool;

    message.client = 7;
    message.security.source = GRACHT_SECURITY_KERNEL;
    message.security.principal = 99;
    assert(EthernetFindSession(&message, &identity) == NULL);
    message.security.principal = 42;
    assert(EthernetFindSession(&message, &identity) == &device);
    identity.generation++;
    assert(EthernetFindSession(&message, &identity) == NULL);
    identity.generation--;
    message.security.source = GRACHT_SECURITY_NONE;
    assert(EthernetFindSession(&message, &identity) == NULL);
    message.security.source = GRACHT_SECURITY_KERNEL;

    EthernetSubmit(&device, 1, &ack, &packet, 1, CTT_NETADAPTER_DIRECTION_TX);
    assert(g_batchStatus == OS_EOK && g_admission == OS_EOK && g_submissions == 1);
    EthernetSubmit(&device, 1, &ack, &packet, 1, CTT_NETADAPTER_DIRECTION_TX);
    assert(g_batchStatus == OS_EOK && g_submissions == 1);
    packet.length++;
    EthernetSubmit(&device, 1, &ack, &packet, 1, CTT_NETADAPTER_DIRECTION_TX);
    assert(g_batchStatus == OS_EPROTOCOL && g_submissions == 1);
    packet.length--;
    ack.through_batch_id = 1;
    ack.through_completion_sequence = 1;
    assert(EthernetAcknowledge(&device, &ack) == OS_EINVALPARAMS);
    assert(device.Common->Session.Progress.retired_batch_id == 0);
    ack = (struct ctt_netadapter_ack){0};
    EthernetComplete(&device, &pool->Slots[0], OS_EOK, 60);
    EthernetComplete(&device, &pool->Slots[0], OS_EOK, 60);
    assert(device.Common->Session.Progress.highest_completion_sequence == 1);
    assert(device.Common->Session.Counters.tx_packets == 1);
    assert(device.Common->Session.Journal[0].length == 60);
    EthernetSubmit(&device, 3, &ack, &packet, 1, CTT_NETADAPTER_DIRECTION_TX);
    assert(g_batchStatus == OS_EBUSY && device.Common->Session.Progress.consumed_batch_id == 1);

    packet.id.submission_sequence = 2;
    packet.data_offset = 2040;
    EthernetSubmit(&device, 2, &ack, &packet, 1, CTT_NETADAPTER_DIRECTION_TX);
    assert(g_batchStatus == OS_EOK && g_admission == OS_EINVALPARAMS);
    assert(pool->Slots[0].Sequence == 2 && !pool->Slots[0].Owned);
    packet.data_offset = 0;
    packet.id.submission_sequence = 3;
    EthernetSubmit(&device, 3, &ack, &packet, 1, CTT_NETADAPTER_DIRECTION_TX);
    assert(g_batchStatus == OS_EOK && g_admission == OS_EOK && g_submissions == 2);
    // A MAC that does not stop keeps the slot. Once it has stopped, the slot gets one
    // cancelled result.
    g_stopFails = 1;
    assert(EthernetQueuesReset(&device) == OS_ETIMEOUT);
    assert(device.Common->QueuesPrepared && pool->Slots[0].Owned);
    g_stopFails = 0;
    assert(EthernetQueuesReset(&device) == OS_EOK);
    assert(device.Common->Session.Progress.highest_completion_sequence == 2 && !pool->Slots[0].Owned);
    assert(device.Common->Session.Journal[1].status == CTT_NETADAPTER_COMPLETION_STATUS_CANCELLED);
    assert(device.Common->Session.Journal[1].length == 0);
    assert(EthernetQueuesReset(&device) == OS_EOK);
    assert(device.Common->Session.Progress.highest_completion_sequence == 2);
    ack = (struct ctt_netadapter_ack){3, 2};
    assert(EthernetAcknowledge(&device, &ack) == OS_EOK);
    EthernetSubmit(&device, 1, &ack, &packet, 1, CTT_NETADAPTER_DIRECTION_TX);
    assert(g_batchStatus == OS_ENOENT && g_submissions == 2);

    g_link = (struct PhyLink){ .Speed = 1000, .FullDuplex = 1, .Carrier = 1 };
    assert(EthernetReadConfiguration(&device) == OS_EOK);
    assert(device.Common->Link.speed_bps == 1000000000 && g_linkEvents == 1);
    savedLink = device.Common->Link;
    g_link = (struct PhyLink){0};
    g_linkStatus = OS_EDEVFAULT;
    assert(EthernetReadConfiguration(&device) == OS_EDEVFAULT);
    assert(memcmp(&device.Common->Link, &savedLink, sizeof(savedLink)) == 0);
    assert(device.Common->Session.Fault != OS_EOK && g_faults == 1 && g_linkEvents == 1);
    assert(EthernetReadConfiguration(&device) == OS_EDEVFAULT);
    assert(g_faults == 1 && g_linkEvents == 1);

    assert(EthernetCleanup(&device) == OS_EOK);
    assert(EthernetFindDevice(9) == NULL);
    __CreatePools();
    __TestTransitions();
    __TestFailedOpen();
    __TestJournalSelection();
    __TestDrainState();
    __TestCleanup();
    __TestRegistration();
    __TestLayoutAndChecksums();
    __TestSlotDma();
    __TestBatchEndAndPoolMemory();
    puts("Ethernet session and recovery tests passed");
    return 0;
}
