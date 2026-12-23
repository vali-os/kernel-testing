/**
 * Joined host test of the packet stack and the production adapter code.
 *
 * One test program holds the adapter registry (hooks, locking, instances), the
 * adapter core (sessions, queues, pools), the bridge, the stack worker and the
 * runtime, all compiled from the production sources. Only the boundaries of the
 * operating system and of the driver are replaced:
 *   - the usched mutex and job, the event set and the wake event are host
 *     primitives (a job is a thread),
 *   - the driver is the deterministic controller model of net_adapter_test.c,
 *     which answers the control requests, batches and events of the adapter,
 *   - shared memory is the mock of net_shm_mock.c.
 * The controller steps run while the registry lock is held, the way the registry
 * worker delivers events, so hooks run under that lock as in production.
 *
 * The runtime starts and stops on its own worker thread. The stop that races a
 * receive hook is forced with a pause inside the bridge.
 */

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <threads.h>
#include <time.h>

// The registry and the runtime call timespec_add of the Vali C library.
#include "host_timespec.h"

#include "registry.c"
#include "registry-lock.c"
#include "registry-calls.c"
#include "wire/bridge/bridge-private.h"

// The runtime frees the stack through this function, so a test can make one
// attempt fail the way a stack that still holds records would.
#include "core/core.h"
#include "core_access.h"

static bool g_refuseDestroy;

static oserr_t
TestCoreDestroy(
    NetCore_t* core)
{
    if (g_refuseDestroy) {
        g_refuseDestroy = false;
        return OS_EBUSY;
    }
    return NetCoreDestroy(core);
}

#define NetCoreDestroy TestCoreDestroy
#include "runtime/runtime.c"
#undef NetCoreDestroy
#include "runtime/config.c"
#include "runtime/backend.c"
#include "runtime/worker.c"

// The warnings of the interface query are counted.
static atomic_uint g_queryWarnings;
#pragma push_macro("WARNING")
#undef WARNING
#define WARNING(...) (atomic_fetch_add(&g_queryWarnings, 1), NetTestLog("WARN", __VA_ARGS__))
#include "runtime/interfaces.c"
#pragma pop_macro("WARNING")

#define main adapter_model_main
#include "net_adapter_test.c"
#undef main

#define DEVICE 10
#define PORT   0
#define DRIVER 2

/**
 * Operating system boundary.
 */

// The registry has a single lock, and so has the interface query. Both are
// pthread mutexes, since ThreadSanitizer does not see the C11 mutex functions
// of glibc.
static pthread_mutex_t g_hostLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_hostQueryLock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t*
HostLock(struct usched_mtx* mutex)
{
    return mutex == &g_queryLock ? &g_hostQueryLock : &g_hostLock;
}

void usched_mtx_init(struct usched_mtx* mutex, int type) { }

// Counts the calls of usched_mtx_lock, so a test can tell that a thread is about
// to wait. The order is relaxed. A stronger one would add an order between the
// threads that ThreadSanitizer sees and the system does not have.
static atomic_uint g_lockCalls;

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    atomic_fetch_add_explicit(&g_lockCalls, 1, memory_order_relaxed);
    pthread_mutex_lock(HostLock(mutex));
}

void usched_mtx_unlock(struct usched_mtx* mutex) { pthread_mutex_unlock(HostLock(mutex)); }
int usched_mtx_trylock(struct usched_mtx* mutex)
{
    if (pthread_mutex_trylock(HostLock(mutex)) != 0) {
        errno = EBUSY;
        return -1;
    }
    return 0;
}

// The condition of the interface query, the only one of the runtime. main sets
// it up on the monotonic clock, which is the clock of every usched deadline.
static pthread_cond_t g_hostQueryDone;

int usched_deadline_after_us(uint64_t microseconds, struct timespec* until)
{
    CHECK(clock_gettime(CLOCK_MONOTONIC, until) == 0);
    until->tv_sec += (time_t)(microseconds / 1000000);
    until->tv_nsec += (long)(microseconds % 1000000) * 1000;
    if (until->tv_nsec >= 1000000000) {
        until->tv_sec++;
        until->tv_nsec -= 1000000000;
    }
    return 0;
}

// Set by a test to run in place of the next wait, which then reports that its
// deadline has passed. It is called without the lock.
static void (*g_replaceQueryWait)(void);

