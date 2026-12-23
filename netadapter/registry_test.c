/** Registry regression tests. Drive worker steps explicitly to cover discovery
 * interleavings without timing assumptions or a running guest. No real DMA is
 * submitted: state changes below model the outcome of remote close barriers.
 */
#include "session-private.h"
#include "host_timespec.h"

// Counts the clock readings of the registry. The time only moves when a test
// moves it.
static unsigned        g_clockReadings;
static struct timespec g_clockTime = { .tv_sec = 5000 };
static int ReadClock(struct timespec* time, int base)
{
    ++g_clockReadings;
    *time = g_clockTime;
    return base;
}
#define timespec_get ReadClock
#include "registry.c"
#include "registry-lock.c"
#include "registry-calls.c"
#undef timespec_get
#include "log_capture.h"
#include "net_shm_mock.h"
#include <assert.h>
#include <stdio.h>
#include <threads.h>

// The registry has a single lock, so back the usched mutex with one host mutex.
static mtx_t g_hostLock;
void usched_mtx_init(struct usched_mtx* mutex, int type) { assert(mtx_init(&g_hostLock, mtx_plain) == thrd_success); }
// Counts how often the lock was taken. The counter is only read when no other
// thread runs. g_lockIsBusy makes a try fail, as if another job held the lock.
static unsigned g_locksTaken;
static bool     g_lockIsBusy;
void usched_mtx_lock(struct usched_mtx* mutex) { mtx_lock(&g_hostLock); ++g_locksTaken; }
int usched_mtx_trylock(struct usched_mtx* mutex)
{
    if (g_lockIsBusy || mtx_trylock(&g_hostLock) != thrd_success) return -1;
    ++g_locksTaken;
    return 0;
}
void usched_mtx_unlock(struct usched_mtx* mutex) { mtx_unlock(&g_hostLock); }

static unsigned clientsCreated, clientsDestroyed;
static bool failAllocation;
int NetAdapterClientCreate(int set, struct AdapterEntry* entry, gracht_client_t** out)
{
    if (failAllocation) return -1;
    *out = (gracht_client_t*)(uintptr_t)++clientsCreated;
    return 0;
}
void NetAdapterClientDestroy(int set, gracht_client_t* client) { ++clientsDestroyed; }
gracht_conn_t gracht_client_iod(gracht_client_t* client) { return (gracht_conn_t)(uintptr_t)client; }
static unsigned g_wakes;
int write(int fd, const void* data, unsigned int length) { ++g_wakes; return (int)length; }
int read(int fd, void* data, unsigned int length) { return (int)length; }

// The transport is only counted. A test can let one poll use up its budget.
static unsigned g_transportPolls;
static bool     g_transportIsBusy;
bool NetAdapterTransportPoll(struct AdapterEntry* entry, uint64_t now)
{
    ++g_transportPolls;
    entry->Now = now;
    return g_transportIsBusy;
}

// Keeps the time the worker would sleep until, or that it had none.
static struct timespec g_waitUntil;
static bool            g_waitHasEnd;
int ioset_wait(int set, struct ioset_event* events, int count, struct timespec* until)
{
    g_waitHasEnd = until != NULL;
    if (until != NULL) g_waitUntil = *until;
    return 0;
}

/* A callback arriving on another thread must wait for the worker's mutex. */
static int Announce(void* unused)
{
    NetworkAdapterRegistryDiscover(20, 200);
    return 0;
}

static unsigned g_replayStates;
static unsigned g_replayLinks;
static uint64_t g_replayInstance;
static int      g_replayOrder[4];
static unsigned g_removals;
static uint64_t g_removedInstance;
static uint64_t g_initialInstance;

static void RecordRemoval(void* context, uuid_t device, uint32_t port, uint64_t instance)
{
    ++g_removals;
    g_removedInstance = instance;
}

static void RecordInitialState(void* context, uuid_t device, uint32_t port, uint64_t instance,
                               const NetAdapterStatus_t* status)
{
    if (status->State == NET_ADAPTER_INFO) g_initialInstance = instance;
}

static void ReplayState(void* context, uuid_t device, uint32_t port, uint64_t instance,
                        const NetAdapterStatus_t* status)
{
    if (device != 10 || port != 0) return;
    g_replayOrder[g_replayStates + g_replayLinks] = 's';
    g_replayStates++;
    g_replayInstance = instance;
}
static void ReplayLink(void* context, uuid_t device, uint32_t port, uint64_t instance,
                       const struct ctt_netadapter_link* link)
{
    if (device != 10 || port != 0) return;
    g_replayOrder[g_replayStates + g_replayLinks] = 'l';
    g_replayLinks++;
    assert(instance == g_replayInstance && link->status == CTT_NETADAPTER_LINK_STATUS_UP);
}

// Records the order of the hooks for device 33, port 0.
static char     g_order[8];
static unsigned g_orderCount;

static void RecordOrder(uuid_t device, uint32_t port, char hook)
{
    if (device != 33 || port != 0) return;
    assert(g_orderCount < sizeof(g_order));
    g_order[g_orderCount++] = hook;
}
static void RecordOrderState(void* context, uuid_t device, uint32_t port, uint64_t instance,
                             const NetAdapterStatus_t* status)
{
    RecordOrder(device, port, 's');
}
static void RecordOrderLink(void* context, uuid_t device, uint32_t port, uint64_t instance,
                            const struct ctt_netadapter_link* link)
{
    RecordOrder(device, port, 'l');
}
static void RecordOrderRemoval(void* context, uuid_t device, uint32_t port, uint64_t instance)
{
    RecordRemoval(context, device, port, instance);
    RecordOrder(device, port, 'r');
}

/**
 * A failed session gets a new one. The helpers model one worker pass over one
 * port, and the driver's side of a close.
 */

// The states reported for the ports of REATTACH_DEVICE and SWAP_DEVICE. The
// instances are counted from the first one that was reported.
#define REATTACH_DEVICE 40
#define SWAP_DEVICE     41
#define MAX_REPORTS     16

typedef struct Report {
    char     Hook;
    unsigned State;
    unsigned Instance;
} Report_t;

static Report_t g_reports[2][MAX_REPORTS];
static unsigned g_reportCount[2];
static uint64_t g_firstReported[2];

static void RecordReport(uuid_t device, uint64_t instance, char hook, unsigned state)
{
    if (device != REATTACH_DEVICE && device != SWAP_DEVICE) return;
    unsigned  list = device == REATTACH_DEVICE ? 0 : 1;
    if (g_reportCount[list] == 0) g_firstReported[list] = instance;
    assert(g_reportCount[list] < MAX_REPORTS);
    g_reports[list][g_reportCount[list]++] = (Report_t){ hook, state, (unsigned)(instance - g_firstReported[list]) };
}
static void ReportState(void* context, uuid_t device, uint32_t port, uint64_t instance,
                        const NetAdapterStatus_t* status)
{
    RecordReport(device, instance, 's', status->State);
}
static void ReportLink(void* context, uuid_t device, uint32_t port, uint64_t instance,
                       const struct ctt_netadapter_link* link)
{
    RecordReport(device, instance, 'l', link->status);
}
static void ReportRemoval(void* context, uuid_t device, uint32_t port, uint64_t instance)
{
    RecordRemoval(context, device, port, instance);
    RecordReport(device, instance, 'r', 0);
}

// What the worker does with one port on a pass, without the transport.
static void RunPass(struct AdapterEntry* entry, uint64_t now)
{
    __AttachPendingPort(entry, now);
    if (__EntryHasSession(entry)) {
        entry->Now = now;
        __UpdatePort(entry);
    }
}

// Gives the session of an entry an identity and a link, and makes it RUNNING.
static void OpenSession(struct AdapterEntry* entry, uint64_t now)
{
    struct ctt_netadapter_link link = { .sequence = 1, .status = CTT_NETADAPTER_LINK_STATUS_UP,
                                        .speed_bps = 1000000000ULL };

    entry->Adapter->Session = (struct ctt_netadapter_session){ 1, 1 };
    entry->Adapter->Info.port_count = 1;
    assert(NetAdapterLinkChanged(entry->Adapter, entry->Driver, &entry->Adapter->Session, &link) == OS_EOK);
    NetAdapterSetState(entry->Adapter, NET_ADAPTER_RUNNING);
    RunPass(entry, now);
}

