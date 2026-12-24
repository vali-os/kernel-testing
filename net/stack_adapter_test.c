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
 * The controller steps run while the registry lock is held, the way the worker
 * services a port, so hooks run under that lock as in production. Most tests step
 * the controller themselves (Pump). The tests of the worker loop leave the steps to
 * the worker, which then learns of driver messages only through its event set.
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
#include "runtime/adapters.c"

// A test can set the next deadline of the stack. Zero means the real one.
static atomic_ullong g_stackDeadline;

static uint64_t
TestCoreNextDeadline(
    NetCore_t* core)
{
    uint64_t deadline = atomic_load(&g_stackDeadline);

    return deadline != 0 ? deadline : NetCoreGetNextDeadline(core);
}

#define NetCoreGetNextDeadline TestCoreNextDeadline
#include "runtime/worker.c"
#undef NetCoreGetNextDeadline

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

// A device whose driver never answers.
#define SILENT_DEVICE 11
#define SILENT_DRIVER 3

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

// The transport is a stand-in. It hands the messages and requests to the controller
// model below. Defined with the driver side.
static bool ModelHasMessage(const struct AdapterEntry* entry);
static void ReadModelMessage(struct AdapterEntry* entry, uint64_t now);
static bool SendToModel(struct AdapterEntry* entry, uint64_t now);

// When the last wait of the worker ended. Only the worker uses it.
static uint64_t g_lastWaitEnd;

// The visits of a port are counted. A test also says how many more times a port
// uses up its request budget, and learns how often the worker slept before the
// first and the last of those visits.
static uint32_t    g_visits;
static uint32_t    g_budgetsUsed;
static uint32_t    g_sleepsAtUsedBudget[2];
static atomic_uint g_waits;
static atomic_uint g_sleeps;

static bool IsReady(int descriptor);
static void ClearClient(int descriptor);

// A test can stand in for the driver messages. The function reads one, and there is
// always another one until the function is taken away.
static void (*g_endlessMessage)(void);

bool NetAdapterTransportHasMessage(const struct AdapterEntry* entry)
{
    if (g_endlessMessage != NULL) {
        return true;
    }
    return IsReady(entry->Endpoint) || ModelHasMessage(entry);
}

void NetAdapterTransportReadMessage(struct AdapterEntry* entry, uint64_t now)
{
    entry->Now = now;
    if (g_endlessMessage != NULL) {
        g_endlessMessage();
        return;
    }
    // The message is read with a time from after the last sleep.
    CHECK(now >= g_lastWaitEnd / NSEC_PER_MSEC);
    ClearClient(entry->Endpoint);
    ReadModelMessage(entry, now);
}

bool NetAdapterTransportSendRequests(struct AdapterEntry* entry, uint64_t now)
{
    g_visits++;
    entry->Now = now;
    CHECK(now >= g_lastWaitEnd / NSEC_PER_MSEC);
    if (g_budgetsUsed != 0) {
        g_sleepsAtUsedBudget[g_budgetsUsed == 1 ? 1 : 0] = atomic_load(&g_sleeps);
        g_budgetsUsed--;
        return true;
    }
    return SendToModel(entry, now);
}

// The event set of the worker. It holds the wake event and the client of each
// port. The wake event is signaled by a write and reset by a read. A client is
// ready from SignalClient until a message of its port is read.
#define MOCK_SET     1000
#define MOCK_WAKE    1001
#define MOCK_CLIENT  1100
#define MOCK_MEMBERS (NET_ADAPTER_LIMIT + 1)
static pthread_mutex_t g_mockLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_mockCondition;
static struct {
    int      Descriptor;
    unsigned Events;
    bool     Ready;
} g_members[MOCK_MEMBERS];
static int g_nextClient = MOCK_CLIENT;

// How a wait ends. A test of the worker loop turns the passing of time off, so
// only an event ends a wait. RECORD is for calls from the test itself: the wait
// does not sleep.
enum WaitMode { WAIT_REAL_TIME, WAIT_FOR_EVENTS, WAIT_RECORD };
static enum WaitMode g_waitMode;
static bool          g_waitHasEnd;
static uint64_t      g_waitEnd;
// The ends of the waits since the last reset that a test looks for.
static uint64_t g_wantedEnd;
static bool     g_sawWantedEnd;

// Finds a member of the set. The caller holds g_mockLock. Zero finds a free place.
static int
FindMember(int descriptor)
{
    for (int i = 0; i < MOCK_MEMBERS; i++) {
        if (g_members[i].Descriptor == descriptor) {
            return i;
        }
    }
    return -1;
}

static void
SetReady(int descriptor, bool ready)
{
    int member;

    pthread_mutex_lock(&g_mockLock);
    member = FindMember(descriptor);
    if (member >= 0) {
        g_members[member].Ready = ready;
        pthread_cond_broadcast(&g_mockCondition);
    }
    pthread_mutex_unlock(&g_mockLock);
}

static void SignalClient(int descriptor) { SetReady(descriptor, true); }
static void ClearClient(int descriptor) { SetReady(descriptor, false); }

static bool
IsReady(int descriptor)
{
    bool ready;
    int  member;

    pthread_mutex_lock(&g_mockLock);
    member = FindMember(descriptor);
    ready = member >= 0 && g_members[member].Ready;
    pthread_mutex_unlock(&g_mockLock);
    return ready;
}

