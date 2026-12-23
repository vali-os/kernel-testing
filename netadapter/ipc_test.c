/** Boot-only IPC acceptance workload. Runs inside netd; the fake lives in a
 * separate service. Assertions observe callbacks and snapshots of the existing
 * adapter executor, never bypassing the generated client or pool manager.
 */
#include "fake.h"
#include "registry_send.h"
#include <ddk/utils.h>
#include <internal/_syscalls.h>
#include <stdatomic.h>
#include <string.h>
#include <threads.h>

static atomic_uint g_tx, g_rx;
static atomic_ullong g_txSeen;
static atomic_bool g_failed;
// RX packets that ReceivePacket accepted, passed from the registry worker to
// the test thread, which releases them. The hook only writes the entry at
// g_heldWrite and the test thread only releases the entry at g_heldRead.
static struct { NetAdapterRxPacket_t Packet; uint64_t Instance; } g_held[NETADAPTER_TEST_FRAMES];
static atomic_uint g_heldWrite, g_heldRead;
#define CHECK(condition) do { if (!(condition)) { \
    ERROR("NETADAPTER IPC FAIL line %d: %s", __LINE__, #condition); \
    atomic_store(&g_failed, true); return -1; } } while (0)

static void Pause(void) { thrd_sleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL); }

/** Distinct Ethernet payloads expose stale-slot reads, truncation and duplicate
 * delivery. IDs run across both runs so a delayed prior-run callback also fails.
 */
static void Frame(unsigned id, unsigned char* bytes)
{
    for (unsigned i = 0; i < NETADAPTER_TEST_FRAME_BYTES; ++i) bytes[i] = (unsigned char)(id * 37 + i);
    memset(bytes, 0xff, 6);
    bytes[6] = 2; bytes[12] = 0x88; bytes[13] = 0xb5; // local experimental EtherType
    bytes[14] = (unsigned char)id;
}
/** Check a received frame and keep it for the test thread. A full g_held fails
 * the test, and the frame is then declined so the adapter drops it.
 */