// Lets the driver answer the CLOSE that the session core sends.
static void AnswerClose(struct AdapterEntry* entry, uint64_t now)
{
    const NetAdapterRequest_t* request;
    NetAdapterReply_t          reply = { .Status = OS_EOK };

    assert(NetAdapterNextRequest(entry->Adapter, now, &request) == OS_EOK);
    assert(request->Operation == SERVICE_CTT_NETADAPTER_CLOSE_ID && entry->Adapter->State == NET_ADAPTER_CLOSING);
    assert(NetAdapterHandleRequest(entry->Adapter, entry->Driver, request->Serial, &reply, now) == OS_EOK);
    assert(entry->Adapter->State == NET_ADAPTER_CLOSED);
}

// The driver reports a fault (see __OnFault in client.c) and then closes.
static void FaultSession(struct AdapterEntry* entry, uint64_t now)
{
    entry->Adapter->LastError = OS_EDEVFAULT;
    NetAdapterClose(entry->Adapter);
    RunPass(entry, now);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED);
    AnswerClose(entry, now);
    RunPass(entry, now);
}

static struct AdapterEntry* AttachPort(uuid_t device, uuid_t driver, uint64_t now)
{
    NetworkAdapterRegistryDiscover(device, driver);
    struct AdapterEntry* entry = NetworkAdapterRegistryFindPortLocked(device, 0);
    RunPass(entry, now);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED);
    return entry;
}

// Checks that the port waits for its driver until the delay has passed, and is
// then attached with a new instance.
static void CheckReattach(struct AdapterEntry* entry, uuid_t driver, uint64_t now, uint64_t delay)
{
    uint64_t before = entry->InstanceId;

    assert(entry->State == ADAPTER_ENTRY_WAITING_FOR_DRIVER && !entry->Adapter);
    assert(entry->PendingDriver == driver);
    RunPass(entry, now + delay - 1);
    assert(entry->State == ADAPTER_ENTRY_WAITING_FOR_DRIVER);
    RunPass(entry, now + delay);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED && entry->Driver == driver);
    assert(entry->InstanceId != before && !entry->PendingDriver && !entry->AttachAfter);
}

static void RemovePort(struct AdapterEntry* entry, uint64_t now)
{
    NetworkAdapterRegistryRemove(entry->Device);
    if (__EntryHasSession(entry)) {
        entry->Adapter->State = NET_ADAPTER_CLOSED;
        RunPass(entry, now);
    }
    assert(entry->State == ADAPTER_ENTRY_FREE);
}

// A driver fault and a failure of the session core both lead to a new session
// of the same driver. The delay doubles up to its limit, and starts again after
// a session that kept running.
static void TestReattachDelays(void)
{
    static const uint64_t delays[] = { 1000, 2000, 4000, 8000, 16000, 30000, 30000 };
    uint64_t              now = 100000;
    struct AdapterEntry*  entry = AttachPort(50, 500, now);
    unsigned              created = clientsCreated;
    unsigned              destroyed = clientsDestroyed;

    for (unsigned i = 0; i < sizeof(delays) / sizeof(delays[0]); ++i) {
        if (i % 2 == 0) {
            OpenSession(entry, now);
            // One millisecond less than the time that clears the delay.
            RunPass(entry, now + 59999);
            now += 59999;
            FaultSession(entry, now);
        } else {
            NetAdapterMarkFailed(entry->Adapter, OS_ETIMEOUT);
            assert(entry->Adapter->State == NET_ADAPTER_FAILED);
            RunPass(entry, now);
        }
        CheckReattach(entry, 500, now, delays[i]);
        now += delays[i];
        assert(clientsCreated == created + i + 1 && clientsDestroyed == destroyed + i + 1);
    }

    // A break in the RUNNING state starts the 60 seconds again.
    OpenSession(entry, now);
    NetAdapterSetState(entry->Adapter, NET_ADAPTER_STOPPED);
    RunPass(entry, now + 30000);
    NetAdapterSetState(entry->Adapter, NET_ADAPTER_RUNNING);
    RunPass(entry, now + 40000);
    RunPass(entry, now + 60000);
    now += 60000;
    FaultSession(entry, now);
    CheckReattach(entry, 500, now, 30000);
    now += 30000;

    OpenSession(entry, now);
    RunPass(entry, now + 60000);
    now += 60000;
    FaultSession(entry, now);
    CheckReattach(entry, 500, now, 1000);
    RemovePort(entry, now);
}

static void CheckPass(uint64_t now, unsigned sections, unsigned polls);

// A quarantined session keeps its memory and its port, until the removal of the
// device says that the driver has ended.
static void TestQuarantineIsNotReattached(void)
{
    struct AdapterEntry* entry = AttachPort(51, 510, 1000);
    NetAdapterSession_t* adapter = entry->Adapter;
    uint64_t             instance = entry->InstanceId;

    OpenSession(entry, 1000);
    const NetAdapterRequest_t* request;
    NetAdapterClose(adapter);
    assert(NetAdapterNextRequest(adapter, 1000, &request) == OS_EOK);
    NetAdapterSetProtocolError(adapter);
    assert(adapter->State == NET_ADAPTER_QUARANTINED);
    for (uint64_t now = 1000; now <= 200000; now += 1000) {
        RunPass(entry, now);
        assert(entry->State == ADAPTER_ENTRY_ATTACHED && entry->Adapter == adapter);
        assert(entry->InstanceId == instance && !entry->PendingDriver);
    }

    RemovePort(entry, 200000);
}

// The hooks for REMOVED_DEVICE in the order they were called: 'r' for Removed,
// 't' for a frame reported as cancelled, 'c' for the state CLOSED.
#define REMOVED_DEVICE 70

static char     g_removalOrder[16];
static unsigned g_removalCount;

static void RecordRemovalHook(uuid_t device, char hook)
{
    if (device != REMOVED_DEVICE) return;
    assert(g_removalCount < sizeof(g_removalOrder) - 1);
    g_removalOrder[g_removalCount++] = hook;
    g_removalOrder[g_removalCount] = '\0';
}
static void RemovalRemoved(void* context, uuid_t device, uint32_t port, uint64_t instance)
{
    RecordRemoval(context, device, port, instance);
    RecordRemovalHook(device, 'r');
}
static void RemovalTransmitted(void* context, uuid_t device, uint32_t port, uint64_t instance,
                               uint64_t cookie, oserr_t status)
{
    assert(status == OS_ECANCELLED);
    RecordRemovalHook(device, 't');
}
static void RemovalState(void* context, uuid_t device, uint32_t port, uint64_t instance,
                         const NetAdapterStatus_t* status)
{
    if (status->State == NET_ADAPTER_CLOSED) RecordRemovalHook(device, 'c');
}

// What a driver with one port answers to GET_INFO.
static const struct ctt_netadapter_info g_driverInfo = {
    .port_count = 1, .min_version = 3, .max_version = 3, .framing = CTT_NETADAPTER_FRAMING_ETHERNET,
    .medium = CTT_NETADAPTER_MEDIUM_VIRTUAL, .min_mtu = 576, .max_mtu = 1500, .current_mtu = 1500,
    .max_frame_size = 1514, .buffer_alignment = 64, .max_pools = 2, .max_pool_bytes = 1 << 20,
    .max_registered_bytes = 1 << 21, .max_slots_per_pool = 16, .max_queue_pairs = 1, .max_segments = 1,
    .max_batch_size = 2, .max_pending_batches = 4, .max_outstanding_tx = 8, .max_outstanding_rx = 8,
    .max_unacked_completions = 16, .min_rx_slots = 2 };