int usched_cnd_timedwait(struct usched_cnd* condition, struct usched_mtx* mutex, const struct timespec* until)
{
    CHECK(condition == &g_queryDone && mutex == &g_queryLock);
    if (g_replaceQueryWait != NULL) {
        void (*replacement)(void) = g_replaceQueryWait;

        g_replaceQueryWait = NULL;
        pthread_mutex_unlock(&g_hostQueryLock);
        replacement();
        pthread_mutex_lock(&g_hostQueryLock);
        errno = ETIME;
        return -1;
    }
    if (pthread_cond_timedwait(&g_hostQueryDone, &g_hostQueryLock, until) != 0) {
        errno = ETIME;
        return -1;
    }
    return 0;
}

void usched_cnd_notify_all(struct usched_cnd* condition)
{
    CHECK(condition == &g_queryDone);
    pthread_cond_broadcast(&g_hostQueryDone);
}

// The registry worker is not run here. A sweep of its ports is, with the poll
// of the transport counted instead of done.
static uint32_t g_polls;
bool NetAdapterTransportPoll(struct AdapterEntry* entry, uint64_t now)
{
    g_polls++;
    return false;
}

int NetAdapterClientCreate(int set, struct AdapterEntry* entry, gracht_client_t** out)
{
    *out = (gracht_client_t*)(uintptr_t)1;
    return 0;
}
void NetAdapterClientDestroy(int set, gracht_client_t* client) { }
gracht_conn_t gracht_client_iod(gracht_client_t* client) { return (gracht_conn_t)(uintptr_t)client; }

// The wake event of the runtime: signaled by a write, reset by a read, and
// waited for with a deadline. The registry never uses its own event here.
#define MOCK_SET  1000
#define MOCK_WAKE 1001
static pthread_mutex_t g_mockLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_mockCondition = PTHREAD_COND_INITIALIZER;
static bool            g_mockSignaled;

// A test can make one step of NetworkRuntimeStart fail. The open flags tell
// if a failed start closed what it had opened, and closed nothing twice.
static bool g_failEventSet;
static bool g_failWakeEvent;
static bool g_failSetAdd;
static bool g_failJob;
static bool g_mockSetOpen;
static bool g_mockWakeOpen;

int eventd(int initial, int flags)
{
    if (g_failWakeEvent) {
        return -1;
    }
    CHECK(!g_mockWakeOpen);
    g_mockWakeOpen = true;
    return MOCK_WAKE;
}

int ioset(int flags)
{
    if (g_failEventSet) {
        return -1;
    }
    CHECK(!g_mockSetOpen);
    g_mockSetOpen = true;
    return MOCK_SET;
}

int ioset_ctrl(int set, int operation, int descriptor, struct ioset_event* event)
{
    return g_failSetAdd ? -1 : 0;
}

int close(int descriptor)
{
    if (descriptor == MOCK_SET) {
        CHECK(g_mockSetOpen);
        g_mockSetOpen = false;
    } else if (descriptor == MOCK_WAKE) {
        CHECK(g_mockWakeOpen);
        g_mockWakeOpen = false;
    }
    return 0;
}

int write(int descriptor, const void* data, unsigned int length)
{
    if (descriptor == MOCK_WAKE) {
        pthread_mutex_lock(&g_mockLock);
        g_mockSignaled = true;
        pthread_cond_signal(&g_mockCondition);
        pthread_mutex_unlock(&g_mockLock);
    }
    return (int)length;
}

int read(int descriptor, void* data, unsigned int length)
{
    if (descriptor == MOCK_WAKE) {
        pthread_mutex_lock(&g_mockLock);
        g_mockSignaled = false;
        pthread_mutex_unlock(&g_mockLock);
    }
    return (int)length;
}

int ioset_wait(int set, struct ioset_event* events, int count, struct timespec* until)
{
    int result = 0;

    pthread_mutex_lock(&g_mockLock);
    while (!g_mockSignaled) {
        if (pthread_cond_timedwait(&g_mockCondition, &g_mockLock, until) != 0) {
            break;
        }
    }
    if (g_mockSignaled) {
        events[0].events = IOSETSYN;
        events[0].data.iod = MOCK_WAKE;
        result = 1;
    }
    pthread_mutex_unlock(&g_mockLock);
    return result;
}

// A job is a thread, and there is only one.
static pthread_t g_jobThread;
static struct {
    usched_task_fn Entry;
    void*          Argument;
} g_mockJob;

static void*
JobMain(void* unused)
{
    g_mockJob.Entry(g_mockJob.Argument, NULL);
    return NULL;
}

void usched_job_parameters_init(struct usched_job_parameters* params) { memset(params, 0, sizeof(*params)); }

uuid_t
usched_job_queue3(usched_task_fn entry, void* argument, struct usched_job_parameters* params)
{
    if (g_failJob) {
        return UUID_INVALID;
    }
    g_mockJob.Entry = entry;
    g_mockJob.Argument = argument;
    CHECK(pthread_create(&g_jobThread, NULL, JobMain, NULL) == 0);
    return 1;
}