static bool ReceivePacket(void* context, uuid_t device, uint32_t port, uint64_t instance,
                          const NetAdapterRxPacket_t* packet)
{
    if (device != NETADAPTER_FAKE_DEVICE || port) return false;
    unsigned id = atomic_load(&g_rx);
    unsigned char expected[NETADAPTER_TEST_FRAME_BYTES]; Frame(id, expected);
    if (packet->Length != sizeof(expected) || memcmp(packet->Data, expected, sizeof(expected))) {
        atomic_store(&g_failed, true);
    }
    unsigned write = atomic_load(&g_heldWrite);
    if (write - atomic_load(&g_heldRead) >= NETADAPTER_TEST_FRAMES) {
        ERROR("NETADAPTER IPC FAIL no room to keep RX frame %u", id);
        atomic_store(&g_failed, true);
        atomic_fetch_add(&g_rx, 1);
        return false;
    }
    g_held[write % NETADAPTER_TEST_FRAMES].Packet = *packet;
    g_held[write % NETADAPTER_TEST_FRAMES].Instance = instance;
    atomic_store(&g_heldWrite, write + 1);
    atomic_fetch_add(&g_rx, 1);
    return true;
}
// Release every RX packet that ReceivePacket kept so far.
static int ReleaseHeld(void)
{
    unsigned read = atomic_load(&g_heldRead);
    while (read != atomic_load(&g_heldWrite)) {
        oserr_t status = NetworkAdapterRegistryRxRelease(NETADAPTER_FAKE_DEVICE, 0,
                                                         g_held[read % NETADAPTER_TEST_FRAMES].Instance,
                                                         &g_held[read % NETADAPTER_TEST_FRAMES].Packet);
        CHECK(status == OS_EOK);
        atomic_store(&g_heldRead, ++read);
    }
    return 0;
}
static void Transmitted(void* context, uuid_t device, uint32_t port, uint64_t instance, uint64_t cookie,
                        oserr_t status)
{
    if (device != NETADAPTER_FAKE_DEVICE || port) return;
    if (status != OS_EOK || cookie >= 2 * NETADAPTER_TEST_FRAMES) atomic_store(&g_failed, true);
    else {
        unsigned long long mask = 1ull << cookie;
        if (atomic_fetch_or(&g_txSeen, mask) & mask) atomic_store(&g_failed, true);
    }
    atomic_fetch_add(&g_tx, 1);
}
static int WaitState(enum NetAdapterState state, uint64_t run)
{
    NetAdapterSnapshot_t snapshot;
    for (unsigned i = 0; i < 3000; ++i) {
        CHECK(!atomic_load(&g_failed));
        CHECK(NetworkAdapterRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot) == OS_EOK);
        CHECK(snapshot.State != NET_ADAPTER_FAILED && snapshot.State != NET_ADAPTER_QUARANTINED);
        if (snapshot.State == state && snapshot.Run == run) return 0;
        Pause();
    }
    ERROR("NETADAPTER IPC timeout state=%u wanted=%u error=%u", snapshot.State, state, snapshot.LastError);
    CHECK(false);
}
// Every send names the adapter instance it is meant for.
static uint64_t Instance(void)
{
    NetAdapterSnapshot_t snapshot;
    CHECK(NetworkAdapterRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot) == OS_EOK);
    return snapshot.InstanceId;
}
static int Traffic(unsigned base)
{
    for (unsigned i = 0; i < NETADAPTER_TEST_FRAMES; ++i) {
        unsigned char frame[NETADAPTER_TEST_FRAME_BYTES]; Frame(base + i, frame);
        oserr_t status = OS_EBUSY;
        for (unsigned retry = 0; retry < 3000 && status == OS_EBUSY; ++retry) {
            status = NetTestRegistrySend(NETADAPTER_FAKE_DEVICE, 0, Instance(), frame, sizeof(frame), base + i);
            if (status == OS_EBUSY) Pause();
        }
        CHECK(status == OS_EOK);
    }
    for (unsigned i = 0; i < 3000; ++i) {
        CHECK(!atomic_load(&g_failed));
        bool done = atomic_load(&g_tx) == base + NETADAPTER_TEST_FRAMES &&
            atomic_load(&g_rx) == base + NETADAPTER_TEST_FRAMES;
        // ReceivePacket keeps a frame before it counts it, so once done is
        // seen, this releases every frame of the run.
        if (ReleaseHeld()) return -1;
        if (done) return 0;
        Pause();
    }
    ERROR("NETADAPTER IPC traffic timeout tx=%u rx=%u", atomic_load(&g_tx), atomic_load(&g_rx));
    CHECK(false);
}
static int Exercise(void)
{
    NOTICE("NETADAPTER IPC START");
    uuid_t driver = UUID_INVALID;
    // Boot order is deliberately unspecified; retry named endpoint lookup, but
    // never turn a missing fake into an indefinite boot-test hang.
    for (unsigned i = 0; i < 3000; ++i) {
        if (Syscall_HandleLookup(NETADAPTER_FAKE_PATH, &driver) == OS_EOK) break;
        Pause();
    }
    CHECK(driver != UUID_INVALID);
    NetworkAdapterRegistryHooks_t hooks = { .ReceivePacket = ReceivePacket, .Transmitted = Transmitted };
    NetworkAdapterRegistrySetHooks(&hooks);
    CHECK(NetworkAdapterRegistryTestAttach(NETADAPTER_FAKE_DEVICE, driver) == OS_EOK);
    for (unsigned run = 1; run <= 2; ++run) {
        if (WaitState(NET_ADAPTER_RUNNING, run) || Traffic((run - 1) * NETADAPTER_TEST_FRAMES)) return -1;
        CHECK(NetworkAdapterRegistrySetRunning(NETADAPTER_FAKE_DEVICE, 0, false) == OS_EOK);
        if (WaitState(NET_ADAPTER_STOPPED, run)) return -1;
        NetAdapterSnapshot_t snapshot;
        CHECK(NetworkAdapterRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot) == OS_EOK);
        CHECK(!snapshot.Buffers.TxOutstanding && !snapshot.Buffers.RxOutstanding && !snapshot.PendingBatches);
        // Counters are asynchronously refreshed. Wait for them before asserting
        // that replay did not execute any frame twice in the remote process.
        for (unsigned i = 0; i < 3000 && snapshot.Counters.tx_packets < run * NETADAPTER_TEST_FRAMES; ++i) {
            Pause(); CHECK(NetworkAdapterRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot) == OS_EOK);
        }
        CHECK(snapshot.Counters.tx_packets == run * NETADAPTER_TEST_FRAMES && snapshot.Counters.rx_packets == snapshot.Counters.tx_packets);
        CHECK(snapshot.Counters.tx_bytes == run * NETADAPTER_TEST_FRAMES * NETADAPTER_TEST_FRAME_BYTES &&
            snapshot.Counters.rx_bytes == snapshot.Counters.tx_bytes && !snapshot.Counters.rx_no_buffer);
        NOTICE("NETADAPTER IPC PASS run %u: payloads, exactly-once execution, stop and retirement", run);
        if (run == 1) CHECK(NetworkAdapterRegistrySetRunning(NETADAPTER_FAKE_DEVICE, 0, true) == OS_EOK);
    }
    return 0;
}

static int Run(void* unused)
{
    (void)unused;
    int result = Exercise();
    // Every exit after attachment requests a safe close. Failure does not grant
    // permission to free an uncertain session; the core may quarantine it.
    if (NetworkAdapterRegistryClose(NETADAPTER_FAKE_DEVICE, 0) == OS_EOK) {
        NetAdapterSnapshot_t snapshot;
        bool closed = false;
        for (unsigned i = 0; i < 3000; ++i) {
            oserr_t status = NetworkAdapterRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot);
            // The registry may already have destroyed the closed session, and the
            // port is then reported as missing. A quarantined session stays.
            if (status == OS_ENOENT) { closed = true; break; }
            if (status != OS_EOK) { ERROR("NETADAPTER IPC FAIL snapshot after close: %u", status); break; }
            if (snapshot.State == NET_ADAPTER_CLOSED) { closed = true; break; }
            if (snapshot.State == NET_ADAPTER_QUARANTINED) break;
            Pause();
        }
        if (!closed) { ERROR("NETADAPTER IPC FAIL safe close not confirmed"); result = -1; }
    } else result = -1;
    if (result) return -1;
    // Keep observation hooks installed so delayed duplicates are not hidden.
    for (unsigned i = 0; i < 100; ++i) Pause();
    if (ReleaseHeld()) return -1;
    CHECK(!atomic_load(&g_failed) && atomic_load(&g_tx) == 2 * NETADAPTER_TEST_FRAMES && atomic_load(&g_rx) == atomic_load(&g_tx));
    NOTICE("NETADAPTER IPC PASS all: real IPC/SHM, replay, drain loss, restart and safe close");
    return 0;
}

void NetworkAdapterRegistryRunIpcTests(void)
{
    thrd_t thread;
    if (thrd_create(&thread, Run, NULL) != thrd_success) { ERROR("NETADAPTER IPC FAIL starting test thread"); return; }
    thrd_detach(thread);
}