// Lets a driver answer the requests of a session until its pools are
// registered, and makes it RUNNING. The driver then holds RX buffers.
static void OpenSessionWithPools(struct AdapterEntry* entry, uint64_t now)
{
    const NetAdapterRequest_t* request;

    while (entry->Adapter->State != NET_ADAPTER_PRIME) {
        NetAdapterReply_t reply = { .Status = OS_EOK };

        assert(NetAdapterNextRequest(entry->Adapter, now, &request) == OS_EOK);
        reply.Info = g_driverInfo;
        reply.Session = (struct ctt_netadapter_session){ 1, 1 };
        reply.Link = (struct ctt_netadapter_link){ .sequence = 1, .status = CTT_NETADAPTER_LINK_STATUS_UP };
        reply.PoolId = request->Pool.direction == CTT_NETADAPTER_DIRECTION_TX ? 100 : 101;
        assert(NetAdapterHandleRequest(entry->Adapter, entry->Driver, request->Serial, &reply, now) == OS_EOK);
    }
    assert(NetAdapterNextRequest(entry->Adapter, now, &request) == OS_EOK);
    assert(request->Operation == SERVICE_CTT_NETADAPTER_POST_RX_BATCH_ID);
    NetAdapterSetState(entry->Adapter, NET_ADAPTER_RUNNING);
    RunPass(entry, now);
}

// The CLOSE of the session is refused, so nobody knows what the driver does.
static void QuarantineSession(struct AdapterEntry* entry, uint64_t now)
{
    const NetAdapterRequest_t* request;

    NetAdapterClose(entry->Adapter);
    assert(NetAdapterNextRequest(entry->Adapter, now, &request) == OS_EOK);
    NetAdapterSetProtocolError(entry->Adapter);
    RunPass(entry, now);
    assert(entry->Adapter->State == NET_ADAPTER_QUARANTINED && entry->State == ADAPTER_ENTRY_ATTACHED);
}

static void SendFrame(uint64_t instance, uint64_t cookie)
{
    NetAdapterTxPacket_t packet;

    assert(NetworkAdapterRegistryTxAcquire(REMOVED_DEVICE, 0, instance, &packet) == OS_EOK);
    memset(packet.Data, 0, 60);
    assert(NetworkAdapterRegistryTxSubmit(REMOVED_DEVICE, 0, instance, &packet, 60, cookie) == OS_EOK);
}

// The removal of a device frees a session in quarantine, and one that still
// runs. The consumer hears Removed, one result for each frame and CLOSED.
static void TestRemovalClosesTheSession(void)
{
    NetworkAdapterRegistryHooks_t hooks = { .State = RemovalState, .Transmitted = RemovalTransmitted,
                                            .Removed = RemovalRemoved };

    NetworkAdapterRegistrySetHooks(&hooks);
    for (unsigned quarantined = 0; quarantined < 2; ++quarantined) {
        struct AdapterEntry* entry = AttachPort(REMOVED_DEVICE, 700, 1000);
        unsigned             destroyed = clientsDestroyed;

        OpenSessionWithPools(entry, 1000);
        assert(g_netShm.Live == 2);
        SendFrame(entry->InstanceId, 1);
        SendFrame(entry->InstanceId, 2);
        if (quarantined) QuarantineSession(entry, 1000);

        g_removalCount = 0;
        NetAdapterTestLogReset();
        NetworkAdapterRegistryRemove(REMOVED_DEVICE);
        assert(!strcmp(g_removalOrder, "rttc"));
        assert(entry->State == ADAPTER_ENTRY_REMOVING && entry->Adapter->State == NET_ADAPTER_CLOSED);
        assert(!g_netShm.Live);
        // A removal that arrives twice tells nothing new.
        NetworkAdapterRegistryRemove(REMOVED_DEVICE);
        assert(!strcmp(g_removalOrder, "rttc"));
        assert(NetAdapterTestLogCount("DEBUG") == 1 && NetAdapterTestLogCount("ERROR") == 0);
        assert(NetAdapterTestLogContains("netadapter device=70 port=0 was removed: instance="));

        // The next pass frees the port, and it is not attached again.
        CheckPass(1010, 1, 1);
        assert(entry->State == ADAPTER_ENTRY_FREE && clientsDestroyed == destroyed + 1);
        CheckPass(200000, 0, 0);
        assert(__NextDeadline(200000) == NET_ADAPTER_DEADLINE_NONE);
    }
    NetworkAdapterRegistrySetHooks(NULL);
    g_hooks.Removed = RecordRemoval;
}

// A packet that the consumer still has keeps the removed port and its memory.
// The worker does not run for it until the packet is back.
static void TestHeldPacketDelaysTheRemoval(void)
{
    struct AdapterEntry* entry = AttachPort(REMOVED_DEVICE, 700, 1000);
    uint64_t             instance = entry->InstanceId;
    NetAdapterTxPacket_t building;

    OpenSessionWithPools(entry, 1000);
    // The port remembers a failure. That time must not wake the worker again
    // and again once the port is removed.
    entry->ReattachDelay = 2000;
    assert(NetworkAdapterRegistryTxAcquire(REMOVED_DEVICE, 0, instance, &building) == OS_EOK);
    QuarantineSession(entry, 1000);
    NetworkAdapterRegistryRemove(REMOVED_DEVICE);
    for (uint64_t now = 1010; now <= 200010; now += 1000) {
        CheckPass(now, 1, 1);
        assert(entry->State == ADAPTER_ENTRY_REMOVING && entry->InstanceId == instance);
        assert(!entry->PendingDriver && g_netShm.Live == 2);
        assert(__NextDeadline(now) == NET_ADAPTER_DEADLINE_NONE);
    }

    // The return of the packet wakes the worker, which then frees the port.
    g_wakes = 0;
    assert(NetworkAdapterRegistryTxCancel(REMOVED_DEVICE, 0, instance, &building) == OS_EOK);
    assert(g_wakes == 1 && !g_netShm.Live);
    CheckPass(200020, 1, 1);
    assert(entry->State == ADAPTER_ENTRY_FREE);
}

// A removed port leaves no session behind that keeps a later driver out.
static void TestDeviceComesBackAfterRemoval(void)
{
    struct AdapterEntry* entry = AttachPort(REMOVED_DEVICE, 700, 1000);
    uint64_t             instance = entry->InstanceId;

    OpenSessionWithPools(entry, 1000);
    QuarantineSession(entry, 1000);
    NetworkAdapterRegistryRemove(REMOVED_DEVICE);
    NetworkAdapterRegistryDiscover(REMOVED_DEVICE, 701);
    RunPass(entry, 1010);
    RunPass(entry, 1010);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED && entry->Driver == 701 && entry->InstanceId != instance);
    RemovePort(entry, 1020);
}

// A port that a replacement driver does not have is gone, but its old driver
// may still run. Its session has to ask that driver for the close.
static void TestLostPortStillAsksItsDriver(void)
{
    struct AdapterEntry* entry = AttachPort(REMOVED_DEVICE, 700, 1000);

    OpenSessionWithPools(entry, 1000);
    __RemovePortsBeyond(REMOVED_DEVICE, 0);
    assert(entry->State == ADAPTER_ENTRY_REMOVING && entry->Adapter->State == NET_ADAPTER_RUNNING);
    assert(g_netShm.Live == 2 && __NextDeadline(1000) <= 1000);
    AnswerClose(entry, 1000);
    RunPass(entry, 1000);
    assert(entry->State == ADAPTER_ENTRY_FREE && !g_netShm.Live);
}

// Lets the driver answer the next request, which has to be operation.
static void AnswerRequest(struct AdapterEntry* entry, uint8_t operation, const NetAdapterReply_t* reply, uint64_t now)
{
    const NetAdapterRequest_t* request;

    assert(NetAdapterNextRequest(entry->Adapter, now, &request) == OS_EOK);
    assert(request->Operation == operation);
    assert(NetAdapterHandleRequest(entry->Adapter, entry->Driver, request->Serial, reply, now) == reply->Status);
}