int
usched_job_join(uuid_t jobID, int* exitCode)
{
    CHECK(pthread_join(g_jobThread, NULL) == 0);
    *exitCode = 0;
    return 0;
}

/**
 * DHCP boundary. The link of the controller model is up, so the DHCP client of
 * the stack would send its first DISCOVER at a random time within a second of
 * every start. The controller model only takes the frames of SendFrame, and the
 * tests count what was sent. The runner links the call of ifconfig.c to this
 * function, so the client never hears of the link and stays silent.
 */

struct NetIfconfigDhcp;
void __wrap_NetIfconfigDhcpOnLinkUp(struct NetIfconfigDhcp* dhcp, const NetInterfaceRef_t* interfaceRef, uint64_t now);

void
__wrap_NetIfconfigDhcpOnLinkUp(struct NetIfconfigDhcp* dhcp, const NetInterfaceRef_t* interfaceRef, uint64_t now)
{
}

/**
 * Driver side. The controller model steps the adapter that the registry made.
 */

static struct Fake          g_model;
static struct AdapterEntry* g_entry;

static void
Pump(void)
{
    // The registry worker holds the lock while it hands requests to the driver
    // and delivers its events and replies.
    usched_mtx_lock(&g_lock);
    Step(&g_model);
    usched_mtx_unlock(&g_lock);
}

// The registry hands out a snapshot under its lock, and so does this.
static NetAdapterSnapshot_t
LockedSnapshot(void)
{
    NetAdapterSnapshot_t snapshot;

    usched_mtx_lock(&g_lock);
    snapshot = Snapshot(&g_model);
    usched_mtx_unlock(&g_lock);
    return snapshot;
}

static void
Nap(void)
{
    nanosleep(&(struct timespec) { .tv_nsec = 1000000 }, NULL);
}

// Steps the driver until the condition holds. Time here is an iteration count,
// not a clock, so a failure shows up as a limit and not as a hang.
#define PUMP_UNTIL(condition)                                                   \
    do {                                                                        \
        uint32_t iterations_ = 0;                                               \
        while (!(condition)) {                                                  \
            Pump();                                                             \
            Nap();                                                              \
            CHECK(++iterations_ < 5000);                                        \
        }                                                                       \
    } while (0)

// Waits for the stack worker, which runs on its own thread.
#define WAIT_UNTIL(condition)                                                   \
    do {                                                                        \
        uint32_t iterations_ = 0;                                               \
        while (!(condition)) {                                                  \
            Nap();                                                              \
            CHECK(++iterations_ < 5000);                                        \
        }                                                                       \
    } while (0)

static void
BringAdapterUp(void)
{
    NetworkAdapterRegistryDiscover(DEVICE, DRIVER);
    g_entry = NetworkAdapterRegistryFindPortLocked(DEVICE, PORT);
    CHECK(g_entry != NULL);
    __AttachPendingPort(g_entry, 1000);
    CHECK(g_entry->Adapter != NULL && g_entry->InstanceId != 0);

    // The controller model has eight slots per direction.
    g_entry->Adapter->Config.TxSlots = 8;
    g_entry->Adapter->Config.RxSlots = 8;
    g_entry->Adapter->Config.RetryMilliseconds = 20;
    g_entry->Adapter->Config.PollMilliseconds = 30;
    g_entry->Adapter->Config.IdlePollMilliseconds = 30;
    memset(&g_model, 0, sizeof(g_model));
    g_model.Adapter = g_entry->Adapter;

    PUMP_UNTIL(LockedSnapshot().State == NET_ADAPTER_RUNNING);
    PUMP_UNTIL(g_model.RxCount == 8 && !g_model.Events);
}

/**
 * Stack side. Commands are how another thread reaches the worker.
 */

static atomic_int g_commandDone;
static oserr_t    g_commandStatus;

static void
CommandDone(void* context, const NetCommand_t* command, oserr_t status)
{
    g_commandStatus = status;
    atomic_store(&g_commandDone, 1);
}

static oserr_t
RunCommand(
    NetCommand_t* command)
{
    atomic_store(&g_commandDone, 0);
    command->Completion = CommandDone;
    OK(NetCoreSubmit(g_runtime.Core, command));
    WAIT_UNTIL(atomic_load(&g_commandDone) == 1);
    return g_commandStatus;
}