static int
CountMembers(void)
{
    int count = 0;

    pthread_mutex_lock(&g_mockLock);
    for (int i = 0; i < MOCK_MEMBERS; i++) {
        count += g_members[i].Descriptor != 0 ? 1 : 0;
    }
    pthread_mutex_unlock(&g_mockLock);
    return count;
}

static void
SetWaitMode(enum WaitMode mode)
{
    pthread_mutex_lock(&g_mockLock);
    g_waitMode = mode;
    pthread_cond_broadcast(&g_mockCondition);
    pthread_mutex_unlock(&g_mockLock);
}

int NetAdapterClientCreate(int set, struct AdapterEntry* entry, gracht_client_t** out)
{
    int                descriptor = g_nextClient++;
    struct ioset_event event = { .events = IOSETIN | IOSETLVT, .data.iod = descriptor };

    CHECK(set == MOCK_SET);
    if (ioset_ctrl(set, IOSET_ADD, descriptor, &event) != 0) {
        return -1;
    }
    *out = (gracht_client_t*)(uintptr_t)descriptor;
    return 0;
}

void NetAdapterClientDestroy(int set, gracht_client_t* client)
{
    CHECK(set == MOCK_SET);
    CHECK(ioset_ctrl(set, IOSET_DEL, (int)(uintptr_t)client, NULL) == 0);
}

gracht_conn_t gracht_client_iod(gracht_client_t* client) { return (gracht_conn_t)(uintptr_t)client; }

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
    int member;

    CHECK(set == MOCK_SET && g_mockSetOpen);
    pthread_mutex_lock(&g_mockLock);
    if (operation == IOSET_ADD) {
        if (g_failSetAdd) {
            pthread_mutex_unlock(&g_mockLock);
            return -1;
        }
        CHECK(FindMember(descriptor) < 0 && event->data.iod == descriptor);
        member = FindMember(0);
        CHECK(member >= 0);
        g_members[member].Descriptor = descriptor;
        g_members[member].Events = event->events;
    } else {
        CHECK(operation == IOSET_DEL);
        member = FindMember(descriptor);
        CHECK(member >= 0);
        memset(&g_members[member], 0, sizeof(g_members[member]));
    }
    pthread_mutex_unlock(&g_mockLock);
    return 0;
}

int close(int descriptor)
{
    if (descriptor == MOCK_SET) {
        CHECK(g_mockSetOpen);
        g_mockSetOpen = false;
        memset(g_members, 0, sizeof(g_members));
    } else if (descriptor == MOCK_WAKE) {
        CHECK(g_mockWakeOpen);
        g_mockWakeOpen = false;
    }
    return 0;
}

int write(int descriptor, const void* data, unsigned int length)
{
    CHECK(descriptor == MOCK_WAKE);
    SetReady(descriptor, true);
    return (int)length;
}

int read(int descriptor, void* data, unsigned int length)
{
    // A read of an event that is not set would block.
    CHECK(descriptor == MOCK_WAKE && IsReady(descriptor));
    SetReady(descriptor, false);
    return (int)length;
}

// Reports the ready members, the clients first, as many as there is room for.
static int
CollectEvents(struct ioset_event* events, int count)
{
    int found = 0;

    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < MOCK_MEMBERS && found < count; i++) {
            bool isClient = (g_members[i].Events & IOSETIN) != 0;

            if (g_members[i].Descriptor != 0 && g_members[i].Ready && isClient == (pass == 0)) {
                events[found].events = g_members[i].Events;
                events[found].data.iod = g_members[i].Descriptor;
                found++;
            }
        }
    }
    return found;
}