// The device was removed without an event of deviced, so its driver no longer
// knows it. The first answer that says so removes the port, and nothing is
// attached again.
static void TestDriverWithoutTheDevice(void)
{
    static const NetAdapterReply_t noDevice = { .Status = OS_ENOENT };
    NetworkAdapterRegistryHooks_t  hooks = { .State = RemovalState, .Transmitted = RemovalTransmitted,
                                             .Removed = RemovalRemoved };
    struct AdapterEntry*           entry = AttachPort(REMOVED_DEVICE, 700, 1000);
    unsigned                       created = clientsCreated;
    unsigned                       destroyed;
    uint64_t                       instance;
    char                           expected[128];

    OpenSessionWithPools(entry, 1000);
    FaultSession(entry, 1000);
    assert(entry->State == ADAPTER_ENTRY_WAITING_FOR_DRIVER && !g_netShm.Live);
    instance = g_nextInstanceId;
    destroyed = clientsDestroyed;

    NetworkAdapterRegistrySetHooks(&hooks);
    g_removalCount = 0;
    g_removalOrder[0] = '\0';
    NetAdapterTestLogReset();
    for (uint64_t now = 2000; now <= 302000; now += 1000) {
        RunPass(entry, now);
        if (entry->State == ADAPTER_ENTRY_ATTACHED) {
            AnswerRequest(entry, SERVICE_CTT_NETADAPTER_GET_INFO_ID, &noDevice, now);
            // The session has nothing to keep.
            assert(entry->Adapter->State == NET_ADAPTER_FAILED && !entry->Adapter->Session.id);
            assert(!entry->Adapter->Buffers && !g_netShm.Live);
            RunPass(entry, now);
        }
    }
    assert(clientsCreated == created + 1 && clientsDestroyed == destroyed + 1);
    assert(entry->State == ADAPTER_ENTRY_FREE && !__FindEntry(REMOVED_DEVICE, 0));
    assert(!strcmp(g_removalOrder, "r") && g_removedInstance == instance);
    assert(NetAdapterTestLogCount("DEBUG") == 1 && NetAdapterTestLogCount("WARN") == 0);
    snprintf(expected, sizeof(expected), "netadapter device=70 port=0 was removed: instance=%llu, "
             "its driver has no such device", (unsigned long long)instance);
    assert(NetAdapterTestLogContains(expected));
    CheckPass(303000, 0, 0);
    assert(__NextDeadline(303000) == NET_ADAPTER_DEADLINE_NONE);

    // An event of deviced that comes later finds no port to report.
    NetworkAdapterRegistryRemove(REMOVED_DEVICE);
    assert(!strcmp(g_removalOrder, "r") && NetAdapterTestLogCount("DEBUG") == 1);

    // Another device gets the slot, and the same device can be announced again.
    struct AdapterEntry* other = AttachPort(81, 810, 304000);
    assert(other == entry);
    entry = AttachPort(REMOVED_DEVICE, 700, 304000);
    assert(entry != other && entry->InstanceId > instance);
    OpenSessionWithPools(entry, 304000);
    assert(entry->Adapter->State == NET_ADAPTER_RUNNING);
    RemovePort(entry, 305000);
    RemovePort(other, 305000);
    NetworkAdapterRegistrySetHooks(NULL);
    g_hooks.Removed = RecordRemoval;

    // A port that never had a session with its driver goes the same way.
    entry = AttachPort(82, 820, 306000);
    AnswerRequest(entry, SERVICE_CTT_NETADAPTER_GET_INFO_ID, &noDevice, 306000);
    RunPass(entry, 306000);
    assert(entry->State == ADAPTER_ENTRY_FREE);
}

// Only OS_ENOENT as the answer to GET_INFO says that the device is gone. Every
// other failure keeps the port and its delays.
static void TestOtherFailuresKeepThePort(void)
{
    static const NetAdapterReply_t noDevice = { .Status = OS_ENOENT };
    static const NetAdapterReply_t broken = { .Status = OS_EDEVFAULT };
    const NetAdapterReply_t        info = { .Status = OS_EOK, .Info = g_driverInfo };
    const NetAdapterReply_t        opened = {
        .Status = OS_EOK, .Session = { 1, 1 }, .Link = { .sequence = 1, .status = CTT_NETADAPTER_LINK_STATUS_UP },
        .Value = 0 };
    const NetAdapterRequest_t*     request;
    uint64_t                       now = 1000;
    struct AdapterEntry*           entry = AttachPort(83, 830, now);

    g_removals = 0;
    AnswerRequest(entry, SERVICE_CTT_NETADAPTER_GET_INFO_ID, &broken, now);
    RunPass(entry, now);
    CheckReattach(entry, 830, now, 1000);
    now += 1000;

    // The driver never answers GET_INFO.
    for (unsigned i = 0; i < NET_ADAPTER_RETRY_LIMIT_DEFAULT; ++i) {
        assert(NetAdapterNextRequest(entry->Adapter, now, &request) == OS_EOK);
        assert(request->Operation == SERVICE_CTT_NETADAPTER_GET_INFO_ID);
        now += NET_ADAPTER_RETRY_MILLISECONDS_DEFAULT;
    }
    (void)NetAdapterNextRequest(entry->Adapter, now, &request);
    assert(entry->Adapter->State == NET_ADAPTER_FAILED && entry->Adapter->LastError == OS_ETIMEOUT);
    RunPass(entry, now);
    CheckReattach(entry, 830, now, 2000);
    now += 2000;

    // The same answer to OPEN also leaves the session without shared memory,
    // but the driver knew the device a moment before.
    AnswerRequest(entry, SERVICE_CTT_NETADAPTER_GET_INFO_ID, &info, now);
    AnswerRequest(entry, SERVICE_CTT_NETADAPTER_OPEN_ID, &noDevice, now);
    assert(entry->Adapter->State == NET_ADAPTER_FAILED && entry->Adapter->LastError == OS_ENOENT);
    RunPass(entry, now);
    CheckReattach(entry, 830, now, 4000);
    now += 4000;

    // An open session is closed first.
    AnswerRequest(entry, SERVICE_CTT_NETADAPTER_GET_INFO_ID, &info, now);
    AnswerRequest(entry, SERVICE_CTT_NETADAPTER_OPEN_ID, &opened, now);
    AnswerRequest(entry, SERVICE_CTT_NETADAPTER_REGISTER_POOL_ID, &noDevice, now);
    RunPass(entry, now);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED && g_netShm.Live == 2);
    AnswerClose(entry, now);
    RunPass(entry, now);
    CheckReattach(entry, 830, now, 8000);
    assert(g_removals == 0);
    RemovePort(entry, now + 8000);
}

// Port 0 adds every port that its driver lists. A listed port that the driver
// does not know waits for its delay, or it would be added again on every pass.
static void TestListedPortWithoutTheDevice(void)
{
    static const NetAdapterReply_t noDevice = { .Status = OS_ENOENT };
    struct AdapterEntry*           entry = AttachPort(84, 840, 1000);
    struct AdapterEntry*           second;

    OpenSession(entry, 1000);
    entry->Adapter->Info.port_count = 2;
    RunPass(entry, 1000);
    second = NetworkAdapterRegistryFindPortLocked(84, 1);
    RunPass(second, 1000);
    g_removals = 0;
    AnswerRequest(second, SERVICE_CTT_NETADAPTER_GET_INFO_ID, &noDevice, 1000);
    RunPass(second, 1000);
    RunPass(entry, 1500);
    CheckReattach(second, 840, 1000, 1000);
    assert(g_removals == 0);

    // Once port 0 is gone, nothing lists the port any more.
    FaultSession(entry, 2000);
    RunPass(entry, 3000);
    AnswerRequest(entry, SERVICE_CTT_NETADAPTER_GET_INFO_ID, &noDevice, 3000);
    RunPass(entry, 3000);
    assert(entry->State == ADAPTER_ENTRY_FREE && second->State == ADAPTER_ENTRY_ATTACHED);
    AnswerRequest(second, SERVICE_CTT_NETADAPTER_GET_INFO_ID, &noDevice, 3000);
    RunPass(second, 3000);
    assert(second->State == ADAPTER_ENTRY_FREE && g_removals == 2);
}