// The interface appears on the worker when the state of the adapter has
// arrived, so a command for the instance only succeeds after that.
static void
WaitForInterface(void)
{
    NetCommand_t command;
    uint32_t     attempts = 0;

    do {
        memset(&command, 0, sizeof(command));
        command.Type = NET_COMMAND_SET_ADMIN_STATE;
        command.Device = DEVICE;
        command.Port = PORT;
        command.InstanceId = g_entry->InstanceId;
        command.AdminUp = true;
        if (RunCommand(&command) == OS_EOK) {
            return;
        }
        Nap();
    } while (++attempts < 2000);
    CHECK(false);
}

// A consumer on the worker, like a protocol stage: it sends a frame through
// the bridge for the adapter that is attached.
static oserr_t
SendFrame(NetCore_t* core, void* context)
{
    NetPacketContext_t* packets = NetCoreGetPackets(core);
    NetBindingRef_t     binding;
    NetPacketRef_t      frame = NET_PACKET_REF_INVALID;
    uint8_t             bytes[64];
    oserr_t             status;

    memset(bytes, 0xa5, sizeof(bytes));
    status = NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), DEVICE, PORT, g_entry->InstanceId, &binding);
    if (status != OS_EOK) {
        return status;
    }
    OK(NetPacketCreate(packets, 0, &frame));
    OK(NetPacketAppendCopy(packets, &frame, bytes, sizeof(bytes)));
    OK(NetPacketSeal(packets, &frame));
    status = NetTestSendPacket(core, &frame, &binding, NET_PACKET_CLASS_DATA, 77);
    if (status != OS_EOK) {
        OK(NetPacketRelease(packets, &frame));
    }
    return status;
}

static void
SubmitFrame(void)
{
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = SendFrame };
    OK(RunCommand(&command));
}

// The counters of the stack worker are only read on the worker.
static NetBridgeStats_t g_captured;

static oserr_t
CaptureStats(NetCore_t* core, void* context)
{
    NetBridgeGetStats(NetCoreGetBridge(core), &g_captured);
    return OS_EOK;
}

static NetBridgeStats_t
BridgeStats(void)
{
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = CaptureStats };
    OK(RunCommand(&command));
    return g_captured;
}

// Offers a frame to the stack the way the adapter does: the driver reports a
// completed receive buffer, and the adapter core offers it through the hook.
static void
ReceiveFrame(void)
{
    CHECK(g_model.RxCount > 0);
    usched_mtx_lock(&g_lock);
    Record(&g_model, &g_model.Rx[--g_model.RxCount], true, false);
    usched_mtx_unlock(&g_lock);
}

/**
 * Tests.
 */

static void*
LockedCaller(void* unused)
{
    NetworkAdapterRegistryLockStats_t stats;

    NetworkAdapterRegistryGetLockStats(&stats);
    return NULL;
}

// A caller that finds the registry lock taken waits, and only that wait is
// timed. A caller that finds it free is counted without a clock reading.
static void
TestLockWaitIsMeasured(void)
{
    NetworkAdapterRegistryLockStats_t before;
    NetworkAdapterRegistryLockStats_t after;
    pthread_t                         caller;
    uint32_t                          calls;

    NetworkAdapterRegistryGetLockStats(&before);
    NetworkAdapterRegistryGetLockStats(&after);
    CHECK(after.Taken == before.Taken + 1 && after.Contended == before.Contended);

    // The time only counts from the moment the caller finds the lock taken. A busy
    // host can start the thread late, so the test waits for that moment.
    usched_mtx_lock(&g_lock);
    calls = atomic_load_explicit(&g_lockCalls, memory_order_relaxed);
    CHECK(pthread_create(&caller, NULL, LockedCaller, NULL) == 0);
    WAIT_UNTIL(atomic_load_explicit(&g_lockCalls, memory_order_relaxed) != calls);
    nanosleep(&(struct timespec) { .tv_nsec = 30000000 }, NULL);
    usched_mtx_unlock(&g_lock);
    CHECK(pthread_join(caller, NULL) == 0);

    NetworkAdapterRegistryGetLockStats(&after);
    CHECK(after.Contended == before.Contended + 1);
    CHECK(after.WaitMaxNanoseconds >= 20000000);
    CHECK(after.WaitTotalNanoseconds >= before.WaitTotalNanoseconds + 20000000);
}

// The registry worker takes one section for each port that has work, and none
// for a free slot. A section is never longer than the whole sweep. A caller
// therefore waits for one port.
static void
TestWorkerLocksOnePortAtATime(void)
{
    NetworkAdapterRegistryLockStats_t before;
    NetworkAdapterRegistryLockStats_t after;
    uint64_t                          start;
    uint64_t                          elapsed;

    NetworkAdapterRegistryGetLockStats(&before);
    g_polls = 0;
    start = NetworkAdapterRegistryMonotonicNanoseconds();
    CHECK(!__ServicePorts(start));
    elapsed = NetworkAdapterRegistryMonotonicNanoseconds() - start;
    NetworkAdapterRegistryGetLockStats(&after);

    CHECK(g_polls == 1);
    CHECK(after.WorkerSections == before.WorkerSections + 1);
    CHECK(after.WorkerHoldMaxNanoseconds <= elapsed);
    CHECK(after.WorkerHoldTotalNanoseconds - before.WorkerHoldTotalNanoseconds <= elapsed);
}

