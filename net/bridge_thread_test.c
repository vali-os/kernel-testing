/**
 * Threaded host test for the bridge. One thread plays the adapter worker and
 * calls the hooks, another is the stack worker. It checks that every
 * accepted buffer is released exactly once and that every accepted transmit
 * reports one result. Run it under ThreadSanitizer (core_test.py --tsan) to
 * check the memory ordering of the queues and of the published state.
 *
 * A second part lets a fault of the hook side meet a stop of the stack
 * worker, and checks that the bridge stays faulted.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "util/ring.h"
#include "core/core.h"
#include "core_access.h"
#include <pthread.h>
#include <sched.h>

#define DEVICE      1
#define PORT        0
#define TOKENS      32
#define RX_FRAMES   30000
#define TX_FRAMES   4000
#define TEST_TYPE   0x88B5
// How often the fault and the stop are started together, and how many
// different delays the stop is tried with.
#define FAULT_ROUNDS      2000
#define FAULT_DELAY_STEPS 200

typedef struct Fixture {
    NetCore_t*      Core;
    pthread_mutex_t WakeLock;
    pthread_cond_t  Wake;
    bool            WakePending;

    // Receive tokens. A token is free to be offered again once released.
    atomic_bool     InFlight[TOKENS];
    atomic_uint     Accepted;
    atomic_uint     Released;
    uint8_t         Frames[TOKENS][96];

    // Cookies of submitted frames, from the stack worker to the adapter thread.
    NetRing_t       Submitted;
    uint64_t        Cookies[256];
    atomic_uint     TxSubmitted;

    atomic_bool     AdapterDone;
    atomic_uint     Completions;
    uint8_t         Slot[2048];
    bool            SlotHeld;

    // The fault part. While FailSubmit is set, a submit fails and so does the
    // cancel of its slot. FailedCookie is the cookie of that submit. The
    // thread that reports a result for it sets Ready and waits for Go.
    bool            FailSubmit;
    uint64_t        FailedCookie;
    atomic_bool     Ready;
    atomic_bool     Go;
} Fixture_t;

static uint64_t
Clock(void* context)
{
    struct timespec now;
    (void)context;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static oserr_t
BackendRelease(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterRxPacket_t* packet)
{
    Fixture_t* fixture = context;
    uint32_t   id = packet->Private.Storage.Copy.Slot;

    // Exactly once: the token must be in flight, and is not afterwards.
    CHECK(atomic_exchange(&fixture->InFlight[id], false) == true);
    atomic_fetch_add(&fixture->Released, 1);
    memset(packet, 0, sizeof(*packet));
    return OS_EOK;
}

static oserr_t
BackendAcquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fixture_t* fixture = context;

    // Every fourth attempt is busy, so the retry path runs under load too.
    static unsigned attempts;
    if (++attempts % 4 == 0) {
        return OS_EBUSY;
    }
    CHECK(!fixture->SlotHeld);
    fixture->SlotHeld = true;
    packet->Data = fixture->Slot;
    packet->Capacity = sizeof(fixture->Slot);
    return OS_EOK;
}

static oserr_t
BackendSubmit(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet,
              uint32_t length, uint64_t cookie)
{
    Fixture_t* fixture = context;
    uint32_t   index;

    CHECK(fixture->SlotHeld);
    if (fixture->FailSubmit) {
        fixture->FailedCookie = cookie;
        return OS_EBUSY;
    }

    index = atomic_fetch_add(&fixture->TxSubmitted, 1) % 256;
    fixture->SlotHeld = false;
    fixture->Cookies[index] = cookie;
    // The ring holds the index, and the cookie is published by its release store.
    CHECK(NetRingPush(&fixture->Submitted, index));
    memset(packet, 0, sizeof(*packet));
    return OS_EOK;
}

static oserr_t
BackendCancel(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fixture_t* fixture = context;

    if (fixture->FailSubmit) {
        return OS_EBUSY;
    }
    fixture->SlotHeld = false;
    return OS_EOK;
}

static oserr_t
WakeWorker(void* context)
{
    Fixture_t* fixture = context;

    pthread_mutex_lock(&fixture->WakeLock);
    fixture->WakePending = true;
    pthread_cond_signal(&fixture->Wake);
    pthread_mutex_unlock(&fixture->WakeLock);
    return OS_EOK;
}

static void
Completion(void* context, uint64_t cookie, oserr_t status)
{
    Fixture_t* fixture = context;

    // Only a frame that the adapter took reports a result, and the adapter
    // model sends every frame it took.
    CHECK(status == OS_EOK);
    atomic_fetch_add(&fixture->Completions, 1);
}

static void
Handler(void* context, uint64_t now, NetPacketContext_t* packets, NetPacketRef_t* packet,
        const NetEthernetHeader_t* header)
{
    CHECK_OK(NetPacketRelease(packets, packet));
}

// Plays the adapter worker: reports state, offers received frames and returns
// the results of submitted transmits, some of them twice.
static void*
AdapterThread(
    void* argument)
{
    Fixture_t*          fixture = argument;
    NetBridge_t*        bridge = NetCoreGetBridge(fixture->Core);
    NetAdapterStatus_t  running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
    NetAdapterStatus_t  stopped = { .State = NET_ADAPTER_STOPPED, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
    struct ctt_netadapter_link link = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    uint64_t            random = 11;
    unsigned            offered = 0;
    unsigned            sent = 0;
    uint32_t            index;
    uint32_t            id = 0;

    NetTestOnState(bridge, DEVICE, PORT, 1, &running);
    NetTestOnLink(bridge, DEVICE, PORT, 1, &link);

    while (offered < RX_FRAMES || atomic_load(&fixture->Completions) < TX_FRAMES) {
        // Transmit results.
        while (NetRingPop(&fixture->Submitted, &index)) {
            NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fixture->Cookies[index], OS_EOK);
            if (NetTestRandom(&random) % 8 == 0) {
                // A repeated result must be ignored.
                NetTestOnTransmitted(bridge, DEVICE, PORT, 1, fixture->Cookies[index], OS_EOK);
            }
        }

        if (offered >= RX_FRAMES) {
            sched_yield();
            continue;
        }

        // A short stop and restart now and then. Frames offered while it is
        // stopped are refused, which is allowed.
        if (NetTestRandom(&random) % 500 == 0) {
            NetTestOnState(bridge, DEVICE, PORT, 1, &stopped);
            NetTestOnState(bridge, DEVICE, PORT, 1, &running);
        }

        if (!atomic_load(&fixture->InFlight[id])) {
            NetAdapterRxPacket_t packet;
            memset(&packet, 0, sizeof(packet));
            fixture->Frames[id][12] = TEST_TYPE >> 8;
            fixture->Frames[id][13] = TEST_TYPE & 0xFF;
            packet.Data = fixture->Frames[id];
            packet.Length = sizeof(fixture->Frames[id]);
            packet.Private.Storage.Copy.Slot = id;

            // The token is marked before it is offered, since the worker may
            // release it before the offer returns.
            atomic_store(&fixture->InFlight[id], true);
            if (NetTestOfferRx(bridge, DEVICE, PORT, 1, &packet)) {
                atomic_fetch_add(&fixture->Accepted, 1);
            } else {
                atomic_store(&fixture->InFlight[id], false);
            }
            offered++;
            id = (id + 1) % TOKENS;
        } else {
            sched_yield();
        }
        sent++;
    }
    (void)sent;
    atomic_store(&fixture->AdapterDone, true);
    return NULL;
}

static void
WaitForWake(
    Fixture_t* fixture)
{
    struct timespec until;

    pthread_mutex_lock(&fixture->WakeLock);
    if (!fixture->WakePending) {
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 1000000;
        if (until.tv_nsec >= 1000000000) {
            until.tv_sec++;
            until.tv_nsec -= 1000000000;
        }
        pthread_cond_timedwait(&fixture->Wake, &fixture->WakeLock, &until);
    }
    fixture->WakePending = false;
    pthread_mutex_unlock(&fixture->WakeLock);
}

static NetPacketRef_t
MakeFrame(
    NetPacketContext_t* packets)
{
    NetPacketRef_t frame = NET_PACKET_REF_INVALID;
    uint8_t        bytes[80] = { 0 };

    CHECK_OK(NetPacketCreate(packets, 0, &frame));
    CHECK_OK(NetPacketAppendCopy(packets, &frame, bytes, sizeof(bytes)));
    CHECK_OK(NetPacketSeal(packets, &frame));
    return frame;
}

// Fills in the configuration of a stack whose registry is the fixture.
static void
FillConfig(
    Fixture_t*       fixture,
    NetCoreConfig_t* config)
{
    memset(config, 0, sizeof(*config));
    config->Packets = (NetPacketConfig_t) {
        .MaxPackets = 64, .MaxExternal = 16, .MaxPacketBytes = 4096,
        .BlockPoolCount = 2, .BlockPools = { { 256, 64 }, { 2048, 8 } }
    };
    config->Bridge.RxRecords = 16;
    config->Bridge.TxRecords = 8;
    config->Bridge.TxPerInterface = 8;
    config->Bridge.MaxPorts = 2;
    config->Bridge.RetryNanoseconds = 20000;
    config->Bridge.Backend = (NetBridgeBackend_t) {
        .Context = fixture, .RxRelease = BackendRelease, .TxAcquire = BackendAcquire,
        .TxSubmit = BackendSubmit, .TxCancel = BackendCancel
    };
    config->MaxInterfaces = 2;
    config->MaxRoutes = 2;
    config->MaxAddresses = 4;
    config->Output = (NetOutputConfig_t) {
        .MaxRequests = 4, .MaxBytes = 4096, .MaxReselections = 2, .WaitNanoseconds = 1000000, .RetryNanoseconds = 1000
    };
    config->MaxTimers = 2;
    config->MaxCommands = 8;
    config->SourceQuota = 8;
    config->MaxItemsPerPass = 16;
    config->MaxPassNanoseconds = 50000;
    config->Now = Clock;
    config->Wake = WakeWorker;
    config->WakeContext = fixture;
    config->LinkFrameResult = Completion;
    config->LinkFrameResultContext = fixture;
}

// Plays the hook side: reports a result for the submit that failed. The
// bridge cannot tell who still uses the slot, so it faults.
static void*
FaultThread(
    void* argument)
{
    Fixture_t* fixture = argument;

    atomic_store(&fixture->Ready, true);
    while (!atomic_load(&fixture->Go)) {
    }
    NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), DEVICE, PORT, 1, fixture->FailedCookie, OS_EOK);
    return NULL;
}

// One round: a stack whose only frame failed at submit and could not be
// cancelled, then a fault and a stop that start together. The stop waits for
// a number of loop turns first. The rounds use different numbers, so the stop
// lands before, during and after the fault.
static void
RunFaultRound(
    Fixture_t* fixture,
    uint32_t   stopDelay)
{
    NetAdapterStatus_t         running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
    struct ctt_netadapter_link link = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    NetCoreConfig_t            config;
    NetBridge_t*               bridge;
    NetBindingRef_t            binding;
    NetPacketRef_t             frame;
    pthread_t                  fault;
    volatile uint32_t          turn;

    FillConfig(fixture, &config);
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
    bridge = NetCoreGetBridge(fixture->Core);

    // No other thread runs yet, so this thread is the hook side for now.
    NetTestOnState(bridge, DEVICE, PORT, 1, &running);
    NetTestOnLink(bridge, DEVICE, PORT, 1, &link);
    while (NetInterfaceTableFindBinding(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, 1, &binding) != OS_EOK) {
        NetCoreRunPass(fixture->Core);
    }
    CHECK_OK(NetCoreSetAdminState(fixture->Core, DEVICE, PORT, 1, true));

    // The sender is told about the failed submit at once and keeps its
    // packet. The adapter model is busy on every fourth acquire, which is
    // refused the same way before the submit is reached, so the frame is
    // tried until its submit has run. The record of that submit keeps the
    // adapter slot, because the cancel fails too.
    fixture->FailSubmit = true;
    fixture->FailedCookie = 0;
    frame = MakeFrame(NetCoreGetPackets(fixture->Core));
    do {
        CHECK_STATUS(OS_EBUSY, NetCoreEnqueueLinkFrame(fixture->Core, &frame, &binding, NET_PACKET_CLASS_DATA, 1));
    } while (fixture->FailedCookie == 0);
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(fixture->Core), &frame));

    // The stop is one step of the stack worker, and the fault is one hook call.
    atomic_store(&fixture->Ready, false);
    atomic_store(&fixture->Go, false);
    CHECK(pthread_create(&fault, NULL, FaultThread, fixture) == 0);
    while (!atomic_load(&fixture->Ready)) {
        sched_yield();
    }
    atomic_store(&fixture->Go, true);
    for (turn = 0; turn < stopDelay; turn++) {
    }
    NetBridgeStopAdmission(bridge);
    CHECK(pthread_join(fault, NULL) == 0);

    // The fault is there whichever came first, and no later stop removes it.
    CHECK(NetBridgeIsFaulted(bridge));
    NetBridgeStopAdmission(bridge);
    CHECK(NetBridgeIsFaulted(bridge));

    // The cancel works now, so the record is settled and the stack drains.
    fixture->FailSubmit = false;
    while (NetCoreShutdown(fixture->Core) != OS_EOK) {
        sched_yield();
    }
    CHECK(NetBridgeIsFaulted(bridge));
    CHECK_OK(NetCoreDestroy(fixture->Core));
}

// A fault of the hook side and a stop of the stack worker can happen at
// the same time. The bridge must be faulted afterwards in every order.
static void
TestFaultMeetsStop(void)
{
    static Fixture_t fixture;
    uint32_t         round;

    pthread_mutex_init(&fixture.WakeLock, NULL);
    pthread_cond_init(&fixture.Wake, NULL);
    for (round = 0; round < FAULT_ROUNDS; round++) {
        RunFaultRound(&fixture, round % FAULT_DELAY_STEPS);
    }
    // The sender of each frame got the error of its submit. No result was
    // reported on top of that, neither for the error nor for the fault.
    CHECK(atomic_load(&fixture.Completions) == 0);
}

static Fixture_t g_fixture;

int
main(void)
{
    Fixture_t*       fixture = &g_fixture;
    NetCoreConfig_t config;
    pthread_t        adapter;
    NetBindingRef_t   binding;
    unsigned         enqueued = 0;

    FillConfig(fixture, &config);

    pthread_mutex_init(&fixture->WakeLock, NULL);
    pthread_cond_init(&fixture->Wake, NULL);
    CHECK_OK(NetRingInit(&fixture->Submitted, 256));
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
    CHECK_OK(NetEthernetRegister(NetCoreGetEthernet(fixture->Core), TEST_TYPE, Handler, fixture));
    CHECK(pthread_create(&adapter, NULL, AdapterThread, fixture) == 0);

    // Wait for the interface, as the real worker does when the state arrives.
    while (NetInterfaceTableFindBinding(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, 1, &binding) != OS_EOK) {
        NetCoreRunPass(fixture->Core);
        sched_yield();
    }
    CHECK_OK(NetCoreSetAdminState(fixture->Core, DEVICE, PORT, 1, true));

    for (;;) {
        bool busy = NetCoreRunPass(fixture->Core);

        // The worker is the only sender, so it creates frames as records free up.
        if (enqueued < TX_FRAMES) {
            NetPacketRef_t frame = MakeFrame(NetCoreGetPackets(fixture->Core));
            oserr_t        status = NetCoreEnqueueLinkFrame(fixture->Core, &frame, &binding,
                                                            NET_PACKET_CLASS_DATA, enqueued);
            if (status == OS_EOK) {
                enqueued++;
            } else {
                // The frame is refused at once when no record or adapter slot
                // is free, and while the adapter is briefly stopped. It was not
                // sent, so it is tried again on a later turn.
                CHECK(status == OS_EBUSY || status == OS_ENOTCONNECTED);
                CHECK_OK(NetPacketRelease(NetCoreGetPackets(fixture->Core), &frame));
            }
            busy = true;
        }

        if (atomic_load(&fixture->AdapterDone) && !busy &&
            atomic_load(&fixture->Completions) == TX_FRAMES &&
            atomic_load(&fixture->Released) == atomic_load(&fixture->Accepted)) {
            break;
        }
        if (!busy) {
            WaitForWake(fixture);
        }
    }

    CHECK(pthread_join(adapter, NULL) == 0);
    CHECK(atomic_load(&fixture->Accepted) > 0);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    NetRingDestroy(&fixture->Submitted);

    TestFaultMeetsStop();
    printf("bridge_thread_test: ok (%u received, %u sent)\n",
           atomic_load(&fixture->Accepted), atomic_load(&fixture->Completions));
    return 0;
}