// Another driver that is announced takes the port at once, in every step of the
// reattach. A repeated announcement of the same driver changes nothing.
static void TestReplacementWins(void)
{
    // The failed session is still closing.
    struct AdapterEntry* entry = AttachPort(52, 520, 1000);
    OpenSession(entry, 1000);
    NetAdapterClose(entry->Adapter);
    NetworkAdapterRegistryDiscover(52, 521);
    assert(entry->State == ADAPTER_ENTRY_CLOSING && entry->PendingDriver == 521);
    AnswerClose(entry, 1000);
    RunPass(entry, 1000);
    RunPass(entry, 1000);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED && entry->Driver == 521);

    // The failed session is closed, but a packet still keeps its memory.
    OpenSession(entry, 1000);
    entry->Adapter->Rx.PoolRetained = 1;
    FaultSession(entry, 1000);
    assert(entry->State == ADAPTER_ENTRY_CLOSING && entry->PendingDriver == 521 && entry->Adapter);
    NetworkAdapterRegistryDiscover(52, 522);
    entry->Adapter->Rx.PoolRetained = 0;
    RunPass(entry, 1010);
    RunPass(entry, 1010);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED && entry->Driver == 522);

    // The port waits for its delay. The same driver has to keep waiting.
    OpenSession(entry, 1010);
    FaultSession(entry, 1010);
    NetworkAdapterRegistryDiscover(52, 522);
    CheckReattach(entry, 522, 1010, 1000);
    OpenSession(entry, 2010);
    FaultSession(entry, 2010);
    NetworkAdapterRegistryDiscover(52, 523);
    RunPass(entry, 2011);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED && entry->Driver == 523);

    // The delays of the old driver are forgotten.
    OpenSession(entry, 2011);
    FaultSession(entry, 2011);
    CheckReattach(entry, 523, 2011, 1000);
    RemovePort(entry, 3011);
}

// A session that was asked to end is not opened again.
static void TestRequestedEndStays(void)
{
    struct AdapterEntry* entry = AttachPort(53, 530, 1000);
    OpenSession(entry, 1000);
    assert(NetworkAdapterRegistryClose(53, 0) == OS_EOK);
    AnswerClose(entry, 1000);
    RunPass(entry, 1000);
    RunPass(entry, 100000);
    assert(entry->State == ADAPTER_ENTRY_CLOSED && !entry->PendingDriver);
    NetworkAdapterRegistryRemove(53);

    // Closing a port that waits for its delay ends the wait.
    entry = AttachPort(53, 530, 1000);
    OpenSession(entry, 1000);
    FaultSession(entry, 1000);
    assert(NetworkAdapterRegistryClose(53, 0) == OS_EOK);
    RunPass(entry, 100000);
    assert(entry->State == ADAPTER_ENTRY_CLOSED);
    NetworkAdapterRegistryRemove(53);

    // Removing a device whose session failed frees the port.
    entry = AttachPort(53, 530, 1000);
    OpenSession(entry, 1000);
    NetAdapterMarkFailed(entry->Adapter, OS_ETIMEOUT);
    NetworkAdapterRegistryRemove(53);
    RunPass(entry, 1000);
    assert(entry->State == ADAPTER_ENTRY_FREE && !__FindEntry(53, 0));

    // Port 0 looks at the other ports on every pass. That must not shorten the
    // delay of a port that failed.
    entry = AttachPort(54, 540, 1000);
    OpenSession(entry, 1000);
    entry->Adapter->Info.port_count = 2;
    RunPass(entry, 1000);
    struct AdapterEntry* second = NetworkAdapterRegistryFindPortLocked(54, 1);
    RunPass(second, 1000);
    NetAdapterMarkFailed(second->Adapter, OS_ETIMEOUT);
    RunPass(second, 1000);
    RunPass(entry, 1500);
    CheckReattach(second, 540, 1000, 1000);
    NetworkAdapterRegistryRemove(54);
    second->Adapter->State = NET_ADAPTER_CLOSED;
    RunPass(second, 3000);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    RunPass(entry, 3000);
}

// A consumer hears the same hooks in the same order as for a driver that is
// replaced, so it needs no code of its own for a reattach.
static void TestReattachHooks(void)
{
    NetworkAdapterRegistryHooks_t hooks = { .State = ReportState, .Link = ReportLink, .Removed = ReportRemoval };

    NetworkAdapterRegistrySetHooks(&hooks);
    struct AdapterEntry* entry = AttachPort(REATTACH_DEVICE, 400, 1000);
    OpenSession(entry, 1000);
    FaultSession(entry, 1000);
    CheckReattach(entry, 400, 1000, 1000);
    OpenSession(entry, 2000);

    struct AdapterEntry* swapped = AttachPort(SWAP_DEVICE, 410, 1000);
    OpenSession(swapped, 1000);
    NetworkAdapterRegistryDiscover(SWAP_DEVICE, 411);
    AnswerClose(swapped, 1000);
    RunPass(swapped, 1000);
    RunPass(swapped, 1000);
    assert(swapped->Driver == 411);
    OpenSession(swapped, 1000);

    static const Report_t expected[] = {
        { 's', NET_ADAPTER_INFO, 0 }, { 'l', CTT_NETADAPTER_LINK_STATUS_UP, 0 }, { 's', NET_ADAPTER_RUNNING, 0 },
        { 's', NET_ADAPTER_CLOSING, 0 }, { 's', NET_ADAPTER_CLOSED, 0 },
        { 's', NET_ADAPTER_INFO, 1 }, { 'l', CTT_NETADAPTER_LINK_STATUS_UP, 1 }, { 's', NET_ADAPTER_RUNNING, 1 }
    };
    for (unsigned list = 0; list < 2; ++list) {
        assert(g_reportCount[list] == sizeof(expected) / sizeof(expected[0]));
        for (unsigned i = 0; i < g_reportCount[list]; ++i) {
            assert(g_reports[list][i].Hook == expected[i].Hook && g_reports[list][i].State == expected[i].State);
            assert(g_reports[list][i].Instance == expected[i].Instance);
        }
    }
    NetworkAdapterRegistrySetHooks(NULL);
    g_hooks.Removed = RecordRemoval;
    RemovePort(entry, 3000);
    RemovePort(swapped, 3000);
}

// Each event is logged once, however many passes follow.
static void TestLogLines(void)
{
    struct ctt_netadapter_link link = { .sequence = 2, .status = CTT_NETADAPTER_LINK_STATUS_UP,
                                        .speed_bps = 1000000000ULL };
    struct AdapterEntry*       entry = AttachPort(55, 550, 1000);

    entry->Adapter->Mtu = 1500;
    entry->Adapter->Info.current_mac = (struct ctt_netadapter_mac){ 2, 0, 0, 0, 0, 0xab };
    NetAdapterTestLogReset();
    OpenSession(entry, 1000);
    RunPass(entry, 1010);
    assert(NetAdapterTestLogCount("DEBUG") == 2);
    assert(NetAdapterTestLogContains("netadapter device=55 port=0 link is up, 1000 Mbit/s"));
    assert(NetAdapterTestLogContains("netadapter device=55 port=0 is running: instance="));
    assert(NetAdapterTestLogContains("mac=02:00:00:00:00:ab mtu=1500"));

    // The same link under a new sequence number is no change.
    NetAdapterTestLogReset();
    assert(NetAdapterLinkChanged(entry->Adapter, 550, &entry->Adapter->Session, &link) == OS_EOK);
    __ReplayPort(entry);
    assert(NetAdapterTestLogCount("DEBUG") == 0);
    link = (struct ctt_netadapter_link){ .sequence = 3, .status = CTT_NETADAPTER_LINK_STATUS_DOWN };
    assert(NetAdapterLinkChanged(entry->Adapter, 550, &entry->Adapter->Session, &link) == OS_EOK);
    assert(NetAdapterTestLogCount("DEBUG") == 1);
    assert(NetAdapterTestLogContains("netadapter device=55 port=0 link is down"));

    // A packet that is still held makes the close take several passes.
    NetAdapterTestLogReset();
    entry->Adapter->Rx.PoolRetained = 1;
    FaultSession(entry, 2000);
    RunPass(entry, 2010);
    RunPass(entry, 2020);
    assert(NetAdapterTestLogCount("WARN") == 1);
    char expected[128];
    snprintf(expected, sizeof(expected), "netadapter device=55 port=0 session ended: state=%u error=%u, "
             "reattach in 1000 ms", NET_ADAPTER_CLOSED, OS_EDEVFAULT);
    assert(NetAdapterTestLogContains(expected));
    entry->Adapter->Rx.PoolRetained = 0;
    RunPass(entry, 2030);
    CheckReattach(entry, 550, 2000, 1000);
    NetAdapterTestLogReset();
    OpenSession(entry, 3000);
    assert(NetAdapterTestLogContains("netadapter device=55 port=0 is running again: instance="));

    // A failure without a session gives one line as well.
    FaultSession(entry, 3000);
    CheckReattach(entry, 550, 3000, 2000);
    NetAdapterMarkFailed(entry->Adapter, OS_ETIMEOUT);
    NetAdapterTestLogReset();
    RunPass(entry, 5000);
    RunPass(entry, 5010);
    assert(NetAdapterTestLogCount("WARN") == 1);
    RemovePort(entry, 5020);
}