// The runtime holds nothing: no event set, no wake event, no stack and no
// hooks, and it can be started.
static void
CheckRuntimeHoldsNothing(void)
{
    CHECK(!g_mockSetOpen && !g_mockWakeOpen);
    CHECK(g_runtime.EventSet == -1 && g_runtime.Wake == -1 && g_runtime.Core == NULL);
    CHECK(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPED);
    CHECK(g_hooks.State == NULL && g_hooks.ReceivePacket == NULL);
}

// The limits that the runtime gives the bridge. A sender that sends alone has 6
// of the 8 data places of an interface. The records serve the data frames of
// every interface next to the control reserve, and the adapter is asked for a
// slot for every frame an interface may have.
static void
TestBridgeLimits(void)
{
    static NetworkRuntime_t runtime;
    NetCoreConfig_t         config;

    NetworkRuntimeFillConfig(&runtime, &config);
    CHECK(config.Bridge.TxPerInterface == 8 && config.Bridge.TxControlReserve == 8);
    CHECK(config.Bridge.TxPerInterface - (NET_FRAME_SENDER_COUNT - 1) == 6);
    CHECK(config.Bridge.TxRecords == 256 && config.MaxInterfaces == 16);
    CHECK(config.Bridge.TxPerInterface + config.Bridge.TxControlReserve <= NET_ADAPTER_TX_SLOTS_DEFAULT);
}

// A start that fails at any of its steps reports the error of that step and
// leaves nothing behind. The last case fails after the stack and its modules
// exist, so they are freed again.
static void
TestFailedStartLeavesNothingBehind(void)
{
    g_failEventSet = true;
    CHECK(NetworkRuntimeStart() == OS_EUNKNOWN);
    g_failEventSet = false;
    CheckRuntimeHoldsNothing();

    g_failWakeEvent = true;
    CHECK(NetworkRuntimeStart() == OS_EUNKNOWN);
    g_failWakeEvent = false;
    CheckRuntimeHoldsNothing();

    g_failSetAdd = true;
    CHECK(NetworkRuntimeStart() == OS_EUNKNOWN);
    g_failSetAdd = false;
    CheckRuntimeHoldsNothing();

    g_failJob = true;
    CHECK(NetworkRuntimeStart() == OS_EOOM);
    g_failJob = false;
    CheckRuntimeHoldsNothing();
}

static void
TestStartInstallsHooksAndReplaysState(void)
{
    // The adapter is running before the runtime starts. Installing the hooks
    // tells the stack about it, so its interface appears without a new event.
    OK(NetworkRuntimeStart());
    CHECK(g_hooks.State != NULL && g_hooks.ReceivePacket != NULL && g_hooks.Transmitted != NULL && g_hooks.Link != NULL);
    CHECK(NetworkRuntimeStart() == OS_EEXISTS);
    WaitForInterface();
}

static void
TestReceiveIsReturnedToTheAdapter(void)
{
    NetBridgeStats_t before = BridgeStats();

    // The buffer travels adapter core, registry hook, bridge, worker, packet
    // layer and back through the registry to the adapter, which posts it again.
    ReceiveFrame();
    PUMP_UNTIL(BridgeStats().RxAccepted == before.RxAccepted + 1 &&
               BridgeStats().RxReturned == before.RxReturned + 1 && g_model.RxCount == 8);
    CHECK(BridgeStats().RxRefusedNoPort == before.RxRefusedNoPort);
}

static void
TestTransmitReachesTheDriver(void)
{
    NetBridgeStats_t before = BridgeStats();

    // The acceptance consumer sends one frame. The driver checks the bytes in
    // the shared slot, and the result comes back through the hook to the worker.
    SubmitFrame();
    PUMP_UNTIL(BridgeStats().TxResults == before.TxResults + 1);
    CHECK(g_model.Published >= 1);
    CHECK(BridgeStats().TxAccepted == before.TxAccepted + 1);
}

// A receive hook that is inside the bridge when the stop starts must not
// let the worker leave. The stop reports idle only after the buffer has gone
// back to the adapter.
static atomic_bool g_offerPaused;
static atomic_bool g_offerRelease;
static atomic_bool g_stopDone;
static oserr_t     g_stopStatus;

