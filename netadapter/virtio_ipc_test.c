/** Real PCI/IRQ/DMA/IPC acceptance test, enabled only in dedicated test images.
 * Uses normal deviced discovery and QEMU's isolated user-network gateway ARP.
 * The stack worker makes the registry calls (registry_worker.h).
 */
#include "registry_send.h"
#include <os/syslog.h>
#include <stdatomic.h>
#include <string.h>
#include <threads.h>

static atomic_uint g_tx;
static atomic_uint g_rx;
static atomic_bool g_failed;
static uuid_t      g_device;
static uuid_t      g_driver;
static uint8_t     g_mac[6];
static NetAdapterTxPacket_t g_closePacket;
static NetAdapterRxPacket_t g_heldRx[2];
static atomic_uint g_heldRxCount;
// The session of the last retained reply. Only the stack worker uses it.
static uint64_t    g_heldInstance;
#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            ERROR("VIRTIO NET FAIL line %d: %s", __LINE__, #condition);                            \
            return -1;                                                                             \
        }                                                                                          \
    } while (0)

static void
Pause(
        void)
{
    thrd_sleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
}

// Every packet call names the adapter instance it is meant for.
static uint64_t
Instance(void)
{
    NetAdapterSnapshot_t snapshot;
    CHECK(NetTestRegistrySnapshot(g_device, 0, &snapshot) == OS_EOK);
    return snapshot.InstanceId;
}

/** Check the addresses of an ARP reply from the gateway and count it. The
 * caller has checked that the frame is an ARP reply of at least 42 bytes.
 */
static void
CheckReply(
        const uint8_t* frame)
{
    const uint8_t gateway[4] = {10, 0, 2, 2};
    const uint8_t local[4] = {10, 0, 2, 15};
    if (memcmp(frame, g_mac, 6) || memcmp(frame + 28, gateway, 4) || memcmp(frame + 32, g_mac, 6) ||
        memcmp(frame + 38, local, 4)) {
        atomic_store(&g_failed, true);
    }
    atomic_fetch_add(&g_rx, 1);
}

/** Check every ARP reply and publish accepted RX ownership to the test thread.
 * It deliberately retains the first reply of each session through its remote close. A
 * later reply is checked and counted, then declined, so the adapter drops it.
 */
static bool
ReceivePacket(void* context, uuid_t device, uint32_t port, uint64_t instance, const NetAdapterRxPacket_t* packet)
{
    const uint8_t* frame = packet->Data;
    if (device != g_device || port || packet->Length < 42 ||
        frame[12] != 8 || frame[13] != 6 || frame[20] != 0 || frame[21] != 2) {
        return false;
    }
    unsigned index = atomic_load(&g_heldRxCount);
    if (index >= 2 || (index == 1 && instance == g_heldInstance)) {
        CheckReply(frame);
        return false;
    }
    g_heldRx[index] = *packet;
    g_heldInstance = instance;
    atomic_store(&g_heldRxCount, index + 1);
    CheckReply(frame);
    return true;
}

static void
Transmitted(
        void*    context,
        uuid_t   device,
        uint32_t port,
        uint64_t instance,
        uint64_t cookie,
        oserr_t  status)
{
    if (device != g_device || port) {
        return;
    }
    if (status != OS_EOK || cookie != atomic_load(&g_tx) + 1) {
        atomic_store(&g_failed, true);
    }
    atomic_fetch_add(&g_tx, 1);
}

// Wait until a session newer than the given instance runs.
static int
WaitRunning(
        uint64_t instance)
{
    NetAdapterSnapshot_t snapshot = {0};
    for (unsigned retry = 0; retry < 3000; ++retry) {
        oserr_t status = NetTestRegistrySnapshot(g_device, 0, &snapshot);
        CHECK(status == OS_EOK || status == OS_ENOENT);
        if (status == OS_EOK && snapshot.State == NET_ADAPTER_RUNNING && snapshot.InstanceId > instance) {
            return 0;
        }
        if (status == OS_EOK && (snapshot.State == NET_ADAPTER_FAILED || snapshot.State == NET_ADAPTER_QUARANTINED)) {
            ERROR("VIRTIO NET state=%u error=%u", snapshot.State, snapshot.LastError);
            CHECK(false);
        }
        Pause();
    }
    ERROR("VIRTIO NET timeout state=%u instance=%llu",
          snapshot.State,
          (unsigned long long)snapshot.InstanceId);
    CHECK(false);
}