#define SECOND 1000000000ULL

// The time is given in milliseconds, like the deadlines.
static void CheckPass(uint64_t now, unsigned sections, unsigned polls)
{
    NetworkAdapterRegistryLockStats_t before = g_lockStats;

    g_clockTime = (struct timespec){ .tv_sec = now / 1000, .tv_nsec = now % 1000 * 1000000 };
    g_transportPolls = g_locksTaken = g_clockReadings = 0;
    assert(!__ServicePorts(now * NSEC_PER_MSEC));
    assert(g_lockStats.WorkerSections == before.WorkerSections + sections && g_transportPolls == polls);
    // One lock to look at the table and one for each port. Each section reads
    // the clock once, at its end.
    assert(g_locksTaken == 1 + sections && g_clockReadings == sections);
    // The worker is no caller.
    assert(g_lockStats.Taken == before.Taken && g_lockStats.Contended == before.Contended);
}

// Free slots, closed ports and ports that wait for a delay cost no section.
static void TestPassSkipsIdleSlots(void)
{
    CheckPass(1000, 0, 0);
    struct AdapterEntry* entry = AttachPort(60, 600, 1000);
    OpenSession(entry, 1000);
    CheckPass(1010, 1, 1);

    // A new port is attached and then polled in the same section.
    NetworkAdapterRegistryDiscover(61, 610);
    struct AdapterEntry* second = NetworkAdapterRegistryFindPortLocked(61, 0);
    CheckPass(1020, 2, 2);
    assert(second->State == ADAPTER_ENTRY_ATTACHED);

    // A failed session is replaced after its delay. Until then the port waits.
    NetAdapterMarkFailed(second->Adapter, OS_ETIMEOUT);
    CheckPass(1030, 2, 2);
    assert(second->State == ADAPTER_ENTRY_WAITING_FOR_DRIVER && second->AttachAfter == 2030);
    CheckPass(2029, 1, 1);
    CheckPass(2030, 2, 2);
    assert(second->State == ADAPTER_ENTRY_ATTACHED);

    // A closed port keeps its slot and has no work.
    assert(NetworkAdapterRegistryClose(61, 0) == OS_EOK);
    second->Adapter->State = NET_ADAPTER_CLOSED;
    CheckPass(2040, 2, 2);
    assert(second->State == ADAPTER_ENTRY_CLOSED);
    CheckPass(2050, 1, 1);
    NetworkAdapterRegistryRemove(61);

    // The wait for a taken lock is not part of the section, so the clock is read
    // again once the lock is there.
    g_clockReadings = 0;
    g_lockIsBusy = true;
    assert(!__ServicePorts(2060 * NSEC_PER_MSEC));
    g_lockIsBusy = false;
    assert(g_clockReadings == 2);

    // A port with more work than its budget is reported.
    g_transportIsBusy = true;
    assert(__ServicePorts(2070 * NSEC_PER_MSEC));
    g_transportIsBusy = false;
    RemovePort(entry, 2080);
}

// If only the first try fails, the first section must not use the reading from
// before the wait.
static void TestScanWaitIsNotCounted(void)
{
    uint64_t lastReading = 77;

    assert(__FindPortsToService(1000, &lastReading) == 0 && lastReading == 77);
    g_lockIsBusy = true;
    assert(__FindPortsToService(1000, &lastReading) == 0 && lastReading == 0);
    g_lockIsBusy = false;
}

// The worker finds the time of its next work in every kind of entry.
static void TestNextDeadline(void)
{
    assert(__NextDeadline(1000) == NET_ADAPTER_DEADLINE_NONE);

    // A new port has work at once, and a failed attach waits for its delay.
    NetworkAdapterRegistryDiscover(62, 620);
    struct AdapterEntry* entry = NetworkAdapterRegistryFindPortLocked(62, 0);
    assert(__NextDeadline(1000) <= 1000);
    failAllocation = true;
    RunPass(entry, 1000);
    failAllocation = false;
    assert(__NextDeadline(1000) == 2000);

    // The same holds when no instance is left to give out, or the worker would
    // try again without a pause.
    uint64_t nextInstance = g_nextInstanceId;
    g_nextInstanceId = UINT64_MAX;
    RunPass(entry, 2000);
    g_nextInstanceId = nextInstance;
    assert(entry->State == ADAPTER_ENTRY_WAITING_FOR_DRIVER && __NextDeadline(2000) == 3000);

    // The session gives its own deadline: the first request is due at once, and
    // then the answer to it.
    const NetAdapterRequest_t* request;
    RunPass(entry, 3000);
    assert(__NextDeadline(3000) <= 3000);
    assert(NetAdapterNextRequest(entry->Adapter, 3000, &request) == OS_EOK);
    assert(__NextDeadline(3000) == 3000 + NET_ADAPTER_RETRY_MILLISECONDS_DEFAULT);

    // A running session without any work only has the time that clears its
    // reattach delay.
    entry->Adapter->Control.Pending = false;
    OpenSession(entry, 3000);
    assert(__NextDeadline(3000) == NET_ADAPTER_DEADLINE_NONE);
    entry->ReattachDelay = 2000;
    assert(__NextDeadline(3000) == 63000);
    RunPass(entry, 63000);
    assert(!entry->ReattachDelay && __NextDeadline(63000) == NET_ADAPTER_DEADLINE_NONE);

    // Port 0 adds a port while it is serviced. The pass has already looked at
    // the table, so the new port has to show up as work that is due.
    entry->Adapter->Info.port_count = 2;
    CheckPass(63010, 1, 1);
    struct AdapterEntry* second = NetworkAdapterRegistryFindPortLocked(62, 1);
    assert(second->State == ADAPTER_ENTRY_WAITING_FOR_DRIVER && __NextDeadline(63010) <= 63010);
    CheckPass(63010, 2, 2);
    assert(second->State == ADAPTER_ENTRY_ATTACHED);
    second->Adapter->State = NET_ADAPTER_CLOSED;
    NetworkAdapterRegistryRemove(62);
    RunPass(second, 63020);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    RunPass(entry, 63020);
}

static void CheckWait(uint64_t now, uint64_t deadline, uint64_t expected)
{
    g_clockReadings = 0;
    __WaitForWork(now, deadline);
    assert(g_waitHasEnd && g_waitUntil.tv_sec * SECOND + g_waitUntil.tv_nsec == expected);
    assert(g_clockReadings == 0);
}

// The worker sleeps until the deadline, but never longer than the safety net.
static void TestWaitEndsAtTheDeadline(void)
{
    const uint64_t now = 5000 * SECOND + 400000;

    CheckWait(now, 5000250, 5000250 * NSEC_PER_MSEC);
    CheckWait(now, NET_ADAPTER_DEADLINE_NONE, now + SECOND);
    CheckWait(now, 5002000, now + SECOND);
    // A deadline that has passed does not sleep. One nanosecond is long over.
    CheckWait(now, 5000000, 1);
    CheckWait(now, 0, 1);

    // Without a clock a wait has no end, and work that is due does not sleep.
    CheckWait(0, 0, 1);
    __WaitForWork(0, 100);
    assert(!g_waitHasEnd);
}

