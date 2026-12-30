/** Boot-only IPC acceptance workload. Runs inside netd; the fake lives in a
 * separate service. The stack worker makes the registry calls (registry_worker.h).
 * Assertions observe callbacks and snapshots of the existing
 * adapter executor, never bypassing the generated client or pool manager.
 */
#include "fake.h"
#include "registry_send.h"
#include <os/syslog.h>
#include <internal/_syscalls.h>
#include <stdatomic.h>
#include <string.h>
#include <threads.h>

static atomic_uint g_tx, g_rx;
static atomic_ullong g_txSeen;
static atomic_bool g_failed;
// RX packets that ReceivePacket accepted, passed from the stack worker to
// the test thread, which releases them. The hook only writes the entry at
// g_heldWrite and the test thread only releases the entry at g_heldRead.
static struct { NetAdapterRxPacket_t Packet; uint64_t Instance; } g_held[NETADAPTER_TEST_FRAMES];
static atomic_uint g_heldWrite, g_heldRead;
#define CHECK(condition) do { if (!(condition)) { \
    ERROR("NETADAPTER IPC FAIL line %d: %s", __LINE__, #condition); \
    atomic_store(&g_failed, true); return -1; } } while (0)

static void Pause(void) { thrd_sleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL); }

/** Distinct Ethernet payloads expose stale-slot reads, truncation and duplicate
 * delivery. IDs run on from one phase to the next, so a delayed callback of an
 * earlier phase also fails.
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
        oserr_t status = NetTestRegistryRxRelease(NETADAPTER_FAKE_DEVICE, 0,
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
    if (status != OS_EOK || cookie >= 3 * NETADAPTER_TEST_FRAMES) atomic_store(&g_failed, true);
    else {
        unsigned long long mask = 1ull << cookie;
        if (atomic_fetch_or(&g_txSeen, mask) & mask) atomic_store(&g_failed, true);
    }
    atomic_fetch_add(&g_tx, 1);
}
// Wait until a session newer than the given instance runs.
static int WaitRunning(uint64_t instance)
{
    NetAdapterSnapshot_t snapshot = { 0 };
    for (unsigned i = 0; i < 3000; ++i) {
        CHECK(!atomic_load(&g_failed));
        oserr_t status = NetTestRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot);
        // A closed port is missing until the end of the pass that announced it again.
        CHECK(status == OS_EOK || status == OS_ENOENT);
        CHECK(status != OS_EOK || snapshot.State != NET_ADAPTER_QUARANTINED);
        if (status == OS_EOK && snapshot.InstanceId > instance && snapshot.State == NET_ADAPTER_RUNNING) return 0;
        Pause();
    }
    ERROR("NETADAPTER IPC timeout state=%u instance=%llu error=%u", snapshot.State,
          (unsigned long long)snapshot.InstanceId, snapshot.LastError);
    CHECK(false);
}
// Close the port and wait until its session is gone.
static int ClosePort(void)
{
    NetAdapterSnapshot_t snapshot;
    CHECK(NetTestRegistryClose(NETADAPTER_FAKE_DEVICE, 0) == OS_EOK);
    for (unsigned i = 0; i < 3000; ++i) {
        // The registry destroys the closed session, and the port is then reported as
        // missing. A quarantined session stays.
        oserr_t status = NetTestRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot);
        if (status == OS_ENOENT) return 0;
        CHECK(status == OS_EOK && snapshot.State != NET_ADAPTER_QUARANTINED);
        Pause();
    }
    ERROR("NETADAPTER IPC FAIL safe close not confirmed");
    CHECK(false);
}
// Wait until netd knows the link with the given sequence. The fake loses the event about
// link 2, so netd can only learn it from a poll.
static int WaitLink(uint64_t sequence, enum ctt_netadapter_link_status status)
{
    NetAdapterSnapshot_t snapshot;
    for (unsigned i = 0; i < 3000; ++i) {
        CHECK(!atomic_load(&g_failed));
        CHECK(NetTestRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot) == OS_EOK);
        CHECK(snapshot.State == NET_ADAPTER_RUNNING && snapshot.Link.sequence <= sequence);
        if (snapshot.Link.sequence == sequence) { CHECK(snapshot.Link.status == status); return 0; }
        Pause();
    }
    ERROR("NETADAPTER IPC timeout link sequence=%llu wanted=%llu",
          (unsigned long long)snapshot.Link.sequence, (unsigned long long)sequence);
    CHECK(false);
}
// Every send names the adapter instance it is meant for.
static uint64_t Instance(void)
{
    NetAdapterSnapshot_t snapshot;
    CHECK(NetTestRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot) == OS_EOK);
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
    CHECK(NetTestRegistrySetHooks(&hooks) == OS_EOK);
    CHECK(NetTestRegistryTestAttach(NETADAPTER_FAKE_DEVICE, driver) == OS_EOK);

    // Session 1 loses nothing. Every counted frame came once.
    if (WaitRunning(0) || Traffic(0)) return -1;
    NetAdapterSnapshot_t snapshot;
    CHECK(NetTestRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot) == OS_EOK);
    // Counters are asynchronously refreshed, and the last batches are retired after their
    // frames. Wait for both before asserting that replay did not execute any frame twice in
    // the remote process.
    for (unsigned i = 0; i < 3000 && (snapshot.Counters.tx_packets < NETADAPTER_TEST_FRAMES ||
            snapshot.PendingBatches || snapshot.Buffers.UnackedCompletions); ++i) {
        Pause(); CHECK(NetTestRegistrySnapshot(NETADAPTER_FAKE_DEVICE, 0, &snapshot) == OS_EOK);
    }
    CHECK(snapshot.Counters.tx_packets == NETADAPTER_TEST_FRAMES && snapshot.Counters.rx_packets == snapshot.Counters.tx_packets);
    CHECK(snapshot.Counters.tx_bytes == NETADAPTER_TEST_FRAMES * NETADAPTER_TEST_FRAME_BYTES &&
        snapshot.Counters.rx_bytes == snapshot.Counters.tx_bytes && !snapshot.Counters.rx_no_buffer);
    CHECK(!snapshot.Buffers.TxOutstanding && !snapshot.PendingBatches);
    uint64_t instance = Instance();
    if (ClosePort()) return -1;
    NOTICE("NETADAPTER IPC PASS session 1: payloads, exactly-once execution, retirement and close");

    // Session 2 loses admissions, completions and drain answers. The port was closed, so it
    // is announced again.
    CHECK(NetTestRegistryTestAttach(NETADAPTER_FAKE_DEVICE, driver) == OS_EOK);
    if (WaitRunning(instance) || Traffic(NETADAPTER_TEST_FRAMES)) return -1;
    NOTICE("NETADAPTER IPC PASS session 2: every loss was recovered");

    // The fake loses the event about the link that goes down, and the one about its fault.
    instance = Instance();
    if (WaitLink(2, CTT_NETADAPTER_LINK_STATUS_DOWN)) return -1;
    NOTICE("NETADAPTER IPC PASS lost link event: found by a poll");
    if (WaitLink(3, CTT_NETADAPTER_LINK_STATUS_UP) || WaitRunning(instance)) return -1;
    NOTICE("NETADAPTER IPC PASS lost fault event: found by a poll, and the session was replaced");
    return Traffic(2 * NETADAPTER_TEST_FRAMES);
}

static int Run(void* unused)
{
    (void)unused;
    int result = Exercise();
    // Every exit after attachment requests a safe close. Failure does not grant
    // permission to free an uncertain session; the core may quarantine it.
    if (ClosePort()) return -1;
    if (result) return -1;
    // Keep observation hooks installed so delayed duplicates are not hidden.
    for (unsigned i = 0; i < 100; ++i) Pause();
    if (ReleaseHeld()) return -1;
    CHECK(!atomic_load(&g_failed) && atomic_load(&g_tx) == 3 * NETADAPTER_TEST_FRAMES && atomic_load(&g_rx) == atomic_load(&g_tx));
    NOTICE("NETADAPTER IPC PASS all: real IPC/SHM, replay, drain loss, lost link and fault, reopen and safe close");
    return 0;
}

void NetworkAdapterRegistryRunIpcTests(void)
{
    thrd_t thread;
    if (thrd_create(&thread, Run, NULL) != thrd_success) { ERROR("NETADAPTER IPC FAIL starting test thread"); return; }
    thrd_detach(thread);
}