// Close the port and wait until the driver has let go of its session. The registry keeps
// the closed session while the test holds a packet of it.
static int
ClosePort(
        void)
{
    NetAdapterSnapshot_t snapshot = {0};
    CHECK(NetTestRegistryClose(g_device, 0) == OS_EOK);
    for (unsigned retry = 0; retry < 3000; ++retry) {
        oserr_t status = NetTestRegistrySnapshot(g_device, 0, &snapshot);
        if (status == OS_ENOENT || (status == OS_EOK && snapshot.State == NET_ADAPTER_CLOSED)) {
            return 0;
        }
        CHECK(status == OS_EOK && snapshot.State != NET_ADAPTER_FAILED && snapshot.State != NET_ADAPTER_QUARANTINED);
        Pause();
    }
    ERROR("VIRTIO NET timeout state=%u while closing", snapshot.State);
    CHECK(false);
}

// Check a retained reply that outlived its session, and give it back.
static int
ReleaseReply(
        unsigned index)
{
    CHECK(atomic_load(&g_heldRxCount) == index + 1);
    const uint8_t* data = g_heldRx[index].Data;
    CHECK(g_heldRx[index].Length >= 42 && data[12] == 8 && data[13] == 6 && data[21] == 2);
    CHECK(!memcmp(data + 32, g_mac, 6));
    CHECK(NetTestRegistryRxRelease(g_device, 0, Instance(), &g_heldRx[index]) == OS_EOK);
    return 0;
}