int ioset_wait(int set, struct ioset_event* events, int count, struct timespec* until)
{
    uint64_t end = until != NULL ? (uint64_t)until->tv_sec * NSEC_PER_SEC + (uint64_t)until->tv_nsec : 0;
    int      result;

    CHECK(set == MOCK_SET);
    atomic_fetch_add(&g_waits, 1);
    // One nanosecond is long over, so such a wait does not sleep.
    atomic_fetch_add(&g_sleeps, end != 1 ? 1 : 0);
    pthread_mutex_lock(&g_mockLock);
    g_waitHasEnd = until != NULL;
    g_waitEnd = end;
    if (end != 0 && end == g_wantedEnd) {
        g_sawWantedEnd = true;
    }
    for (;;) {
        struct timespec now;

        result = CollectEvents(events, count);
        CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
        if (result != 0 || g_waitMode == WAIT_RECORD ||
            (until != NULL && (g_waitMode == WAIT_REAL_TIME || end == 1) &&
             end <= (uint64_t)now.tv_sec * NSEC_PER_SEC + (uint64_t)now.tv_nsec)) {
            break;
        }
        if (until == NULL || g_waitMode == WAIT_FOR_EVENTS) {
            pthread_cond_wait(&g_mockCondition, &g_mockLock);
        } else {
            pthread_cond_timedwait(&g_mockCondition, &g_mockLock, until);
        }
    }
    if (g_waitMode != WAIT_RECORD) {
        g_lastWaitEnd = NetworkAdapterRegistryMonotonicNanoseconds();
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

// Tells if the worker steps the controller model. If not, the test does (Pump).
// Changed and read with the registry lock held, like the model.
static bool g_workerServesModel;

// The clock of the model is the monotonic clock in milliseconds, which is also the
// clock of the worker.
static void
AdvanceModel(uint64_t now)
{
    if (g_model.Now < now) {
        g_model.Now = now;
    }
}

static void
Pump(void)
{
    // The worker holds the lock while it hands requests to the driver and
    // delivers its events and replies.
    usched_mtx_lock(&g_lock);
    CHECK(!g_workerServesModel);
    AdvanceModel(NetworkAdapterRegistryMonotonicNanoseconds() / NSEC_PER_MSEC);
    Step(&g_model);
    usched_mtx_unlock(&g_lock);
}

// Tells if the model has an event for the worker. The worker asks without the
// registry lock, and the driver side of a real client is safe for that. The model is
// not, so the lock is taken here.
static bool
ModelHasMessage(const struct AdapterEntry* entry)
{
    bool hasMessage;

    if (entry->Device != DEVICE) {
        return false;
    }
    pthread_mutex_lock(&g_hostLock);
    hasMessage = g_workerServesModel && g_model.Events != 0;
    pthread_mutex_unlock(&g_hostLock);
    return hasMessage;
}

static void
ReadModelMessage(struct AdapterEntry* entry, uint64_t now)
{
    if (entry->Device == DEVICE && g_workerServesModel && g_model.Events != 0) {
        AdvanceModel(now);
        Deliver(&g_model, 0);
    }
}

// The transmit batches that the worker sent, and the frames of the last one.
static uint32_t g_txBatches;
static uint32_t g_txBatchFrames;

// Sends the requests of one visit. The model answers a control request at once, and
// everything else with an event. A driver that is not the model gets its requests
// and answers none.
static bool
SendToModel(struct AdapterEntry* entry, uint64_t now)
{
    const NetAdapterRequest_t* silentRequest;
    NetAdapterRequest_t        request;

    if (entry->Device == SILENT_DEVICE) {
        (void)NetAdapterNextRequest(entry->Adapter, now, &silentRequest);
        return false;
    }
    if (!g_workerServesModel) {
        return false;
    }
    AdvanceModel(now);
    for (int i = 0; i < NET_ADAPTER_REQUEST_BUDGET; i++) {
        if (!Next(&g_model, &request)) {
            return false;
        }
        if (request.Operation == SERVICE_CTT_NETADAPTER_SUBMIT_TX_BATCH_ID) {
            g_txBatches++;
            g_txBatchFrames = request.Count;
        }
        Handle(&g_model, &request);
    }
    return true;
}

static void
SetWorkerServesModel(bool serve)
{
    usched_mtx_lock(&g_lock);
    g_workerServesModel = serve;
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

static uint64_t
HostMilliseconds(void)
{
    struct timespec now;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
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
    CHECK(g_entry->Adapter != NULL && g_entry->InstanceId != 0 && CountMembers() == 2);

    // The controller model has eight slots per direction.
    g_entry->Adapter->Config.TxSlots = 8;
    g_entry->Adapter->Config.RxSlots = 8;
    // The tests of a stop and of the interface query leave the model alone for up
    // to a second. No request may run out of attempts in that time.
    g_entry->Adapter->Config.RetryMilliseconds = 500;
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

// The registry worker takes one section for each port that changed, and none for a
// free slot. A section is never longer than the whole end of the pass. A caller
// therefore waits for one port.
static void
TestWorkerLocksOnePortAtATime(void)
{
    NetworkAdapterRegistryLockStats_t before;
    NetworkAdapterRegistryLockStats_t after;
    uint64_t                          start;
    uint64_t                          elapsed;

    NetworkAdapterRegistryGetLockStats(&before);
    g_visits = 0;
    start = NetworkAdapterRegistryMonotonicNanoseconds();
    NetworkAdapterRegistryMarkPortLocked(g_entry);
    NetworkAdapterRegistryEndPass(start);
    elapsed = NetworkAdapterRegistryMonotonicNanoseconds() - start;
    NetworkAdapterRegistryGetLockStats(&after);

    CHECK(g_visits == 1);
    CHECK(after.WorkerSections == before.WorkerSections + 1);
    CHECK(after.WorkerHoldMaxNanoseconds <= elapsed);
    CHECK(after.WorkerHoldTotalNanoseconds - before.WorkerHoldTotalNanoseconds <= elapsed);
}

// The runtime holds no stack and no hooks, and it can be started. The events
// exist once the registry is initialized, and then they stay.
static void
CheckRuntimeIsStopped(void)
{
    bool hasEvents = NetworkAdapterRegistryIsInitialized();

    CHECK(g_mockSetOpen == hasEvents && g_mockWakeOpen == hasEvents);
    CHECK(g_runtime.EventSet == (hasEvents ? MOCK_SET : -1) && g_runtime.Wake == (hasEvents ? MOCK_WAKE : -1));
    CHECK(g_runtime.Core == NULL);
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

// A start that fails at any of its steps reports the error of that step. A start
// that fails before the registry has the events leaves nothing behind. The last
// case fails after that, and after the stack and its modules exist. The stack is
// freed again, and the events stay for the registry and the next start.
static void
TestFailedStartLeavesNothingBehind(void)
{
    g_failEventSet = true;
    CHECK(NetworkRuntimeStart() == OS_EUNKNOWN);
    g_failEventSet = false;
    CheckRuntimeIsStopped();

    g_failWakeEvent = true;
    CHECK(NetworkRuntimeStart() == OS_EUNKNOWN);
    g_failWakeEvent = false;
    CheckRuntimeIsStopped();

    g_failSetAdd = true;
    CHECK(NetworkRuntimeStart() == OS_EUNKNOWN);
    g_failSetAdd = false;
    CheckRuntimeIsStopped();

    g_failJob = true;
    CHECK(!NetworkAdapterRegistryIsInitialized());
    CHECK(NetworkRuntimeStart() == OS_EOOM);
    g_failJob = false;
    CHECK(NetworkAdapterRegistryIsInitialized() && CountMembers() == 1);
    CheckRuntimeIsStopped();
}

/**
 * The work source for the driver messages (runtime/adapters.c), in a stack with the
 * limits of the runtime. The test runs the passes, and no worker exists. The driver
 * messages are made up. They report frames of FLOOD_DEVICE, whose buffers go back to
 * a counter.
 */

#define FLOOD_DEVICE 12

static NetworkRuntime_t g_floodRuntime;
static uint64_t         g_floodClock;
static uint64_t         g_messagesRead;
static uint64_t         g_framesAccepted;
static uint64_t         g_framesReturned;
static uint32_t         g_mostWaiting;

static uint64_t
FloodClock(void* context)
{
    return g_floodClock;
}

static oserr_t
FloodRelease(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterRxPacket_t* packet)
{
    CHECK(device == FLOOD_DEVICE);
    g_framesReturned++;
    return OS_EOK;
}

static void
OfferFrames(uint32_t count)
{
    static const uint8_t frame[64];
    NetBridge_t*         bridge = NetCoreGetBridge(g_floodRuntime.Core);
    uint32_t             waiting;

    for (uint32_t i = 0; i < count; i++) {
        NetAdapterRxPacket_t packet = { .Data = frame, .Length = sizeof(frame) };

        if (NetBridgeOfferRx(bridge, FLOOD_DEVICE, 0, 1, &packet)) {
            g_framesAccepted++;
        }
    }
    waiting = NetRingGetCount(&bridge->RxReady);
    if (waiting > g_mostWaiting) {
        g_mostWaiting = waiting;
    }
}

// The largest message that a driver can send.
static void
FullMessage(void)
{
    g_messagesRead++;
    OfferFrames(NET_ADAPTER_BATCH_MAX);
}

static oserr_t
CountCommand(NetCore_t* core, void* context)
{
    (*(uint32_t*)context)++;
    return OS_EOK;
}

static NetSchedulerSource_t
CreateFloodStack(void)
{
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 9 } };
    NetCoreConfig_t    config;

    NetworkRuntimeFillConfig(&g_floodRuntime, &config);
    config.Bridge.Backend.RxRelease = FloodRelease;
    config.Now = FloodClock;
    config.Wake = NULL;
    g_floodClock = 1000;
    OK(NetCoreCreate(&config, &g_floodRuntime.Core));
    NetBridgeOnState(NetCoreGetBridge(g_floodRuntime.Core), FLOOD_DEVICE, 0, 1, &status);
    while (NetCoreRunPass(g_floodRuntime.Core)) {
    }
    return config.Adapters;
}

static void
DestroyFloodStack(void)
{
    g_endlessMessage = NULL;
    OK(NetCoreShutdown(g_floodRuntime.Core));
    CHECK(g_framesReturned == g_framesAccepted);
    OK(NetCoreDestroy(g_floodRuntime.Core));
    g_floodRuntime.Core = NULL;
}

// No driver message is read while a frame of a full one might find no record: from 89
// waiting frames on. One frame less opens the gate again.
static void
TestReceiveGate(void)
{
    NetSchedulerSource_t source = CreateFloodStack();
    NetBridge_t*         bridge = NetCoreGetBridge(g_floodRuntime.Core);
    NetBridgeRx_t        rx;

    // Without a message the gate does not matter.
    CHECK(!source.HasWork(source.Context, 0));

    // A full message fills the list to the place that is kept for the frame the stack
    // took last.
    g_framesAccepted = g_framesReturned = 0;
    g_endlessMessage = FullMessage;
    OfferFrames(88);
    CHECK(source.HasWork(source.Context, 0));
    source.RunOne(source.Context, 0);
    CHECK(g_framesAccepted == 127 && NetRingGetCount(&bridge->RxReady) == 127);
    CHECK(!source.HasWork(source.Context, 0));

    for (uint32_t i = 0; i < 38; i++) {
        OK(NetBridgeRxNext(bridge, &rx));
        NetBridgeRxDrop(bridge, &rx);
    }
    CHECK(NetRingGetCount(&bridge->RxReady) == 89 && !source.HasWork(source.Context, 0));
    OK(NetBridgeRxNext(bridge, &rx));
    NetBridgeRxDrop(bridge, &rx);
    CHECK(source.HasWork(source.Context, 0));

    // The frames that wait keep the worker awake, also when no message can be read.
    g_endlessMessage = NULL;
    CHECK(NetCoreRunPass(g_floodRuntime.Core));
    DestroyFloodStack();
}

// A driver that sends without an end delays nothing else. Every pass still ends, and
// a command and a timer that is due run in the next pass. No frame is refused, also
// when the list is as full as the gate allows.
static void
TestFloodDelaysNothing(void)
{
    uint32_t         commands = 0;
    NetCommand_t     command = { .Type = NET_COMMAND_CALL, .Function = CountCommand,
                                 .FunctionContext = &commands };
    NetTimerEvent_t  event = { .Module = 1000 };
    NetTimerRef_t    timer;
    NetBridgeStats_t bridgeStats;
    NetCoreStats_t   before;
    NetCoreStats_t   after;
    uint64_t         messages;

    CreateFloodStack();
    g_endlessMessage = FullMessage;
    g_messagesRead = g_mostWaiting = 0;
    g_framesAccepted = g_framesReturned = 0;
    for (uint32_t pass = 0; pass < 500; pass++) {
        NetCoreGetStats(g_floodRuntime.Core, &before);
        OK(NetCoreSubmit(g_floodRuntime.Core, &command));
        OK(NetTimerSchedule(NetCoreGetTimers(g_floodRuntime.Core), g_floodClock, &event, &timer));
        messages = g_messagesRead;
        CHECK(NetCoreRunPass(g_floodRuntime.Core));
        CHECK(commands == pass + 1 && g_messagesRead - messages <= NET_ADAPTER_MESSAGE_QUOTA);
        NetCoreGetStats(g_floodRuntime.Core, &after);
        CHECK(after.TimersDispatched + after.TimersUnhandled == before.TimersDispatched + before.TimersUnhandled + 1);
        g_floodClock += 1000;
    }
    NetBridgeGetStats(NetCoreGetBridge(g_floodRuntime.Core), &bridgeStats);
    CHECK(g_messagesRead > 50 && g_mostWaiting == 127);
    CHECK(bridgeStats.RxRefusedFull == 0 && g_framesAccepted == g_messagesRead * NET_ADAPTER_BATCH_MAX);
    CHECK(g_framesReturned + 128 >= g_framesAccepted);
    DestroyFloodStack();
}

// Messages that bring no frames, such as acknowledgments, meet only the quota.
static void
EmptyMessage(void)
{
    g_messagesRead++;
}

static void
TestMessageQuota(void)
{
    CreateFloodStack();
    g_endlessMessage = EmptyMessage;
    g_messagesRead = 0;
    CHECK(NetCoreRunPass(g_floodRuntime.Core) && g_messagesRead == 16);
    CHECK(NetCoreRunPass(g_floodRuntime.Core) && g_messagesRead == 32);
    DestroyFloodStack();
}

/**
 * The wait of the worker loop (runtime/worker.c). These tests call it without a
 * worker.
 */

static void
CheckWait(NetworkRuntime_t* runtime, uint64_t now, uint64_t deadline, uint64_t expected)
{
    __Wait(runtime, now, deadline);
    CHECK(g_waitHasEnd && g_waitEnd == expected);
}

// The worker sleeps until the deadline, but never longer than the recovery
// interval.
static void
TestWaitEndsAtTheDeadline(void)
{
    NetworkRuntime_t runtime = { .EventSet = MOCK_SET, .Wake = MOCK_WAKE };
    const uint64_t   now = 5000 * NSEC_PER_SEC + 400000;

    SetWaitMode(WAIT_RECORD);
    CheckWait(&runtime, now, now + 30 * NSEC_PER_MSEC, now + 30 * NSEC_PER_MSEC);
    CheckWait(&runtime, now, now + 1, now + 1);
    CheckWait(&runtime, now, now + 500 * NSEC_PER_MSEC, now + 100 * NSEC_PER_MSEC);
    CheckWait(&runtime, now, NET_TIME_NONE, now + 100 * NSEC_PER_MSEC);
    // A deadline that has passed does not sleep. One nanosecond is long over.
    CheckWait(&runtime, now, now, 1);
    CheckWait(&runtime, now, now - 1, 1);

    // Without a clock a wait has no end, and work that is due does not sleep.
    CheckWait(&runtime, 0, 0, 1);
    __Wait(&runtime, 0, 100);
    CHECK(!g_waitHasEnd);
    SetWaitMode(WAIT_REAL_TIME);
}

// The wait resets the wake event, also when it does not sleep, and leaves the
// messages to the next pass. The wake event is seen when every port
// has a message too.
static void
TestWaitCollectsEvents(void)
{
    NetworkRuntime_t runtime = { .EventSet = MOCK_SET, .Wake = MOCK_WAKE };

    SetWaitMode(WAIT_RECORD);
    for (int i = 0; i < NET_ADAPTER_LIMIT; i++) {
        struct ioset_event event = { .events = IOSETIN | IOSETLVT, .data.iod = 2000 + i };

        CHECK(ioset_ctrl(MOCK_SET, IOSET_ADD, 2000 + i, &event) == 0);
        SignalClient(2000 + i);
    }
    OK(NetworkRuntimeWakeWorker(&runtime));
    __Wait(&runtime, 1000, 1000);
    CHECK(!IsReady(MOCK_WAKE));
    for (int i = 0; i < NET_ADAPTER_LIMIT; i++) {
        CHECK(IsReady(2000 + i));
        CHECK(ioset_ctrl(MOCK_SET, IOSET_DEL, 2000 + i, NULL) == 0);
    }
    SetWaitMode(WAIT_REAL_TIME);
}

static void
CheckDeadlines(uint64_t stack, uint64_t portMilliseconds, uint64_t expected)
{
    struct AdapterEntry* entry = NetworkAdapterRegistryFindPortLocked(SILENT_DEVICE, 0);

    atomic_store(&g_stackDeadline, stack);
    entry->AttachAfter = portMilliseconds;
    NetworkAdapterRegistryMarkPortLocked(entry);
    NetworkAdapterRegistryEndPass(NSEC_PER_SEC);
    CHECK(__EarlierDeadline(&g_runtime) == expected);
    atomic_store(&g_stackDeadline, 0);
}

// The worker gets the earlier of the deadlines of the stack and of the ports.
static void
TestEarlierDeadlineWins(void)
{
    NetworkAdapterRegistryDiscover(SILENT_DEVICE, SILENT_DRIVER);
    CheckDeadlines(1500 * NSEC_PER_MSEC, 2000, 1500 * NSEC_PER_MSEC);
    CheckDeadlines(3000 * NSEC_PER_MSEC, 2000, 2000 * NSEC_PER_MSEC);
    CheckDeadlines(NET_TIME_NONE, 2000, 2000 * NSEC_PER_MSEC);
    NetworkAdapterRegistryRemove(SILENT_DEVICE);
    // The slot is looked at once more when its time comes, and is free then.
    NetworkAdapterRegistryEndPass(2 * NSEC_PER_SEC);

    atomic_store(&g_stackDeadline, 1500 * NSEC_PER_MSEC);
    CHECK(__EarlierDeadline(&g_runtime) == 1500 * NSEC_PER_MSEC);
    atomic_store(&g_stackDeadline, NET_TIME_NONE);
    CHECK(__EarlierDeadline(&g_runtime) == NET_TIME_NONE);
    atomic_store(&g_stackDeadline, 0);
    // The visits above began at made-up times, which must not count as hold times.
    memset(&g_lockStats, 0, sizeof(g_lockStats));
}

// Starts the runtime and connects it to the adapters, as main.c does.
static void
StartRuntime(void)
{
    OK(NetworkRuntimeStart());
    OK(NetworkRuntimeConnectAdapters());
}

static void
TestStartInstallsHooksAndReplaysState(void)
{
    // The hooks are a step of their own, which needs a running stack.
    CHECK(NetworkRuntimeConnectAdapters() == OS_ENOTSUPPORTED);
    OK(NetworkRuntimeStart());
    usched_mtx_lock(&g_lock);
    CHECK(g_hooks.State == NULL && g_hooks.ReceivePacket == NULL);
    usched_mtx_unlock(&g_lock);

    // The adapter is running before the runtime starts. Installing the hooks
    // tells the stack about it, so its interface appears without a new event.
    OK(NetworkRuntimeConnectAdapters());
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
    StartRuntime();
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
    StartRuntime();
    WaitForInterface();
    g_refuseDestroy = true;
    CHECK(NetworkRuntimeStop() == OS_EBUSY);
    CHECK(!g_refuseDestroy && g_runtime.Core != NULL && g_hooks.State == NULL);
    CHECK(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_UNHOOKED);
    CHECK(NetworkRuntimeStart() == OS_EEXISTS);
    OK(NetworkRuntimeStop());
    CHECK(g_runtime.Core == NULL && NetworkRuntimeStop() == OS_ENOENT);
}

// The tests of the worker loop below turn the end of a wait off, so nothing but
// an event ends the sleep of the worker. BridgeStats wakes the worker, so it is
// only used when the work under test is done.

static uint32_t
LockedRxCount(void)
{
    uint32_t count;

    usched_mtx_lock(&g_lock);
    count = g_model.RxCount;
    usched_mtx_unlock(&g_lock);
    return count;
}

// Waits until the worker sleeps, with every event collected.
static void
WaitForSleep(void)
{
    unsigned waits;
    uint32_t tries = 0;

    do {
        CHECK(++tries < 250);
        waits = atomic_load(&g_waits);
        for (int i = 0; i < 20; i++) {
            Nap();
        }
    } while (waits != atomic_load(&g_waits) || IsReady(MOCK_WAKE));
}

// A driver message ends the wait. The worker reads it, the stack gets the frame,
// and the buffer goes back to the driver, with no other thread taking part.
static void
TestDriverMessageEndsTheWait(void)
{
    NetBridgeStats_t before = BridgeStats();

    SetWaitMode(WAIT_FOR_EVENTS);
    SetWorkerServesModel(true);
    WaitForSleep();
    ReceiveFrame();
    CHECK(LockedRxCount() == 7);
    SignalClient(g_entry->Endpoint);
    WAIT_UNTIL(LockedRxCount() == 8);
    CHECK(BridgeStats().RxReturned == before.RxReturned + 1);
}

// A frame of the stack goes out without a driver message. The driver gets it in
// the next round, and its result comes back the same way.
static void
TestSubmitEndsTheWait(void)
{
    NetBridgeStats_t before = BridgeStats();
    NetBridgeStats_t after;
    uint32_t         tries = 0;

    WaitForSleep();
    SubmitFrame();
    do {
        Nap();
        after = BridgeStats();
        CHECK(++tries < 5000);
    } while (after.TxResults != before.TxResults + 1);
}

// A port that used up its request budget sends the rest at the end of the next
// passes, before the worker sleeps.
static void
TestUsedBudgetKeepsTheWorkerAwake(void)
{
    uint32_t left;
    uint32_t tries = 0;

    WaitForSleep();
    usched_mtx_lock(&g_lock);
    g_budgetsUsed = 5;
    usched_mtx_unlock(&g_lock);
    SignalClient(g_entry->Endpoint);
    do {
        Nap();
        usched_mtx_lock(&g_lock);
        left = g_budgetsUsed;
        usched_mtx_unlock(&g_lock);
        CHECK(++tries < 5000);
    } while (left != 0);
    CHECK(g_sleepsAtUsedBudget[0] == g_sleepsAtUsedBudget[1]);
}

// A module that sends one frame at the end of a pass, as TCP does with its
// acknowledgments.
static bool g_sendAtPassEnd;

static void
SendAtPassEnd(void* context, uint64_t now)
{
    if (g_sendAtPassEnd) {
        g_sendAtPassEnd = false;
        OK(SendFrame(context, NULL));
    }
}

static oserr_t
SendFrameNowAndAtPassEnd(NetCore_t* core, void* context)
{
    const NetModule_t module = { .Name = "pass end", .Context = core, .OnPassEnd = SendAtPassEnd };
    oserr_t           status = NetCoreAddModule(core, &module, NULL);

    if (status != OS_EOK) {
        return status;
    }
    g_sendAtPassEnd = true;
    return SendFrame(core, NULL);
}

// The frames of one pass leave in one batch. The second frame is made after the last
// item of the pass. The batch size of the controller model is two.
static void
TestFramesOfAPassLeaveTogether(void)
{
    NetCommand_t     command = { .Type = NET_COMMAND_CALL, .Function = SendFrameNowAndAtPassEnd };
    NetBridgeStats_t before = BridgeStats();
    uint32_t         batches;
    uint32_t         tries = 0;

    WaitForSleep();
    usched_mtx_lock(&g_lock);
    batches = g_txBatches;
    usched_mtx_unlock(&g_lock);
    OK(RunCommand(&command));
    while (BridgeStats().TxResults != before.TxResults + 2) {
        Nap();
        CHECK(++tries < 5000);
    }
    usched_mtx_lock(&g_lock);
    CHECK(g_txBatches == batches + 1 && g_txBatchFrames == 2);
    usched_mtx_unlock(&g_lock);
}

static enum AdapterEntryState
LockedPortState(uuid_t device)
{
    enum AdapterEntryState state = ADAPTER_ENTRY_FREE;
    struct AdapterEntry*   entry;

    usched_mtx_lock(&g_lock);
    entry = __FindEntry(device, 0);
    if (entry != NULL) {
        state = entry->State;
    }
    usched_mtx_unlock(&g_lock);
    return state;
}

// A port that appears wakes the worker, which attaches it. A failed attach leaves
// nothing in the event set, and a port that is removed takes its client along.
static void
TestWorkerAttachesPorts(void)
{
    uint64_t retryAt = 0;
    uint32_t tries = 0;

    WaitForSleep();
    CHECK(CountMembers() == 2);
    NetworkAdapterRegistryDiscover(SILENT_DEVICE, SILENT_DRIVER);
    WAIT_UNTIL(LockedPortState(SILENT_DEVICE) == ADAPTER_ENTRY_ATTACHED);
    CHECK(CountMembers() == 3);
    NetworkAdapterRegistryRemove(SILENT_DEVICE);
    WAIT_UNTIL(LockedPortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);
    CHECK(CountMembers() == 2);

    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = true;
    pthread_mutex_unlock(&g_mockLock);
    NetworkAdapterRegistryDiscover(SILENT_DEVICE, SILENT_DRIVER);
    do {
        Nap();
        usched_mtx_lock(&g_lock);
        retryAt = __FindEntry(SILENT_DEVICE, 0)->AttachAfter;
        usched_mtx_unlock(&g_lock);
        CHECK(++tries < 5000);
    } while (retryAt == 0);
    WaitForSleep();
    CHECK(LockedPortState(SILENT_DEVICE) == ADAPTER_ENTRY_WAITING_FOR_DRIVER && CountMembers() == 2);
    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = false;
    pthread_mutex_unlock(&g_mockLock);
    NetworkAdapterRegistryRemove(SILENT_DEVICE);
    SetWaitMode(WAIT_REAL_TIME);
}

// Looks for a wait of the worker that ends exactly at a deadline, which is given
// to it by setDeadline. A busy host can reach the deadline before the worker
// waits, so the test tries again with a new one.
static void
CheckLoopSleepsUntil(void (*setDeadline)(uint64_t milliseconds))
{
    uint32_t tries = 0;
    bool     seen;

    do {
        uint64_t deadline = HostMilliseconds() + 60;

        pthread_mutex_lock(&g_mockLock);
        g_wantedEnd = deadline * NSEC_PER_MSEC;
        g_sawWantedEnd = false;
        pthread_mutex_unlock(&g_mockLock);
        setDeadline(deadline);
        OK(NetworkRuntimeWakeWorker(&g_runtime));
        while (HostMilliseconds() <= deadline) {
            Nap();
        }
        pthread_mutex_lock(&g_mockLock);
        seen = g_sawWantedEnd;
        pthread_mutex_unlock(&g_mockLock);
        CHECK(++tries < 50);
    } while (!seen);
}

static void
SetPortDeadline(uint64_t milliseconds)
{
    usched_mtx_lock(&g_lock);
    __FindEntry(SILENT_DEVICE, 0)->AttachAfter = milliseconds;
    NetworkAdapterRegistryMarkPortLocked(__FindEntry(SILENT_DEVICE, 0));
    usched_mtx_unlock(&g_lock);
}

static void
SetStackDeadline(uint64_t milliseconds)
{
    atomic_store(&g_stackDeadline, milliseconds * NSEC_PER_MSEC);
}

// The loop sleeps until the deadline of a port, and until one of the stack. The
// port of the model has no deadline of its own here, as its next poll is moved
// far away.
static void
TestLoopSleepsUntilTheDeadline(void)
{
    usched_mtx_lock(&g_lock);
    g_entry->Adapter->Config.PollMilliseconds = 1000000;
    g_entry->Adapter->Config.IdlePollMilliseconds = 1000000;
    g_entry->Adapter->Drain.NextPoll += 1000000;
    g_entry->Adapter->Drain.NextIdlePoll += 1000000;
    usched_mtx_unlock(&g_lock);

    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = true;
    pthread_mutex_unlock(&g_mockLock);
    NetworkAdapterRegistryDiscover(SILENT_DEVICE, SILENT_DRIVER);
    CheckLoopSleepsUntil(SetPortDeadline);
    NetworkAdapterRegistryRemove(SILENT_DEVICE);
    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = false;
    pthread_mutex_unlock(&g_mockLock);

    CheckLoopSleepsUntil(SetStackDeadline);
    atomic_store(&g_stackDeadline, 0);
    usched_mtx_lock(&g_lock);
    g_entry->Adapter->Config.PollMilliseconds = 30;
    g_entry->Adapter->Config.IdlePollMilliseconds = 30;
    g_entry->Adapter->Drain.NextPoll = g_entry->Adapter->Drain.NextIdlePoll = 0;
    usched_mtx_unlock(&g_lock);
}

// The drivers are served during a stop as well. The driver holds a frame when the
// stop begins, and the worker itself reads the result.
static void
TestStopServesTheDrivers(void)
{
    pthread_t stop;

    // The worker is kept away from the model until the stop has begun.
    SetWorkerServesModel(false);
    SubmitFrame();
    atomic_store(&g_stopDone, false);
    CHECK(pthread_create(&stop, NULL, StopRuntime, NULL) == 0);
    WAIT_UNTIL(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPING);
    SetWorkerServesModel(true);
    SignalClient(g_entry->Endpoint);
    CHECK(pthread_join(stop, NULL) == 0);
    OK(g_stopStatus);
    SetWorkerServesModel(false);
    PUMP_UNTIL(!g_model.Events && g_model.RxCount == 8);
}

// Runs the tests of the worker loop in a run of the stack of their own.
static void
TestWorkerLoop(void)
{
    StartRuntime();
    WaitForInterface();
    TestDriverMessageEndsTheWait();
    TestSubmitEndsTheWait();
    TestUsedBudgetKeepsTheWorkerAwake();
    TestFramesOfAPassLeaveTogether();
    TestWorkerAttachesPorts();
    TestLoopSleepsUntilTheDeadline();
    TestStopServesTheDrivers();
}

// Exercise registry removal through the installed runtime hook. Looking up the
// interface runs on the worker, so the test also checks the command boundary. The
// worker closes the session and takes its client out of the event set.
static void
TestRegistryRemovalReachesCore(void)
{
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = FindPhysicalInterface };
    uint32_t attempts = 0;
    oserr_t status;

    StartRuntime();
    WaitForInterface();
    CHECK(g_hooks.Removed != NULL && CountMembers() == 2);
    NetworkAdapterRegistryRemove(DEVICE);
    do {
        status = RunCommand(&command);
        CHECK(status == OS_EOK || status == OS_ENOENT);
        if (status == OS_ENOENT) {
            break;
        }
        Nap();
        CHECK(++attempts < 2000);
    } while (true);
    WAIT_UNTIL(LockedPortState(DEVICE) == ADAPTER_ENTRY_FREE);
    CHECK(CountMembers() == 1);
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
    StartRuntime();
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
    CHECK(pthread_cond_init(&g_mockCondition, &attributes) == 0);
    CHECK(pthread_condattr_destroy(&attributes) == 0);

    TestFailedStartLeavesNothingBehind();
    TestWaitEndsAtTheDeadline();
    TestWaitCollectsEvents();
    TestEarlierDeadlineWins();
    BringAdapterUp();

    TestLockWaitIsMeasured();
    TestWorkerLocksOnePortAtATime();
    TestBridgeLimits();
    TestReceiveGate();
    TestFloodDelaysNothing();
    TestMessageQuota();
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
    TestWorkerLoop();
    TestRegistryRemovalReachesCore();
    CheckRuntimeIsStopped();
    printf("stack_adapter_test: ok\n");
    return 0;
}