// Every call that leaves work for the worker wakes it.
static void TestCallsWakeTheWorker(void)
{
    NetAdapterTxPacket_t tx;
    NetAdapterRxPacket_t rx;
    NetAdapterSnapshot_t snapshot;

    memset(&tx, 0, sizeof(tx));
    memset(&rx, 0, sizeof(rx));
    #define CHECK_WAKE(call) do { g_wakes = 0; (void)(call); assert(g_wakes == 1); } while (0)
    CHECK_WAKE(NetworkAdapterRegistryDiscover(63, 630));
    struct AdapterEntry* entry = NetworkAdapterRegistryFindPortLocked(63, 0);
    RunPass(entry, 1000);
    CHECK_WAKE(NetworkAdapterRegistryTxSubmit(63, 0, entry->InstanceId, &tx, 60, 1));
    CHECK_WAKE(NetworkAdapterRegistryTxCancel(63, 0, entry->InstanceId, &tx));
    CHECK_WAKE(NetworkAdapterRegistryRxRelease(63, 0, entry->InstanceId, &rx));
    CHECK_WAKE(NetworkAdapterRegistrySnapshot(63, 0, &snapshot));
    CHECK_WAKE(NetworkAdapterRegistrySetRunning(63, 0, false));
    CHECK_WAKE(NetworkAdapterRegistryClose(63, 0));
    CHECK_WAKE(NetworkAdapterRegistryRemove(63));
    #undef CHECK_WAKE
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    RunPass(entry, 1000);
    assert(entry->State == ADAPTER_ENTRY_FREE);
}

