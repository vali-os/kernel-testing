/** Registry regression tests. Drive worker steps explicitly to cover discovery
 * interleavings without timing assumptions or a running guest. No real DMA is
 * submitted: state changes below model the outcome of remote close barriers.
 */
#include "session-private.h"
#include "host_timespec.h"
#include "registry.c"
#include "registry-lock.c"
#include "registry-calls.c"
#include <assert.h>
#include <stdio.h>
#include <threads.h>

// The registry has a single lock, so back the usched mutex with one host mutex.
static mtx_t g_hostLock;
void usched_mtx_init(struct usched_mtx* mutex, int type) { assert(mtx_init(&g_hostLock, mtx_plain) == thrd_success); }
void usched_mtx_lock(struct usched_mtx* mutex) { mtx_lock(&g_hostLock); }
int usched_mtx_trylock(struct usched_mtx* mutex) { return mtx_trylock(&g_hostLock) == thrd_success ? 0 : -1; }
void usched_mtx_unlock(struct usched_mtx* mutex) { mtx_unlock(&g_hostLock); }

gracht_protocol_t ctt_netadapter_client_protocol;
static unsigned clientsCreated, clientsDestroyed;
static bool failAllocation;
int NetAdapterClientCreate(int set, gracht_protocol_t* protocol, gracht_client_t** out)
{
    if (failAllocation) return -1;
    *out = (gracht_client_t*)(uintptr_t)++clientsCreated;
    return 0;
}
void NetAdapterClientDestroy(int set, gracht_client_t* client) { ++clientsDestroyed; }
gracht_conn_t gracht_client_iod(gracht_client_t* client) { return (gracht_conn_t)(uintptr_t)client; }
int write(int fd, const void* data, unsigned int length) { return (int)length; }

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
    mtx_destroy(&g_hostLock);
    puts("adapter registry: PASS (replacement, quarantine, retry, removal, repeated removal, multiport, "
         "callback locking)");
    return 0;
}