static void
PauseOffer(void)
{
    atomic_store(&g_offerPaused, true);
    while (!atomic_load(&g_offerRelease)) {
        sched_yield();
    }
}

static void*
DeliverPaused(void* unused)
{
    // The step that delivers the completion runs the hook, which pauses.
    ReceiveFrame();
    Pump();
    Pump();
    return NULL;
}

static void*
StopRuntime(void* unused)
{
    g_stopStatus = NetworkRuntimeStop();
    atomic_store(&g_stopDone, true);
    return NULL;
}

static void
TestStopWaitsForHookInsideBridge(void)
{
    pthread_t deliver;
    pthread_t stop;

    NetBridgeTestOfferPause = PauseOffer;
    CHECK(pthread_create(&deliver, NULL, DeliverPaused, NULL) == 0);
    WAIT_UNTIL(atomic_load(&g_offerPaused));

    CHECK(pthread_create(&stop, NULL, StopRuntime, NULL) == 0);
    WAIT_UNTIL(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPING);
    // Give the worker time to run its shutdown. It must not finish while the
    // hook is inside, and the stop must not have returned.
    for (int i = 0; i < 100; i++) {
        Nap();
    }
    CHECK(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPING && !atomic_load(&g_stopDone));

    atomic_store(&g_offerRelease, true);
    CHECK(pthread_join(deliver, NULL) == 0);
    NetBridgeTestOfferPause = NULL;
    CHECK(pthread_join(stop, NULL) == 0);
    CHECK(g_stopStatus == OS_EOK);

    // The hooks are gone, and the buffer that was inside was given back.
    CHECK(g_hooks.State == NULL && g_hooks.ReceivePacket == NULL && g_hooks.Transmitted == NULL && g_hooks.Link == NULL);
    PUMP_UNTIL(g_model.RxCount == 8 && !g_model.Events);
    CHECK(NetworkRuntimeStop() == OS_ENOENT);
}

static void
TestFramesAfterStopAreDroppedByTheAdapter(void)
{
    // Nobody listens now. The adapter drops the frame, keeps running and posts
    // the buffer again. It does not call a hook that is gone.
    ReceiveFrame();
    PUMP_UNTIL(g_model.RxCount == 8 && !g_model.Events);
    CHECK(LockedSnapshot().State == NET_ADAPTER_RUNNING);
}

static void
TestStopWaitsForTransmitInFlight(void)
{
    uint64_t completions;
    oserr_t  status = OS_EBUSY;
    uint32_t tries;

    // A second start works, and learns the adapter again.
    OK(NetworkRuntimeStart());
    WaitForInterface();
    completions = g_model.Highest;

    // The driver takes the frame and has not reported it yet. The stop cannot
    // free the record, so it reports that it is still waiting, with the worker,
    // hooks and stack in place.
    SubmitFrame();
    while (g_model.Highest == completions) {
        NetAdapterRequest_t request;
        usched_mtx_lock(&g_lock);
        if (Next(&g_model, &request)) {
            Handle(&g_model, &request);
        }
        usched_mtx_unlock(&g_lock);
        Nap();
    }
    CHECK(g_model.Events > 0);
    CHECK(NetworkRuntimeStop() == OS_EBUSY);
    CHECK(g_runtime.Core != NULL && g_hooks.State != NULL && atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPING);

    // The late result finds its consumer, and then the stop completes.
    for (tries = 0; tries < 10 && status != OS_EOK; tries++) {
        PUMP_UNTIL(!g_model.Events);
        status = NetworkRuntimeStop();
        CHECK(status == OS_EOK || status == OS_EBUSY);
    }
    CHECK(status == OS_EOK && g_hooks.State == NULL);
    PUMP_UNTIL(!g_model.Events && g_model.RxCount == 8);
}

static oserr_t
FindPhysicalInterface(NetCore_t* core, void* context)
{
    NetInterfaceRef_t ref;
    return NetInterfaceTableFind(NetCoreGetInterfaces(core), DEVICE, PORT, &ref);
}

// A stack that cannot be freed after the worker has left must not leave the
// runtime half stopped. The hooks are gone, the stack is kept, the runtime
// still counts as started, and the next stop only frees the stack.
static void
TestStopKeepsTheCoreItCannotFree(void)
{
    OK(NetworkRuntimeStart());
    WaitForInterface();
    g_refuseDestroy = true;
    CHECK(NetworkRuntimeStop() == OS_EBUSY);
    CHECK(!g_refuseDestroy && g_runtime.Core != NULL && g_hooks.State == NULL);
    CHECK(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_UNHOOKED);
    CHECK(NetworkRuntimeStart() == OS_EEXISTS);
    OK(NetworkRuntimeStop());
    CHECK(g_runtime.Core == NULL && NetworkRuntimeStop() == OS_ENOENT);
}