int main(void)
{
    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    g_initialized = true;
    g_hooks.Removed = RecordRemoval;
    NetworkAdapterRegistryDiscover(10, 100);
    NetworkAdapterRegistryDiscover(10, 100);
    struct AdapterEntry* entry = NetworkAdapterRegistryFindPortLocked(10, 0);
    assert(entry && !entry->Adapter && entry->PendingDriver == 100);
    NetAdapterSnapshot_t snapshot;
    memset(&snapshot, 0xff, sizeof(snapshot));
    assert(NetworkAdapterRegistrySnapshot(10, 0, &snapshot) == OS_EOK);
    assert(snapshot.State == NET_ADAPTER_INFO && snapshot.Info.port_count == 0);
    assert(NetworkAdapterRegistrySetRunning(10, 0, true) == OS_EBUSY);

    failAllocation = true;
    __AttachPendingPort(entry, 0);
    assert(entry->PendingDriver == 100 && !entry->Adapter);
    failAllocation = false;
    __AttachPendingPort(entry, 999);
    assert(!entry->Adapter);
    __AttachPendingPort(entry, 1000);
    assert(entry->Adapter && entry->Driver == 100 && clientsCreated == 1);
    uint64_t firstInstance = entry->InstanceId;
    assert(firstInstance != 0);
    NetworkAdapterRegistryDiscover(10, 100);
    assert(entry->State == ADAPTER_ENTRY_ATTACHED && !entry->PendingDriver);

    // Port expansion belongs to the old driver's advertised capabilities.
    entry->Adapter->Info.port_count = 3;
    __UpdatePort(entry);
    struct AdapterEntry* secondary = NetworkAdapterRegistryFindPortLocked(10, 1);
    __AttachPendingPort(secondary, 1000);
    assert(secondary->Adapter && NetworkAdapterRegistryFindPortLocked(10, 2));
    NetworkAdapterRegistryDiscover(10, 101);
    assert(entry->State == ADAPTER_ENTRY_CLOSING && entry->PendingDriver == 101);
    assert(secondary->State == ADAPTER_ENTRY_CLOSING && !secondary->PendingDriver);
    assert(!NetworkAdapterRegistryFindPortLocked(10, 2));
    assert(g_removals == 0);

    // Neither a second announcement nor the worker may bypass quarantine.
    entry->Adapter->State = NET_ADAPTER_QUARANTINED;
    NetworkAdapterRegistryDiscover(10, 102);
    __UpdatePort(entry);
    __AttachPendingPort(entry, 2000);
    assert(entry->Driver == 100 && entry->PendingDriver == 102);
    assert(clientsCreated == 2 && clientsDestroyed == 0);
    // Latest intent can even return to the original driver during close.
    NetworkAdapterRegistryDiscover(10, 100);
    assert(entry->PendingDriver == 100);
    NetworkAdapterRegistryDiscover(10, 102);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    assert(!entry->Adapter && entry->PendingDriver == 102);
    __AttachPendingPort(entry, 2000);
    assert(entry->Driver == 102 && entry->State == ADAPTER_ENTRY_ATTACHED);
    assert(clientsCreated == 3 && clientsDestroyed == 1);
    assert(g_removals == 0);

    // The replacement is a new instance. Packet calls that name the old one are
    // refused, so they can never reach the new driver on the same device and port.
    assert(entry->InstanceId != 0 && entry->InstanceId != firstInstance);
    {
        NetAdapterTxPacket_t tx;
        NetAdapterRxPacket_t rx;

        memset(&rx, 0, sizeof(rx));
        assert(NetworkAdapterRegistryTxAcquire(10, 0, firstInstance, &tx) == OS_ENOENT);
        assert(NetworkAdapterRegistryTxSubmit(10, 0, firstInstance, &tx, 60, 1) == OS_ENOENT);
        assert(NetworkAdapterRegistryTxCancel(10, 0, firstInstance, &tx) == OS_ENOENT);
        assert(NetworkAdapterRegistryRxRelease(10, 0, firstInstance, &rx) == OS_ENOENT);
        // Instance zero is never valid, even though a pending port has it.
        assert(NetworkAdapterRegistryTxAcquire(10, 0, 0, &tx) == OS_ENOENT);
        // The current instance reaches the adapter, whatever it then answers.
        assert(NetworkAdapterRegistryTxAcquire(10, 0, entry->InstanceId, &tx) != OS_ENOENT);
    }

    // A consumer that is installed late is told the state and then the link of an
    // adapter that is already running, because the adapter reports a link only
    // when it changes and would never repeat it.
    entry->Adapter->Link = (struct ctt_netadapter_link){ .sequence = 5, .status = CTT_NETADAPTER_LINK_STATUS_UP };
    {
        NetworkAdapterRegistryHooks_t hooks = { .State = ReplayState, .Link = ReplayLink };
        NetworkAdapterRegistrySetHooks(&hooks);
        assert(g_replayStates == 1 && g_replayLinks == 1);
        assert(g_replayOrder[0] == 's' && g_replayOrder[1] == 'l' && g_replayInstance == entry->InstanceId);
        NetworkAdapterRegistrySetHooks(NULL);
    }
    g_hooks.Removed = RecordRemoval;
    entry->Adapter->Info.port_count = 1;
    secondary->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(secondary);
    __UpdatePort(entry);
    assert(!NetworkAdapterRegistryFindPortLocked(10, 1));
    assert(g_removals == 1);

    NetworkAdapterRegistryDiscover(10, 103);
    NetworkAdapterRegistryRemove(10);
    assert(!entry->PendingDriver && entry->State == ADAPTER_ENTRY_REMOVING);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    __AttachPendingPort(entry, 3000);
    assert(!NetworkAdapterRegistryFindPortLocked(10, 0) && clientsCreated == clientsDestroyed);
    NetworkAdapterRegistryDiscover(11, 110);
    NetworkAdapterRegistryRemove(11);
    assert(!NetworkAdapterRegistryFindPortLocked(11, 0));

    usched_mtx_lock(&g_lock);
    thrd_t thread;
    assert(thrd_create(&thread, Announce, NULL) == thrd_success);
    assert(!NetworkAdapterRegistryFindPortLocked(20, 0));
    usched_mtx_unlock(&g_lock);
    thrd_join(thread, NULL);
    assert(NetworkAdapterRegistryFindPortLocked(20, 0)->PendingDriver == 200);
    NetworkAdapterRegistryRemove(20);

    // Removal between destruction and replacement still names the old instance.
    NetworkAdapterRegistryDiscover(30, 300);
    entry = NetworkAdapterRegistryFindPortLocked(30, 0);
    __AttachPendingPort(entry, 4000);
    firstInstance = entry->InstanceId;
    NetworkAdapterRegistryDiscover(30, 301);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    assert(!entry->Adapter && entry->InstanceId == firstInstance);
    assert(entry->State == ADAPTER_ENTRY_WAITING_FOR_DRIVER && entry->PendingDriver == 301);
    // The kept instance names a session that is gone. Calls that name it fail
    // with OS_ENOENT. An OS_EBUSY would make the caller retry a session that
    // cannot come back.
    {
        NetAdapterTxPacket_t tx;
        NetAdapterRxPacket_t rx;

        memset(&tx, 0, sizeof(tx));
        memset(&rx, 0, sizeof(rx));
        assert(NetworkAdapterRegistryTxAcquire(30, 0, firstInstance, &tx) == OS_ENOENT);
        assert(NetworkAdapterRegistryTxSubmit(30, 0, firstInstance, &tx, 60, 1) == OS_ENOENT);
        assert(NetworkAdapterRegistryTxCancel(30, 0, firstInstance, &tx) == OS_ENOENT);
        assert(NetworkAdapterRegistryRxRelease(30, 0, firstInstance, &rx) == OS_ENOENT);
    }
    NetworkAdapterRegistryRemove(30);
    assert(g_removedInstance == firstInstance && !__FindEntry(30, 0));

    // The initial INFO snapshot publishes the replacement identity before any
    // driver reply. Physical removal cannot be cleared by a subsequent close.
    g_hooks.State = RecordInitialState;
    NetworkAdapterRegistryDiscover(31, 310);
    entry = NetworkAdapterRegistryFindPortLocked(31, 0);
    __AttachPendingPort(entry, 5000);
    assert(g_initialInstance == entry->InstanceId);
    NetworkAdapterRegistryDiscover(31, 311);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    __AttachPendingPort(entry, 6000);
    assert(g_initialInstance == entry->InstanceId);
    NetworkAdapterRegistryRemove(31);
    assert(g_removedInstance == g_initialInstance && entry->State == ADAPTER_ENTRY_REMOVING);
    NetworkAdapterRegistryClosePortLocked(entry);
    assert(entry->State == ADAPTER_ENTRY_REMOVING);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    assert(!__FindEntry(31, 0));

    // An explicitly closed port keeps its configuration identity for removal,
    // but public operations must report that no active adapter exists.
    NetworkAdapterRegistryDiscover(32, 320);
    entry = NetworkAdapterRegistryFindPortLocked(32, 0);
    __AttachPendingPort(entry, 7000);
    firstInstance = entry->InstanceId;
    NetworkAdapterRegistryClosePortLocked(entry);
    assert(entry->State == ADAPTER_ENTRY_CLOSING);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    assert(__FindEntry(32, 0) && !NetworkAdapterRegistryFindPortLocked(32, 0));
    assert(entry->State == ADAPTER_ENTRY_CLOSED && entry->InstanceId == firstInstance);
    assert(NetworkAdapterRegistrySnapshot(32, 0, &snapshot) == OS_ENOENT);
    assert(NetworkAdapterRegistrySetRunning(32, 0, true) == OS_ENOENT);
    {
        NetAdapterTxPacket_t tx;

        assert(NetworkAdapterRegistryTxAcquire(32, 0, firstInstance, &tx) == OS_ENOENT);
    }
    NetworkAdapterRegistryRemove(32);
    assert(g_removedInstance == firstInstance && !__FindEntry(32, 0));
    assert(clientsCreated == clientsDestroyed);

    // A removed port is reported once, however often the removal of its device
    // arrives. The port keeps its instance while its session is still closing,
    // so a second removal in that time finds the same instance again.
    g_removals = 0;
    NetworkAdapterRegistryDiscover(33, 330);
    entry = NetworkAdapterRegistryFindPortLocked(33, 0);
    __AttachPendingPort(entry, 8000);
    firstInstance = entry->InstanceId;
    NetworkAdapterRegistryRemove(33);
    assert(g_removals == 1 && g_removedInstance == firstInstance);
    assert(entry->Adapter && entry->InstanceId == firstInstance);
    assert(entry->State == ADAPTER_ENTRY_REMOVING);
    NetworkAdapterRegistryRemove(33);
    assert(g_removals == 1 && entry->State == ADAPTER_ENTRY_REMOVING);
    // A driver that is announced while the old session closes is dropped by
    // the next removal, which still reports nothing.
    NetworkAdapterRegistryDiscover(33, 331);
    assert(entry->PendingDriver == 331 && entry->State == ADAPTER_ENTRY_REMOVING);
    NetworkAdapterRegistryRemove(33);
    assert(g_removals == 1 && !entry->PendingDriver);
    // A consumer that is installed now was not told, so it gets the report.
    // The replay tells the state and the link of the port first, and the
    // removal last, so nothing follows the removal.
    entry->Adapter->Link = (struct ctt_netadapter_link){ .sequence = 7, .status = CTT_NETADAPTER_LINK_STATUS_UP };
    {
        NetworkAdapterRegistryHooks_t hooks = { .State = RecordOrderState, .Link = RecordOrderLink,
                                        .Removed = RecordOrderRemoval };
        g_orderCount = 0;
        NetworkAdapterRegistrySetHooks(&hooks);
        assert(g_removals == 2 && g_removedInstance == firstInstance);
        assert(g_orderCount == 3 && g_order[0] == 's' && g_order[1] == 'l' && g_order[2] == 'r');
        NetworkAdapterRegistrySetHooks(NULL);
        g_hooks.Removed = RecordRemoval;
    }
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    assert(!__FindEntry(33, 0) && !entry->InstanceId);
    NetworkAdapterRegistryRemove(33);
    assert(g_removals == 2);

    // A port that a replacement driver no longer has is reported once as well.
    // The worker looks at the port count on every pass, and a removal of the
    // device afterwards only reports the port that was still there.
    g_removals = 0;
    NetworkAdapterRegistryDiscover(34, 340);
    entry = NetworkAdapterRegistryFindPortLocked(34, 0);
    __AttachPendingPort(entry, 9000);
    entry->Adapter->Info.port_count = 2;
    __UpdatePort(entry);
    secondary = NetworkAdapterRegistryFindPortLocked(34, 1);
    __AttachPendingPort(secondary, 9000);
    uint64_t secondaryInstance = secondary->InstanceId;
    NetworkAdapterRegistryDiscover(34, 341);
    assert(secondary->State == ADAPTER_ENTRY_CLOSING && g_removals == 0);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    __AttachPendingPort(entry, 9000);
    assert(entry->Adapter && entry->Driver == 341);
    entry->Adapter->Info.port_count = 1;
    __UpdatePort(entry);
    assert(g_removals == 1 && g_removedInstance == secondaryInstance);
    assert(secondary->Adapter && secondary->State == ADAPTER_ENTRY_REMOVING);
    __UpdatePort(entry);
    assert(g_removals == 1);
    NetworkAdapterRegistryRemove(34);
    assert(g_removals == 2 && g_removedInstance == entry->InstanceId);
    assert(entry->State == ADAPTER_ENTRY_REMOVING);
    secondary->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(secondary);
    entry->Adapter->State = NET_ADAPTER_CLOSED;
    __UpdatePort(entry);
    assert(!__FindEntry(34, 0) && !__FindEntry(34, 1));
    assert(clientsCreated == clientsDestroyed);

    TestReattachDelays();
    TestQuarantineIsNotReattached();
    TestRemovalClosesTheSession();
    TestHeldPacketDelaysTheRemoval();
    TestDeviceComesBackAfterRemoval();
    TestLostPortStillAsksItsDriver();
    TestDriverWithoutTheDevice();
    TestOtherFailuresKeepThePort();
    TestListedPortWithoutTheDevice();
    TestReplacementWins();
    TestRequestedEndStays();
    TestReattachHooks();
    TestLogLines();
    TestPassSkipsIdleSlots();
    TestScanWaitIsNotCounted();
    TestNextDeadline();
    TestWaitEndsAtTheDeadline();
    TestCallsWakeTheWorker();
    assert(clientsCreated == clientsDestroyed);
    mtx_destroy(&g_hostLock);
    puts("adapter registry: PASS (replacement, quarantine, removal, repeated removal, multiport, "
         "callback locking, reattach, driver without the device, log lines, idle worker)");
    return 0;
}