static int
Exercise(
        void)
{
    NOTICE("VIRTIO NET START");
    bool found = false;
    for (unsigned retry = 0; retry < 3000; ++retry) {
        if (NetTestRegistryTestFindVirtual(&g_device, &g_driver) == OS_EOK) {
            found = true;
            break;
        }
        Pause();
    }
    CHECK(found);
    NetAdapterSnapshot_t snapshot;
    CHECK(NetTestRegistrySnapshot(g_device, 0, &snapshot) == OS_EOK);
    struct ctt_netadapter_mac mac = snapshot.Info.current_mac;
    uint8_t address[] = {mac.octet0, mac.octet1, mac.octet2, mac.octet3, mac.octet4, mac.octet5};
    memcpy(g_mac, address, sizeof(g_mac));
    NetworkAdapterRegistryHooks_t hooks = {.Transmitted = Transmitted, .ReceivePacket = ReceivePacket};
    CHECK(NetTestRegistrySetHooks(&hooks) == OS_EOK);
    uint64_t instance = 0;
    for (unsigned round = 1; round <= 2; ++round) {
        CHECK(WaitRunning(instance) == 0);
        // Deliberately short: driver must append initialized Ethernet padding
        // without changing the client-visible 42-byte completion length.
        // Construct the frame of the second session directly in shared TX storage. The first
        // copies a finished frame into a TX buffer through NetTestRegistrySend.
        NetAdapterTxPacket_t packet = {0};
        uint8_t copiedFrame[42] = {0};
        uint8_t* frame = copiedFrame;
        if (round == 2) {
            // This second builder stays unsubmitted through the close.
            CHECK(NetTestRegistryTxAcquire(g_device, 0, Instance(), &g_closePacket) == OS_EOK);
            CHECK(NetTestRegistryTxAcquire(g_device, 0, Instance(), &packet) == OS_EOK);
            CHECK(packet.Capacity >= sizeof(copiedFrame));
            frame = packet.Data;
            memset(frame, 0, sizeof(copiedFrame));
        }
        memset(frame, 0xff, 6);
        memcpy(frame + 6, g_mac, 6);
        frame[12] = 8;
        frame[13] = 6;
        frame[15] = 1;
        frame[16] = 8;
        frame[18] = 6;
        frame[19] = 4;
        frame[21] = 1;
        memcpy(frame + 22, g_mac, 6);
        frame[28] = 10;
        frame[30] = 2;
        frame[31] = 15;
        frame[38] = 10;
        frame[40] = 2;
        frame[41] = 2;
        if (round == 2) {
            oserr_t status = NetTestRegistryTxSubmit(g_device, 0, Instance(), &packet, sizeof(copiedFrame), round);
            if (status != OS_EOK) {
                (void)NetTestRegistryTxCancel(g_device, 0, Instance(), &packet);
            }
            CHECK(status == OS_EOK && packet.Data == NULL);
        } else {
            CHECK(NetTestRegistrySend(g_device, 0, Instance(), frame, sizeof(copiedFrame), round) == OS_EOK);
        }
        for (unsigned retry = 0;
             retry < 1000 && (atomic_load(&g_tx) < round || atomic_load(&g_rx) < round);
             ++retry) {
            Pause();
        }
        CHECK(!atomic_load(&g_failed) && atomic_load(&g_tx) == round && atomic_load(&g_rx) >= round);
        CHECK(NetTestRegistrySnapshot(g_device, 0, &snapshot) == OS_EOK);
        for (unsigned retry = 0; retry < 300 && (snapshot.Counters.tx_packets < 1 || snapshot.PendingBatches ||
                                                 snapshot.Buffers.TxOutstanding); ++retry) {
            Pause();
            CHECK(NetTestRegistrySnapshot(g_device, 0, &snapshot) == OS_EOK);
        }
        CHECK(!snapshot.Buffers.TxOutstanding && !snapshot.PendingBatches);
        CHECK(snapshot.Counters.tx_packets == 1 && snapshot.Counters.tx_bytes == sizeof(copiedFrame));
        CHECK(snapshot.Counters.rx_packets >= 1 && !snapshot.Counters.tx_errors &&
              !snapshot.Counters.rx_errors);
        instance = snapshot.InstanceId;
        CHECK(ClosePort() == 0);
        if (round == 2) {
            // Remote close fences DMA but must preserve our local writable lease.
            memset(g_closePacket.Data, 0x5a, g_closePacket.Capacity);
            CHECK(NetTestRegistryTxCancel(g_device, 0, Instance(), &g_closePacket) == OS_EOK);
        }
        CHECK(ReleaseReply(round - 1) == 0);
        NOTICE("VIRTIO NET PASS session %u: discovered PCI, ARP TX/RX, DMA stop and safe close", round);
        if (round == 1) {
            // A closed port attaches again when its driver is announced.
            CHECK(NetTestRegistryDiscover(g_device, g_driver) == OS_EOK);
        }
    }
    return 0;
}

static int
Run(
        void* unused)
{
    (void)unused;
    if (Exercise()) {
        // A failed check can leave the port open. Failure does not grant permission to free
        // an uncertain session.
        if (g_device && NetTestRegistryClose(g_device, 0) != OS_EOK) {
            ERROR("VIRTIO NET FAIL closing the port after a failure");
        }
        return -1;
    }
    NOTICE("VIRTIO NET PASS retained RX: replies survive a safe close");
    NOTICE("VIRTIO NET PASS direct TX: pool construction and held view across close");
    NOTICE("VIRTIO NET PASS all: discovery, real virtqueues, IRQ, reopen and safe close");
    return 0;
}

void
NetworkAdapterRegistryRunVirtioTests(
        void)
{
    thrd_t thread;
    if (thrd_create(&thread, Run, NULL) != thrd_success) {
        ERROR("VIRTIO NET FAIL starting test thread");
        return;
    }
    thrd_detach(thread);
}