// Exercise registry removal through the installed runtime hook. Looking up the
// interface runs on the worker, so the test also checks the command boundary.
static void
TestRegistryRemovalReachesCore(void)
{
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = FindPhysicalInterface };
    uint32_t attempts = 0;
    oserr_t status;

    OK(NetworkRuntimeStart());
    WaitForInterface();
    CHECK(g_hooks.Removed != NULL);
    NetworkAdapterRegistryRemove(DEVICE);
    do {
        status = RunCommand(&command);
        CHECK(status == OS_EOK || status == OS_ENOENT);
        if (status == OS_ENOENT) {
            break;
        }
        Pump();
        Nap();
        CHECK(++attempts < 2000);
    } while (true);
    PUMP_UNTIL(LockedSnapshot().State == NET_ADAPTER_CLOSED);
    OK(NetworkRuntimeStop());
}

/**
 * The interface query (runtime/interfaces.c). The runtime runs, and one
 * interface exists.
 */

static atomic_bool g_workerHeld;
static atomic_bool g_workerRelease;

// Keeps the stack worker inside a command until the test lets it go.
static oserr_t
HoldWorker(NetCore_t* core, void* context)
{
    atomic_store(&g_workerHeld, true);
    while (!atomic_load(&g_workerRelease)) {
        Nap();
    }
    return OS_EOK;
}

static void
StartHoldingWorker(void)
{
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = HoldWorker };

    atomic_store(&g_workerHeld, false);
    atomic_store(&g_workerRelease, false);
    OK(NetCoreSubmit(g_runtime.Core, &command));
    WAIT_UNTIL(atomic_load(&g_workerHeld));
}

static oserr_t
DoNothing(NetCore_t* core, void* context)
{
    return OS_EOK;
}

// Every command submitted before this call has run when it returns.
static void
FlushCommands(void)
{
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = DoNothing };

    OK(RunCommand(&command));
}

