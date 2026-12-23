/**
 * Threaded host test for the shutdown of the stack while other threads submit
 * commands. Every command whose submit succeeded must run and be reported once,
 * none may be accepted after shutdown reported idle, and destroy must not free
 * the stack under a submitter. Run under ThreadSanitizer too.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "wire/bridge/bridge-private.h"
#include "core/core-private.h"
#include <pthread.h>
#include <sched.h>

#define PRODUCERS 4

typedef struct Fixture {
    NetCore_t*   Core;
    atomic_uint  Accepted;
    atomic_uint  Executed;
    atomic_uint  Completed;
    atomic_bool  ShutdownDone;
    atomic_uint  AcceptedAfterDone;
    atomic_uint  Running;
} Fixture_t;

static uint64_t
Clock(void* context)
{
    struct timespec now;
    (void)context;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static oserr_t NoRelease(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterRxPacket_t* k) { return OS_EOK; }
static oserr_t NoAcquire(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k) { return OS_ENOENT; }
static oserr_t NoSubmit(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k, uint32_t l, uint64_t o) { return OS_ENOENT; }
static oserr_t NoCancel(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k) { return OS_ENOENT; }
static void    TxDone(void* c, uint64_t k, oserr_t s) { }

static oserr_t
Execute(NetCore_t* core, void* context)
{
    atomic_fetch_add(&((Fixture_t*)context)->Executed, 1);
    return OS_EOK;
}

static void
Completed(void* context, const NetCommand_t* command, oserr_t status)
{
    CHECK(status == OS_EOK);
    atomic_fetch_add(&((Fixture_t*)context)->Completed, 1);
}

// Submits commands until the gate is closed. ShutdownDone is read before the
// submit. A submit that starts earlier may still be accepted, run and be reported
// before the shutdown ends, and the thread can be paused before it looks.
static void*
Producer(void* argument)
{
    Fixture_t* fixture = argument;
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = Execute, .FunctionContext = fixture,
                             .Completion = Completed, .CompletionContext = fixture };

    for (;;) {
        bool    shutdownDone = atomic_load(&fixture->ShutdownDone);
        oserr_t status = NetCoreSubmit(fixture->Core, &command);
        if (status == OS_EOK) {
            atomic_fetch_add(&fixture->Accepted, 1);
            if (shutdownDone) {
                atomic_fetch_add(&fixture->AcceptedAfterDone, 1);
            }
        } else if (status == OS_ENOTCONNECTED) {
            break;
        } else {
            CHECK(status == OS_EBUSY);
            sched_yield();
        }
    }
    atomic_fetch_sub(&fixture->Running, 1);
    return NULL;
}

static atomic_bool g_paused;
static atomic_bool g_release;

static void
PauseSubmitter(void)
{
    atomic_store(&g_paused, true);
    while (!atomic_load(&g_release)) {
        sched_yield();
    }
}

static void
MakeConfig(
    NetCoreConfig_t* config)
{
    memset(config, 0, sizeof(*config));
    config->Packets = (NetPacketConfig_t) {
        .MaxPackets = 8, .MaxExternal = 2, .MaxPacketBytes = 2048,
        .BlockPoolCount = 1, .BlockPools = { { 256, 8 } }
    };
    config->Bridge.RxRecords = 4;
    config->Bridge.TxRecords = 4;
    config->Bridge.TxPerInterface = 4;
    config->Bridge.MaxPorts = 2;
    config->Bridge.RetryNanoseconds = 1000;
    config->Bridge.Backend = (NetBridgeBackend_t) {
        .RxRelease = NoRelease, .TxAcquire = NoAcquire, .TxSubmit = NoSubmit, .TxCancel = NoCancel
    };
    config->MaxInterfaces = 2;
    config->MaxRoutes = 2;
    config->MaxAddresses = 4;
    config->Output = (NetOutputConfig_t) {
        .MaxRequests = 4, .MaxBytes = 4096, .MaxReselections = 2, .WaitNanoseconds = 1000000, .RetryNanoseconds = 1000
    };
    config->MaxTimers = 2;
    config->MaxCommands = 16;
    config->SourceQuota = 8;
    config->MaxItemsPerPass = 16;
    config->MaxPassNanoseconds = 50000;
    config->Now = Clock;
    config->LinkFrameResult = TxDone;
}

static void*
PausedProducer(void* argument)
{
    Fixture_t*   fixture = argument;
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = Execute, .FunctionContext = fixture,
                             .Completion = Completed, .CompletionContext = fixture };

    CHECK_OK(NetCoreSubmit(fixture->Core, &command));
    return NULL;
}

// A stack that still holds something refuses to be destroyed, and the refusal
// changes nothing: the stack still takes commands and runs them. Only a stack
// that is idle is freed.
static void
TestRefusedDestroyKeepsStackUsable(void)
{
    static Fixture_t fixture;
    NetCoreConfig_t  config;
    NetCommand_t     command = { .Type = NET_COMMAND_CALL, .Function = Execute, .FunctionContext = &fixture,
                                 .Completion = Completed, .CompletionContext = &fixture };

    // One pass must run both commands below. The short time budget of MakeConfig
    // can end a pass between them on a busy host.
    MakeConfig(&config);
    config.MaxPassNanoseconds = 1000000000;
    CHECK_OK(NetCoreCreate(&config, &fixture.Core));

    // A command that waits for the worker is something the stack holds.
    CHECK_OK(NetCoreSubmit(fixture.Core, &command));
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(fixture.Core));
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(fixture.Core));

    // The refusal left the submit gate open, so a second command gets in, and
    // the worker runs both.
    CHECK_OK(NetCoreSubmit(fixture.Core, &command));
    CHECK(!NetCoreRunPass(fixture.Core));
    CHECK(atomic_load(&fixture.Executed) == 2 && atomic_load(&fixture.Completed) == 2);

    // Nothing is held any more, so the stack is freed without a shutdown.
    CHECK_OK(NetCoreDestroy(fixture.Core));
}

// A submitter has passed the gate and has not published yet. Shutdown must not
// report idle, and destroy must refuse, until that command is published and run.
static void
TestPausedSubmitter(void)
{
    static Fixture_t fixture;
    NetCoreConfig_t  config;
    pthread_t        thread;
    uint32_t         i;

    MakeConfig(&config);
    CHECK_OK(NetCoreCreate(&config, &fixture.Core));
    NetCoreTestSubmitPause = PauseSubmitter;
    CHECK(pthread_create(&thread, NULL, PausedProducer, &fixture) == 0);
    while (!atomic_load(&g_paused)) {
        sched_yield();
    }

    for (i = 0; i < 100; i++) {
        CHECK_STATUS(OS_EBUSY, NetCoreShutdown(fixture.Core));
    }
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(fixture.Core));
    // The gate is closed now, so no other submitter gets in either.
    {
        NetCommand_t other = { .Type = NET_COMMAND_CALL, .Function = Execute };
        CHECK_STATUS(OS_ENOTCONNECTED, NetCoreSubmit(fixture.Core, &other));
    }

    atomic_store(&g_release, true);
    CHECK(pthread_join(thread, NULL) == 0);
    NetCoreTestSubmitPause = NULL;

    // The command that was already inside is run and reported before idle.
    CHECK_OK(NetCoreShutdown(fixture.Core));
    CHECK(atomic_load(&fixture.Executed) == 1 && atomic_load(&fixture.Completed) == 1);
    CHECK_OK(NetCoreDestroy(fixture.Core));
}

static atomic_bool g_offerPaused;
static atomic_bool g_offerRelease;
static atomic_bool g_offerAccepted;
static uint8_t     g_frame[64];

static void
PauseReceiver(void)
{
    atomic_store(&g_offerPaused, true);
    while (!atomic_load(&g_offerRelease)) {
        sched_yield();
    }
}

static void*
PausedReceiver(void* argument)
{
    NetCore_t*           core = argument;
    NetAdapterRxPacket_t packet = { .Data = g_frame, .Length = sizeof(g_frame) };

    atomic_store(&g_offerAccepted, NetTestOfferRx(NetCoreGetBridge(core), 1, 0, 1, &packet));
    return NULL;
}

// A receive hook has passed the admission check and has not taken a record
// yet. Shutdown must not report idle until the hook is done and its buffer
// has been drained. Otherwise the worker leaves while a buffer still arrives.
static void
TestPausedReceiver(void)
{
    NetCoreConfig_t    config;
    NetCore_t*         core;
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
    NetAdapterRxPacket_t other = { .Data = g_frame, .Length = sizeof(g_frame) };
    NetBridgeStats_t   stats;
    pthread_t          thread;
    uint32_t           i;

    MakeConfig(&config);
    CHECK_OK(NetCoreCreate(&config, &core));
    NetTestOnState(NetCoreGetBridge(core), 1, 0, 1, &status);
    NetBridgeTestOfferPause = PauseReceiver;
    CHECK(pthread_create(&thread, NULL, PausedReceiver, core) == 0);
    while (!atomic_load(&g_offerPaused)) {
        sched_yield();
    }

    for (i = 0; i < 100; i++) {
        CHECK_STATUS(OS_EBUSY, NetCoreShutdown(core));
    }
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    // Admission is closed now, so no other hook gets in.
    CHECK(!NetTestOfferRx(NetCoreGetBridge(core), 1, 0, 1, &other));

    atomic_store(&g_offerRelease, true);
    CHECK(pthread_join(thread, NULL) == 0);
    NetBridgeTestOfferPause = NULL;

    // The hook that was already inside took its buffer. It is drained and
    // given back before the stack is idle.
    CHECK(atomic_load(&g_offerAccepted));
    CHECK_STATUS(OS_EBUSY, NetCoreDestroy(core));
    for (i = 0; i < 100 && NetCoreShutdown(core) != OS_EOK; i++) {
    }
    CHECK_OK(NetCoreShutdown(core));
    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    CHECK(stats.RxAccepted == 1 && stats.RxRefusedStopped == 1);
    CHECK_OK(NetCoreDestroy(core));
}

int
main(void)
{
    static Fixture_t fixture;
    NetCoreConfig_t  config;
    pthread_t        threads[PRODUCERS];
    uint32_t         i;

    TestRefusedDestroyKeepsStackUsable();
    TestPausedSubmitter();
    TestPausedReceiver();
    memset(&config, 0, sizeof(config));
    config.Packets = (NetPacketConfig_t) {
        .MaxPackets = 8, .MaxExternal = 2, .MaxPacketBytes = 2048,
        .BlockPoolCount = 1, .BlockPools = { { 256, 8 } }
    };
    config.Bridge.RxRecords = 4;
    config.Bridge.TxRecords = 4;
    config.Bridge.TxPerInterface = 4;
    config.Bridge.MaxPorts = 2;
    config.Bridge.RetryNanoseconds = 1000;
    config.Bridge.Backend = (NetBridgeBackend_t) {
        .RxRelease = NoRelease, .TxAcquire = NoAcquire, .TxSubmit = NoSubmit, .TxCancel = NoCancel
    };
    config.MaxInterfaces = 2;
    config.MaxRoutes = 2;
    config.MaxAddresses = 4;
    config.Output = (NetOutputConfig_t) {
        .MaxRequests = 4, .MaxBytes = 4096, .MaxReselections = 2, .WaitNanoseconds = 1000000, .RetryNanoseconds = 1000
    };
    config.MaxTimers = 2;
    config.MaxCommands = 16;
    config.SourceQuota = 8;
    config.MaxItemsPerPass = 16;
    config.MaxPassNanoseconds = 50000;
    config.Now = Clock;
    config.LinkFrameResult = TxDone;

    CHECK_OK(NetCoreCreate(&config, &fixture.Core));
    atomic_store(&fixture.Running, PRODUCERS);
    for (i = 0; i < PRODUCERS; i++) {
        CHECK(pthread_create(&threads[i], NULL, Producer, &fixture) == 0);
    }

    // Let the producers run for a while, then shut down while they still submit.
    while (atomic_load(&fixture.Executed) < 20000) {
        NetCoreRunPass(fixture.Core);
    }
    while (NetCoreShutdown(fixture.Core) != OS_EOK) {
        sched_yield();
    }
    atomic_store(&fixture.ShutdownDone, true);

    // Nothing was accepted after the stack reported idle, and the queue stays empty.
    for (i = 0; i < PRODUCERS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    CHECK(atomic_load(&fixture.AcceptedAfterDone) == 0);
    CHECK(atomic_load(&fixture.Accepted) == atomic_load(&fixture.Executed));
    CHECK(atomic_load(&fixture.Accepted) == atomic_load(&fixture.Completed));
    CHECK_OK(NetCoreShutdown(fixture.Core));
    CHECK_OK(NetCoreDestroy(fixture.Core));
    printf("stack_shutdown_test: ok (%u commands)\n", atomic_load(&fixture.Completed));
    return 0;
}