static uint64_t
HostMilliseconds(void)
{
    struct timespec now;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

static void
TestQueryNeedsRunningRuntime(void)
{
    NetworkInterfaceInfo_t info;

    CHECK(NetworkRuntimeNextInterface(0, NULL) == OS_EINVALPARAMS);
    CHECK(NetworkRuntimeNextInterface(0, &info) == OS_ENOTSUPPORTED);
}

// The walk finds the interface, with its values, and then ends. The answer is
// what wakes the caller, so it takes far less than the time limit.
static void
TestQueryWalksInterfaces(void)
{
    NetworkInterfaceInfo_t info;
    NetworkInterfaceInfo_t untouched;
    uint64_t               start = HostMilliseconds();
    uint32_t               zone;

    memset(&info, 0, sizeof(info));
    OK(NetworkRuntimeNextInterface(0, &info));
    CHECK(HostMilliseconds() - start < QUERY_TIMEOUT_MILLISECONDS / 2);
    CHECK(info.Interface.Config.Device == DEVICE && info.Interface.Config.Port == PORT);
    CHECK(info.Interface.AdminUp && info.Interface.Binding.InstanceId == g_entry->InstanceId);
    CHECK(info.Config.Mode == NET_IFCONFIG_MODE_DHCP && info.Time != 0);

    zone = info.Interface.ZoneId;
    memset(&info, 0xA5, sizeof(info));
    memset(&untouched, 0xA5, sizeof(untouched));
    CHECK(zone != 0 && NetworkRuntimeNextInterface(zone, &info) == OS_ENOENT);
    CHECK(NetworkRuntimeNextInterface(UINT32_MAX, &info) == OS_ENOENT);
    CHECK(memcmp(&info, &untouched, sizeof(info)) == 0);
    CHECK(atomic_load(&g_queryWarnings) == 0);
}

#define QUERY_THREADS 4
#define QUERY_ROUNDS  200

static void*
QueryRepeatedly(void* unused)
{
    NetworkInterfaceInfo_t info;
    uint32_t               i;

    for (i = 0; i < QUERY_ROUNDS; i++) {
        OK(NetworkRuntimeNextInterface(0, &info));
        CHECK(info.Interface.Config.Device == DEVICE);
        CHECK(NetworkRuntimeNextInterface(info.Interface.ZoneId, &info) == OS_ENOENT);
    }
    return NULL;
}

// Several jobs ask at the same time and share the lock and the condition. Each
// gets its own answer.
static void
TestQueriesRunAtTheSameTime(void)
{
    pthread_t threads[QUERY_THREADS];
    uint32_t  i;

    for (i = 0; i < QUERY_THREADS; i++) {
        CHECK(pthread_create(&threads[i], NULL, QueryRepeatedly, NULL) == 0);
    }
    for (i = 0; i < QUERY_THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    CHECK(atomic_load(&g_queryWarnings) == 0);
}

// A full command queue refuses the query at once. The leak check of
// AddressSanitizer sees a request that is not freed.
static void
TestQueryWithFullQueue(void)
{
    NetCommand_t           command = { .Type = NET_COMMAND_CALL, .Function = DoNothing };
    NetworkInterfaceInfo_t info;
    oserr_t                status;

    StartHoldingWorker();
    do {
        status = NetCoreSubmit(g_runtime.Core, &command);
    } while (status == OS_EOK);
    CHECK(status == OS_EBUSY);
    CHECK(NetworkRuntimeNextInterface(0, &info) == OS_EBUSY);
    atomic_store(&g_workerRelease, true);

    // The queue has room again once the worker has run.
    do {
        Nap();
        status = NetworkRuntimeNextInterface(0, &info);
    } while (status == OS_EBUSY);
    OK(status);
    FlushCommands();
    atomic_store(&g_queryWarnings, 0);
}

// A worker that does not answer in time makes the caller give up with one
// warning. The worker finds the request later and frees it, which the
// sanitizers check: a request freed twice or used after its free, and one that
// nobody frees.
static void
TestQueryGivesUp(void)
{
    NetworkInterfaceInfo_t info;
    uint64_t               start;

    StartHoldingWorker();
    start = HostMilliseconds();
    CHECK(NetworkRuntimeNextInterface(0, &info) == OS_ETIMEOUT);
    CHECK(HostMilliseconds() - start >= QUERY_TIMEOUT_MILLISECONDS - 50);
    CHECK(atomic_exchange(&g_queryWarnings, 0) == 1);
    atomic_store(&g_workerRelease, true);
    FlushCommands();

    OK(NetworkRuntimeNextInterface(0, &info));
    CHECK(info.Interface.Config.Device == DEVICE);
}

static void
AnswerDuringTimeout(void)
{
    atomic_store(&g_workerRelease, true);
    FlushCommands();
}

// The answer arrives right when the wait runs out. It still counts.
static void
TestQueryAnsweredAtTheDeadline(void)
{
    NetworkInterfaceInfo_t info;

    StartHoldingWorker();
    g_replaceQueryWait = AnswerDuringTimeout;
    OK(NetworkRuntimeNextInterface(0, &info));
    CHECK(g_replaceQueryWait == NULL && info.Interface.Config.Device == DEVICE);
    CHECK(atomic_load(&g_queryWarnings) == 0);
}

// Runs the query tests in a run of the stack of their own.
static void
TestInterfaceQueries(void)
{
    OK(NetworkRuntimeStart());
    WaitForInterface();

    TestQueryWalksInterfaces();
    TestQueriesRunAtTheSameTime();
    TestQueryWithFullQueue();
    TestQueryGivesUp();
    TestQueryAnsweredAtTheDeadline();
    OK(NetworkRuntimeStop());
}

int
main(void)
{
    pthread_condattr_t attributes;

    CHECK(pthread_condattr_init(&attributes) == 0);
    CHECK(pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC) == 0);
    CHECK(pthread_cond_init(&g_hostQueryDone, &attributes) == 0);
    CHECK(pthread_condattr_destroy(&attributes) == 0);

    usched_mtx_init(&g_lock, USCHED_MUTEX_PLAIN);
    g_initialized = true;
    BringAdapterUp();

    TestLockWaitIsMeasured();
    TestWorkerLocksOnePortAtATime();
    TestBridgeLimits();
    TestFailedStartLeavesNothingBehind();
    TestQueryNeedsRunningRuntime();
    TestStartInstallsHooksAndReplaysState();
    TestReceiveIsReturnedToTheAdapter();
    TestTransmitReachesTheDriver();
    TestStopWaitsForHookInsideBridge();
    TestQueryNeedsRunningRuntime();
    TestFramesAfterStopAreDroppedByTheAdapter();
    TestStopWaitsForTransmitInFlight();
    TestStopKeepsTheCoreItCannotFree();
    TestInterfaceQueries();
    TestRegistryRemovalReachesCore();

    usched_mtx_lock(&g_lock);
    NetAdapterClose(g_model.Adapter);
    usched_mtx_unlock(&g_lock);
    PUMP_UNTIL(LockedSnapshot().State == NET_ADAPTER_CLOSED);
    CheckRuntimeHoldsNothing();
    printf("stack_adapter_test: ok\n");
    return 0;
}
