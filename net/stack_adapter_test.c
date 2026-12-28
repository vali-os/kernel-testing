/**
 * Joined host test of the packet stack and the production adapter code.
 *
 * One test program holds the adapter registry (hooks, instances), the
 * adapter core (sessions, queues, pools), the bridge, the stack worker and the
 * runtime, all compiled from the production sources. Only the boundaries of the
 * operating system and of the driver are replaced:
 *   - the usched mutex and job, the event set and the wake event are host
 *     primitives (a job is a thread),
 *   - the driver is the deterministic controller model of net_adapter_test.c,
 *     which answers the control requests, batches and events of the adapter,
 *   - shared memory is the mock of net_shm_mock.c.
 * The device events of main.c are compiled in as well.
 *
 * The registry takes no lock. While the worker runs, every call of the registry must
 * come from it, and no hook may call the registry. The test checks both at each call
 * (RegistryCallBegins). The runner makes registry_calls.h for that from registry.h.
 *
 * The tests follow the same rule. What a test does with the registry, a session or
 * the controller model runs on the worker while there is one (OnWorker), so hooks run
 * there as in production. Most tests step the controller themselves (Pump). The tests
 * of the worker loop leave the steps to the worker, which then learns of driver
 * messages only through its event set.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <threads.h>
#include <time.h>

// The registry and the runtime call timespec_add of the Vali C library.
#include "host_timespec.h"

#include "registry-private.h"

#include "registry.c"
#include "registry-calls.c"

// Tells if the stack worker runs, and if the current thread is the worker.
static atomic_bool        g_workerRuns;
static _Thread_local bool t_isWorker;

// Tells if the current thread is inside the registry or steps a session, which is
// when hooks run.
static _Thread_local bool t_isInRegistry;

struct RegistryCall { const char* Name; };

// Begins a call of the registry. The runner can leave the check of the thread out with
// UNCHECKED_CALLERS. ThreadSanitizer then has to find a call from a wrong thread.
static struct RegistryCall
RegistryCallBegins(
    const char* name)
{
    // CHECK comes with net_adapter_test.c, further down.
#ifndef UNCHECKED_CALLERS
    if (atomic_load(&g_workerRuns) && !t_isWorker) {
        fprintf(stderr, "%s:%d: %s was called by a thread that is not the worker\n", __FILE__, __LINE__, name);
        abort();
    }
#endif
    if (t_isInRegistry) {
        fprintf(stderr, "%s:%d: %s was called by a hook\n", __FILE__, __LINE__, name);
        abort();
    }
    t_isInRegistry = true;
    return (struct RegistryCall) { .Name = name };
}

static void
RegistryCallEnds(
    const struct RegistryCall* call)
{
    (void)call;
    t_isInRegistry = false;
}

#define REGISTRY_CALL(name) \
    const struct RegistryCall call_ __attribute__((cleanup(RegistryCallEnds))) = RegistryCallBegins(name)

// Every call of a public function below this line is checked.
#include "registry_calls.h"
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

// The worker reads the statistics of the stack exactly when it looks at its latency, so
// the looks are counted here. The last report is kept, and so is the last line about
// ports that were still open when the worker left.
static atomic_uint     g_latencyChecks;
static pthread_mutex_t g_reportLock = PTHREAD_MUTEX_INITIALIZER;
static char            g_latencyReport[512];
static char            g_openPortsReport[512];

static void
TestCoreGetStats(
    NetCore_t*      core,
    NetCoreStats_t* statsOut)
{
    atomic_fetch_add(&g_latencyChecks, 1);
    NetCoreGetStats(core, statsOut);
}

static void
KeepReport(
    const char* format,
    ...)
{
    va_list arguments;
    char*   report;

    if (strstr(format, "worker latency") != NULL) {
        report = g_latencyReport;
    } else if (strstr(format, "have not closed") != NULL) {
        report = g_openPortsReport;
    } else {
        return;
    }
    va_start(arguments, format);
    pthread_mutex_lock(&g_reportLock);
    vsnprintf(report, sizeof(g_latencyReport), format, arguments);
    pthread_mutex_unlock(&g_reportLock);
    va_end(arguments);
}

#define NetCoreGetNextDeadline TestCoreNextDeadline
#define NetCoreGetStats        TestCoreGetStats
#pragma push_macro("WARNING")
#undef WARNING
#define WARNING(...) (KeepReport(__VA_ARGS__), NetTestLog("WARN", __VA_ARGS__))
#include "runtime/worker.c"
#pragma pop_macro("WARNING")
#undef NetCoreGetStats
#undef NetCoreGetNextDeadline

// The warnings of the interface query are counted.
static atomic_uint g_queryWarnings;
#pragma push_macro("WARNING")
#undef WARNING
#define WARNING(...) (atomic_fetch_add(&g_queryWarnings, 1), NetTestLog("WARN", __VA_ARGS__))
#include "runtime/interfaces.c"
#pragma pop_macro("WARNING")

// The device events and the start of the stack.
#include "main.c"

// The calls of the acceptance suites. ThreadSanitizer does not see the C11 functions
// of glibc, so the lock and the condition are those of pthread.
static int
HostTimedWait(pthread_cond_t* condition, pthread_mutex_t* mutex, const struct timespec* until)
{
    return pthread_cond_timedwait(condition, mutex, until) == 0 ? thrd_success : thrd_timedout;
}

#define mtx_t                              pthread_mutex_t
#define cnd_t                              pthread_cond_t
#define mtx_init(mutex, type)              pthread_mutex_init(mutex, NULL)
#define mtx_lock(mutex)                    pthread_mutex_lock(mutex)
#define mtx_unlock(mutex)                  pthread_mutex_unlock(mutex)
#define cnd_init(condition)                pthread_cond_init(condition, NULL)
#define cnd_broadcast(condition)           pthread_cond_broadcast(condition)
#define cnd_timedwait(condition, mutex, t) HostTimedWait(condition, mutex, t)
#include "netadapter/registry_worker.h"
#undef mtx_t
#undef cnd_t
#undef mtx_init
#undef mtx_lock
#undef mtx_unlock
#undef cnd_init
#undef cnd_broadcast
#undef cnd_timedwait

#define main adapter_model_main
#include "net_adapter_test.c"
#undef main

#define DEVICE 10
#define PORT   0
#define DRIVER 2

// A device whose driver never answers.
#define SILENT_DEVICE 11
#define SILENT_DRIVER 3

// A second device with a controller model of its own.
#define SECOND_DEVICE 13

/**
 * Operating system boundary.
 */

// The interface query has the only lock of the runtime. It is a pthread mutex, since
// ThreadSanitizer does not see the C11 mutex functions of glibc.
static pthread_mutex_t g_hostQueryLock = PTHREAD_MUTEX_INITIALIZER;

void
usched_mtx_lock(struct usched_mtx* mutex)
{
    CHECK(mutex == &g_queryLock);
    pthread_mutex_lock(&g_hostQueryLock);
}

void
usched_mtx_unlock(struct usched_mtx* mutex)
{
    CHECK(mutex == &g_queryLock);
    pthread_mutex_unlock(&g_hostQueryLock);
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

// A test says how many more times a port uses up its request budget, and learns how
// often the worker slept before the first and the last of those visits.
static uint32_t    g_budgetsUsed;
static uint32_t    g_sleepsAtUsedBudget[2];
static atomic_uint g_waits;
static atomic_uint g_sleeps;

// Set by a test to make the next visit of a port take this long.
static atomic_uint g_slowVisitMilliseconds;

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
    uint32_t slow = atomic_exchange(&g_slowVisitMilliseconds, 0);

    if (slow != 0) {
        nanosleep(&(struct timespec) { .tv_nsec = (long)slow * 1000000 }, NULL);
    }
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

// What a test wants to do with the registry, a session or the controller model.
// g_mockLock protects the fields. The worker takes tasks from its start until its
// function returns.
static struct {
    void (*Function)(void* context);
    void*  Context;
    bool   WorkerTakesTasks;
} g_task;

// How long a test waits for the worker to do a task. The worker can be held by another
// test step for up to HOLD_LIMIT_MILLISECONDS.
#define TASK_LIMIT_SECONDS 30

// Runs a function on the worker and waits for it. Without a worker it runs right here.
//
// The worker runs it inside its wait for events, so between two rounds, and goes on
// waiting. The function itself therefore wakes nobody. A test can look at the registry
// and the wait of the worker still only ends for its own reasons.
static void
OnWorker(void (*function)(void*), void* context)
{
    struct timespec until;
    bool            done;

    CHECK(!t_isWorker && clock_gettime(CLOCK_MONOTONIC, &until) == 0);
    until.tv_sec += TASK_LIMIT_SECONDS;
    pthread_mutex_lock(&g_mockLock);
    CHECK(g_task.Function == NULL);
    g_task.Function = function;
    g_task.Context = context;
    pthread_cond_broadcast(&g_mockCondition);
    while (g_task.WorkerTakesTasks && g_task.Function != NULL) {
        CHECK(pthread_cond_timedwait(&g_mockCondition, &g_mockLock, &until) == 0);
    }
    done = g_task.Function == NULL;
    g_task.Function = NULL;
    pthread_mutex_unlock(&g_mockLock);
    if (!done) {
        function(context);
    }
}

// Runs the task of a test, if there is one. The caller holds g_mockLock, which is
// released meanwhile, because the function can signal events.
static void
RunTask(void)
{
    void (*function)(void*) = g_task.Function;
    void*  context = g_task.Context;

    if (function == NULL || !t_isWorker) {
        return;
    }
    pthread_mutex_unlock(&g_mockLock);
    function(context);
    pthread_mutex_lock(&g_mockLock);
    g_task.Function = NULL;
    pthread_cond_broadcast(&g_mockCondition);
}

static void
SetWorkerTakesTasks(bool takesTasks)
{
    pthread_mutex_lock(&g_mockLock);
    g_task.WorkerTakesTasks = takesTasks;
    pthread_cond_broadcast(&g_mockCondition);
    pthread_mutex_unlock(&g_mockLock);
}

// Reads and writes numbers that belong to the worker.
struct WorkerValue { uint32_t* Variable; uint32_t Value; };

static void
ReadValue(void* context)
{
    struct WorkerValue* value = context;
    value->Value = *value->Variable;
}

static uint32_t
ReadOnWorker(uint32_t* variable)
{
    struct WorkerValue value = { .Variable = variable };

    OnWorker(ReadValue, &value);
    return value.Value;
}

static void
WriteValue(void* context)
{
    struct WorkerValue* value = context;
    *value->Variable = value->Value;
}

static void
WriteOnWorker(uint32_t* variable, uint32_t newValue)
{
    struct WorkerValue value = { .Variable = variable, .Value = newValue };

    OnWorker(WriteValue, &value);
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

// Tells if the bridge has a report, a frame or a transmit result that the stack has not
// taken. Runs on the worker.
static bool
StackHasReports(void)
{
    NetBridge_t* bridge = NetCoreGetBridge(g_runtime.Core);

    return NetBridgeLifecycleHasWork(bridge) || NetBridgeRxHasWork(bridge) ||
           bridge->TxAdapterResults.Head != NET_SLOT_NONE;
}

int ioset_wait(int set, struct ioset_event* events, int count, struct timespec* until)
{
    uint64_t end = until != NULL ? (uint64_t)until->tv_sec * NSEC_PER_SEC + (uint64_t)until->tv_nsec : 0;
    int      result;

    CHECK(set == MOCK_SET);
    // No hook wakes the worker, so it must not sleep on what a hook stored. Hooks also
    // run after the pass, when the worker visits the ports. A test that sets the
    // deadline of the stack takes that check away.
    CHECK(!t_isWorker || end == 1 || atomic_load(&g_stackDeadline) != 0 || !StackHasReports());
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

        RunTask();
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
        g_lastWaitEnd = __MonotonicNanoseconds();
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
    t_isWorker = true;
    g_mockJob.Entry(g_mockJob.Argument, NULL);
    SetWorkerTakesTasks(false);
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
    atomic_store(&g_workerRuns, true);
    SetWorkerTakesTasks(true);
    CHECK(pthread_create(&g_jobThread, NULL, JobMain, NULL) == 0);
    return 1;
}

int
usched_job_join(uuid_t jobID, int* exitCode)
{
    CHECK(pthread_join(g_jobThread, NULL) == 0);
    atomic_store(&g_workerRuns, false);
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

// The model of SECOND_DEVICE. Only the tests of a stop use it.
static struct Fake g_secondModel;

// What the drivers do with a request to close. The worker sends it to the models in
// every test. The fields belong to the worker, like the models.
static struct {
    // The requests to close that DEVICE and SECOND_DEVICE got.
    uint32_t Requests[2];
    // The driver of DEVICE keeps the last request and does not answer it.
    bool                HoldAnswer;
    NetAdapterRequest_t Held;
} g_close;

// Tells if the worker steps the controller model. If not, the test does (Pump). It
// belongs to the worker, like the model.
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
StepModel(void* context)
{
    struct Fake* model = context;

    CHECK(!g_workerServesModel);
    AdvanceModel(__MonotonicNanoseconds() / NSEC_PER_MSEC);

    // The worker ends the session in a stop, and the events that were left mean nothing
    // then. The close itself is a matter of the worker (SendToModel).
    if (model == &g_model && (g_entry->Adapter != model->Adapter || model->Adapter->Intent.CloseRequested)) {
        model->Events = 0;
        return;
    }

    // The step hands requests to the driver and delivers its events and replies, so
    // hooks run inside it, as they do inside the registry.
    t_isInRegistry = true;
    Step(model);
    t_isInRegistry = false;

    // In production the step is a driver message, which ends the wait of the worker.
    // Here it runs inside the wait, and the hooks it calls wake nobody.
    if (t_isWorker) {
        SetReady(MOCK_WAKE, true);
    }
}

static void
Pump(void)
{
    OnWorker(StepModel, &g_model);
}

// Tells if the model has an event for the worker.
static bool
ModelHasMessage(const struct AdapterEntry* entry)
{
    return entry->Device == DEVICE && g_workerServesModel && g_model.Events != 0;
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
static uint32_t                     g_txBatches;
static uint32_t                     g_txBatchFrames;
static struct ctt_netadapter_packet g_lastTxPacket;

// Gives the driver of a session that closes its requests, which is the one to close.
static void
SendCloseToModel(struct Fake* model, uint32_t device, uint64_t now)
{
    NetAdapterRequest_t request;

    if (model->Now < now) {
        model->Now = now;
    }
    if (!Next(model, &request)) {
        return;
    }
    CHECK(request.Operation == SERVICE_CTT_NETADAPTER_CLOSE_ID);
    g_close.Requests[device]++;
    if (device == 0 && g_close.HoldAnswer) {
        g_close.Held = request;
        return;
    }
    Handle(model, &request);
}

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
    if (entry->Adapter->Intent.CloseRequested) {
        SendCloseToModel(entry->Device == DEVICE ? &g_model : &g_secondModel, entry->Device == DEVICE ? 0 : 1, now);
        return false;
    }
    if (!g_workerServesModel || entry->Device != DEVICE) {
        return false;
    }
    AdvanceModel(now);
    for (int i = 0; i < NET_ADAPTER_REQUEST_BUDGET; i++) {
        if (!Next(&g_model, &request)) {
            return false;
        }
        if (request.Operation == SERVICE_CTT_NETADAPTER_SUBMIT_TX_BATCH_ID) {
            g_lastTxPacket = request.Packets[0];
            g_txBatches++;
            g_txBatchFrames = request.Count;
        }
        Handle(&g_model, &request);
    }
    return true;
}

static void
StoreWorkerServesModel(void* serve)
{
    g_workerServesModel = *(bool*)serve;
}

static void
SetWorkerServesModel(bool serve)
{
    OnWorker(StoreWorkerServesModel, &serve);
}

static void
StoreSnapshot(void* snapshotOut)
{
    *(NetAdapterSnapshot_t*)snapshotOut = Snapshot(&g_model);
}

static NetAdapterSnapshot_t
ModelSnapshot(void)
{
    NetAdapterSnapshot_t snapshot;

    OnWorker(StoreSnapshot, &snapshot);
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

// Announces a device and steps its model until the port runs. No worker may run.
static struct AdapterEntry*
BringPortUp(struct Fake* model, uuid_t device)
{
    struct AdapterEntry* entry;
    int                  members = CountMembers();
    uint32_t             steps = 0;

    CHECK(!atomic_load(&g_workerRuns));
    NetworkAdapterRegistryDiscover(device, DRIVER);
    entry = NetworkAdapterRegistryFindPort(device, PORT);
    CHECK(entry != NULL);
    __AttachPendingPort(entry, 1000);
    CHECK(entry->Adapter != NULL && entry->InstanceId != 0 && CountMembers() == members + 1);

    // The controller model has eight slots per direction.
    entry->Adapter->Config.TxSlots = 8;
    entry->Adapter->Config.RxSlots = 8;
    // The tests of a stop and of the interface query leave the model alone for up
    // to a second. No request may run out of attempts in that time.
    entry->Adapter->Config.RetryMilliseconds = 500;
    entry->Adapter->Config.PollMilliseconds = 30;
    entry->Adapter->Config.IdlePollMilliseconds = 30;
    memset(model, 0, sizeof(*model));
    model->Adapter = entry->Adapter;
    if (device == DEVICE) {
        g_entry = entry;
    }

    while (Snapshot(model).State != NET_ADAPTER_RUNNING || model->RxCount != 8 || model->Events != 0) {
        StepModel(model);
        Nap();
        CHECK(++steps < 5000);
    }
    return entry;
}

// Brings the port of DEVICE up. A stop closes the port, so each run of the stack after
// the first one needs this again.
static void
BringAdapterUp(void)
{
    (void)BringPortUp(&g_model, DEVICE);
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
CompleteReceive(void* unused)
{
    CHECK(g_model.RxCount > 0);
    Record(&g_model, &g_model.Rx[--g_model.RxCount], true, false);
}

static void
ReceiveFrame(void)
{
    OnWorker(CompleteReceive, NULL);
}

/**
 * Tests.
 */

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
    CHECK(NetworkRuntimeStart(true) == OS_EUNKNOWN);
    g_failEventSet = false;
    CheckRuntimeIsStopped();

    g_failWakeEvent = true;
    CHECK(NetworkRuntimeStart(true) == OS_EUNKNOWN);
    g_failWakeEvent = false;
    CheckRuntimeIsStopped();

    g_failSetAdd = true;
    CHECK(NetworkRuntimeStart(true) == OS_EUNKNOWN);
    g_failSetAdd = false;
    CheckRuntimeIsStopped();

    g_failJob = true;
    CHECK(!NetworkAdapterRegistryIsInitialized());
    CHECK(NetworkRuntimeStart(true) == OS_EOOM);
    g_failJob = false;
    CHECK(NetworkAdapterRegistryIsInitialized() && CountMembers() == 1);
    CheckRuntimeIsStopped();
}

// A start that fails after it has told the stack about an adapter takes the hooks
// back before it frees the stack. The adapter is not disturbed.
static void
TestFailedStartRemovesTheHooks(void)
{
    g_failJob = true;
    CHECK(NetworkRuntimeStart(true) == OS_EOOM);
    g_failJob = false;
    CheckRuntimeIsStopped();
    ReceiveFrame();
    PUMP_UNTIL(g_model.RxCount == 8 && !g_model.Events);
    CHECK(ModelSnapshot().State == NET_ADAPTER_RUNNING);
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

// The number of frames that wait for the stack.
static uint32_t
CountWaiting(NetBridge_t* bridge)
{
    uint32_t count = 0;

    for (uint32_t index = bridge->RxReady.Head; index != NET_SLOT_NONE; index = bridge->RxLinks[index].Next) {
        count++;
    }
    return count;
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
    waiting = CountWaiting(bridge);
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
    CHECK(g_framesAccepted == 127 && CountWaiting(bridge) == 127);
    CHECK(!source.HasWork(source.Context, 0));

    for (uint32_t i = 0; i < 38; i++) {
        OK(NetBridgeRxNext(bridge, &rx));
        NetBridgeRxDrop(bridge, &rx);
    }
    CHECK(CountWaiting(bridge) == 89 && !source.HasWork(source.Context, 0));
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
    struct AdapterEntry* entry = NetworkAdapterRegistryFindPort(SILENT_DEVICE, 0);

    atomic_store(&g_stackDeadline, stack);
    entry->AttachAfter = portMilliseconds;
    NetworkAdapterRegistryMarkPort(entry);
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
}

// Starts the runtime and connects it to the adapters, with the function of main.c. The
// port runs before that. The stop of an earlier run has closed it.
static void
StartRuntime(void)
{
    if (g_entry->State != ADAPTER_ENTRY_ATTACHED) {
        BringAdapterUp();
    }
    OK(__StartPacketStack());
}

static void
TestStartInstallsHooksAndReplaysState(void)
{
    // The adapter is running before the runtime starts. Installing the hooks
    // tells the stack about it, so its interface appears without a new event. The
    // hooks are there before the worker runs, which RegistryCallBegins checks.
    StartRuntime();
    CHECK(g_hooks.State != NULL && g_hooks.ReceivePacket != NULL && g_hooks.Transmitted != NULL && g_hooks.Link != NULL);
    CHECK(NetworkRuntimeStart(true) == OS_EEXISTS);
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

static atomic_bool g_offerPaused;
static oserr_t     g_stopStatus;

// Stands in for the receive hook of the bridge. It keeps the frame until a stop was asked
// for and gives it to the bridge then. The hook runs on the worker.
static bool
PausedOffer(void* context, uuid_t device, uint32_t port, uint64_t instance, const NetAdapterRxPacket_t* packet)
{
    CHECK(t_isWorker);
    atomic_store(&g_offerPaused, true);
    WAIT_UNTIL(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPING);
    return NetBridgeOfferRx(context, device, port, instance, packet);
}

static void
InstallPausedOffer(void* unused)
{
    g_hooks.ReceivePacket = PausedOffer;
}

static void*
StopRuntime(void* unused)
{
    g_stopStatus = NetworkRuntimeStop();
    return NULL;
}

static void*
StopDuringOffer(void* unused)
{
    WAIT_UNTIL(atomic_load(&g_offerPaused));
    return StopRuntime(NULL);
}

// The port of DEVICE is closed and has left the event set, and its driver was asked once.
// The controller model answers the request to close in every test that uses this.
static void
CheckPortIsClosed(void)
{
    CHECK(!atomic_load(&g_workerRuns));
    CHECK(g_entry->State == ADAPTER_ENTRY_CLOSED && g_entry->Adapter == NULL);
    CHECK(g_close.Requests[0] == 1 && g_close.Requests[1] == 0 && CountMembers() == 1);
    CHECK(g_openPortsReport[0] == 0);
    memset(&g_close, 0, sizeof(g_close));
}

// Continues a stop that returned status until it is finished. One call gives up after
// __STOP_TIMEOUT_NANOSECONDS, and on a busy host the worker can need longer than that
// for its last passes.
static oserr_t
FinishStop(oserr_t status)
{
    for (uint32_t tries = 0; status == OS_EBUSY && tries < 10; tries++) {
        status = NetworkRuntimeStop();
    }
    return status;
}

// A receive hook runs when a stop is asked for. The worker runs the hook and
// the shutdown, so the shutdown cannot begin before the hook is done. The frame is in
// the bridge then, and the stop ends only after its buffer has gone back to the
// adapter.
static void
TestStopReturnsAFrameThatJustArrived(void)
{
    pthread_t stop;

    OnWorker(InstallPausedOffer, NULL);
    CHECK(pthread_create(&stop, NULL, StopDuringOffer, NULL) == 0);
    ReceiveFrame();
    PUMP_UNTIL(atomic_load(&g_offerPaused));
    CHECK(pthread_join(stop, NULL) == 0);
    OK(FinishStop(g_stopStatus));

    // The hooks are gone, and the buffer was given back. A session whose packet is still
    // held cannot be destroyed, and its port would not be closed.
    CHECK(g_hooks.State == NULL && g_hooks.ReceivePacket == NULL && g_hooks.Transmitted == NULL && g_hooks.Link == NULL);
    CheckPortIsClosed();
    CHECK(NetworkRuntimeStop() == OS_ENOENT);
}

// The driver takes one request and does not answer yet.
static void
TakeRequest(void* unused)
{
    NetAdapterRequest_t request;

    if (Next(&g_model, &request)) {
        Handle(&g_model, &request);
    }
}

static void
TestStopWaitsForTransmitInFlight(void)
{
    uint64_t completions;
    oserr_t  status = OS_EBUSY;
    uint32_t tries;

    // A second start works, and learns the adapter that was announced again.
    StartRuntime();
    WaitForInterface();
    completions = g_model.Highest;

    // The driver takes the frame and has not reported it yet. The stop cannot
    // free the record, so it reports that it is still waiting, with the worker,
    // hooks and stack in place.
    SubmitFrame();
    while (g_model.Highest == completions) {
        OnWorker(TakeRequest, NULL);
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
    CheckPortIsClosed();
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
    uint32_t tries = 0;

    StartRuntime();
    WaitForInterface();
    g_refuseDestroy = true;
    // A call whose time is over before the worker has left does not get as far as the
    // refusal.
    do {
        CHECK(NetworkRuntimeStop() == OS_EBUSY);
        CHECK(++tries <= 10);
    } while (g_refuseDestroy);
    CHECK(g_runtime.Core != NULL && g_hooks.State == NULL);
    CHECK(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_WORKER_JOINED);
    CHECK(NetworkRuntimeStart(true) == OS_EEXISTS);
    OK(NetworkRuntimeStop());
    CHECK(g_runtime.Core == NULL && NetworkRuntimeStop() == OS_ENOENT);
    CheckPortIsClosed();
}

// The tests of the worker loop below turn the end of a wait off, so nothing but
// an event ends the sleep of the worker. BridgeStats wakes the worker, so it is
// only used when the work under test is done.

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
    CHECK(ReadOnWorker(&g_model.RxCount) == 7);
    SignalClient(g_entry->Endpoint);
    WAIT_UNTIL(ReadOnWorker(&g_model.RxCount) == 8);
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
    WaitForSleep();
    WriteOnWorker(&g_budgetsUsed, 5);
    SignalClient(g_entry->Endpoint);
    WAIT_UNTIL(ReadOnWorker(&g_budgetsUsed) == 0);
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
    batches = ReadOnWorker(&g_txBatches);
    OK(RunCommand(&command));
    while (BridgeStats().TxResults != before.TxResults + 2) {
        Nap();
        CHECK(++tries < 5000);
    }
    CHECK(ReadOnWorker(&g_txBatches) == batches + 1 && ReadOnWorker(&g_txBatchFrames) == 2);
}

// Stands in for the State hook of the bridge and keeps the newest report back, so no
// lifecycle work keeps the worker awake.
static struct { uint64_t Instance; NetAdapterStatus_t Status; bool IsSet; } g_heldState;

static void
HoldState(void* context, uuid_t device, uint32_t port, uint64_t instance, const NetAdapterStatus_t* status)
{
    g_heldState.Instance = instance;
    g_heldState.Status = *status;
    g_heldState.IsSet = true;
}

static void
InstallHeldState(void* unused)
{
    g_heldState.IsSet = false;
    g_hooks.State = HoldState;
}

// Gives the bridge its hook back, and the report that was kept. The hook runs inside the
// wait here, so the wait is ended.
static void
ReleaseHeldState(void* unused)
{
    CHECK(g_heldState.IsSet);
    g_hooks.State = NetBridgeOnState;
    NetBridgeOnState(g_hooks.Context, DEVICE, PORT, g_heldState.Instance, &g_heldState.Status);
    SetReady(MOCK_WAKE, true);
}

// Reports a device the way deviced does. The handlers of main.c hand the event to
// the worker and return.
static void
AnnounceDevice(uuid_t device, uuid_t driver)
{
    g_deviceEvents.protocol_device(NULL, NULL, device, driver, SERVICE_CTT_NETADAPTER_ID);
}

static void
AnnounceRemoval(uuid_t device)
{
    g_deviceEvents.device_update(NULL, NULL, device, false);
}

// A copy of the registry entry of port 0 of a device. It is all zero, which is
// ADAPTER_ENTRY_FREE, if the registry has no such port.
struct EntryCopy { uuid_t Device; struct AdapterEntry Entry; };

static void
CopyEntry(void* context)
{
    struct EntryCopy*    copy = context;
    struct AdapterEntry* entry = __FindEntry(copy->Device, 0);

    if (entry != NULL) {
        copy->Entry = *entry;
    }
}

static struct AdapterEntry
ReadEntry(uuid_t device)
{
    struct EntryCopy copy = { .Device = device };

    OnWorker(CopyEntry, &copy);
    return copy.Entry;
}

static enum AdapterEntryState
PortState(uuid_t device)
{
    return ReadEntry(device).State;
}

// A port that appears wakes the worker, which attaches it. A failed attach leaves
// nothing in the event set, and a port that is removed takes its client along.
static void
TestWorkerAttachesPorts(void)
{
    WaitForSleep();
    CHECK(CountMembers() == 2);
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_ATTACHED);
    CHECK(CountMembers() == 3);
    AnnounceRemoval(SILENT_DEVICE);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);
    CHECK(CountMembers() == 2);

    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = true;
    pthread_mutex_unlock(&g_mockLock);
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_WAITING_FOR_DRIVER);
    WAIT_UNTIL(ReadEntry(SILENT_DEVICE).AttachAfter != 0);
    WaitForSleep();
    CHECK(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_WAITING_FOR_DRIVER && CountMembers() == 2);
    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = false;
    pthread_mutex_unlock(&g_mockLock);
    AnnounceRemoval(SILENT_DEVICE);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);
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
StorePortDeadline(void* milliseconds)
{
    struct AdapterEntry* entry = __FindEntry(SILENT_DEVICE, 0);

    entry->AttachAfter = *(uint64_t*)milliseconds;
    NetworkAdapterRegistryMarkPort(entry);
}

static void
SetPortDeadline(uint64_t milliseconds)
{
    OnWorker(StorePortDeadline, &milliseconds);
}

static void
SetStackDeadline(uint64_t milliseconds)
{
    atomic_store(&g_stackDeadline, milliseconds * NSEC_PER_MSEC);
}

static void
DelayPolls(void* unused)
{
    g_entry->Adapter->Config.PollMilliseconds = 1000000;
    g_entry->Adapter->Config.IdlePollMilliseconds = 1000000;
    g_entry->Adapter->Drain.NextPoll += 1000000;
    g_entry->Adapter->Drain.NextIdlePoll += 1000000;
}

static void
RestorePolls(void* unused)
{
    g_entry->Adapter->Config.PollMilliseconds = 30;
    g_entry->Adapter->Config.IdlePollMilliseconds = 30;
    g_entry->Adapter->Drain.NextPoll = g_entry->Adapter->Drain.NextIdlePoll = 0;
}

// The loop sleeps until the deadline of a port, and until one of the stack. The
// port of the model has no deadline of its own here, as its next poll is moved
// far away.
static void
TestLoopSleepsUntilTheDeadline(void)
{
    OnWorker(DelayPolls, NULL);

    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = true;
    pthread_mutex_unlock(&g_mockLock);
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_WAITING_FOR_DRIVER);
    CheckLoopSleepsUntil(SetPortDeadline);
    AnnounceRemoval(SILENT_DEVICE);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);
    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = false;
    pthread_mutex_unlock(&g_mockLock);

    CheckLoopSleepsUntil(SetStackDeadline);
    atomic_store(&g_stackDeadline, 0);
    OnWorker(RestorePolls, NULL);
}

// The longest end of a pass is in the latency report. The slow visit comes right after
// the worker has looked at its latency, so many quick ends follow before the next look.
static void
TestLongestEndOfAPassIsReported(void)
{
    uint32_t           checks = atomic_load(&g_latencyChecks);
    unsigned long long longest = 0;
    char               report[sizeof(g_latencyReport)];
    const char*        number;

    WAIT_UNTIL(NetworkRuntimeWakeWorker(&g_runtime) == OS_EOK && atomic_load(&g_latencyChecks) != checks);
    checks = atomic_load(&g_latencyChecks);
    atomic_store(&g_slowVisitMilliseconds, 100);
    SignalClient(g_entry->Endpoint);
    WAIT_UNTIL(NetworkRuntimeWakeWorker(&g_runtime) == OS_EOK && atomic_load(&g_latencyChecks) != checks);

    // The report is written right after the look. A command runs in a later round.
    (void)BridgeStats();
    pthread_mutex_lock(&g_reportLock);
    memcpy(report, g_latencyReport, sizeof(report));
    pthread_mutex_unlock(&g_reportLock);
    number = strstr(report, "longest end of a pass ");
    CHECK(number != NULL && sscanf(number, "longest end of a pass %llu ns", &longest) == 1);
    CHECK(longest >= 100000000);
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
    CHECK(pthread_create(&stop, NULL, StopRuntime, NULL) == 0);
    WAIT_UNTIL(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPING);
    SetWorkerServesModel(true);
    SignalClient(g_entry->Endpoint);
    CHECK(pthread_join(stop, NULL) == 0);
    OK(FinishStop(g_stopStatus));
    SetWorkerServesModel(false);
    CheckPortIsClosed();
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
    TestLongestEndOfAPassIsReported();
    TestStopServesTheDrivers();
}

static oserr_t
SendFrameAndCloseThePort(NetCore_t* core, void* context)
{
    oserr_t status = SendFrame(core, NULL);

    return status != OS_EOK ? status : NetworkAdapterRegistryClose(DEVICE, PORT);
}

// A port is closed in the pass that sent a frame. The visit after the pass closes the
// session, which cancels the frame and reports its result, when the worker has already
// found no more work. The worker must still not sleep on the result (see ioset_wait).
// The port stays closed, so this is a run of the stack of its own.
static void
TestResultAfterThePassIsDelivered(void)
{
    NetCommand_t     close = { .Type = NET_COMMAND_CALL, .Function = SendFrameAndCloseThePort };
    NetBridgeStats_t before;
    uint32_t         batches;

    StartRuntime();
    WaitForInterface();
    SetWorkerServesModel(true);
    WaitForSleep();
    before = BridgeStats();
    batches = ReadOnWorker(&g_txBatches);
    OnWorker(InstallHeldState, NULL);
    OK(RunCommand(&close));
    WaitForSleep();
    CHECK(BridgeStats().TxResults == before.TxResults + 1 && ReadOnWorker(&g_txBatches) == batches);
    CHECK(PortState(DEVICE) == ADAPTER_ENTRY_CLOSED && CountMembers() == 1);
    OnWorker(ReleaseHeldState, NULL);
    SetWorkerServesModel(false);
    OK(FinishStop(NetworkRuntimeStop()));
    CheckPortIsClosed();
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
    AnnounceRemoval(DEVICE);
    do {
        status = RunCommand(&command);
        CHECK(status == OS_EOK || status == OS_ENOENT);
        if (status == OS_ENOENT) {
            break;
        }
        Nap();
        CHECK(++attempts < 2000);
    } while (true);
    WAIT_UNTIL(PortState(DEVICE) == ADAPTER_ENTRY_FREE);
    CHECK(CountMembers() == 1);

    // The driver of a removed device has ended, so nobody is asked to close.
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(g_close.Requests[0] == 0 && g_openPortsReport[0] == 0);
}

/**
 * The close of the ports at the end of a stop.
 */

// Gives a port up that a test left with a session, as the removal of its device does.
// No worker runs.
static void
ForgetPort(uuid_t device)
{
    NetworkAdapterRegistryRemove(device);
    NetworkAdapterRegistryEndPass(__MonotonicNanoseconds());
    CHECK(__FindEntry(device, PORT) == NULL);
}

static void
CheckReportOfOpenPorts(const char* ports)
{
    const char* list = strstr(g_openPortsReport, "(device/port):");

    CHECK(list != NULL && strcmp(list + strlen("(device/port):"), ports) == 0);
    g_openPortsReport[0] = 0;
}

static void
HoldCloseAnswer(void* unused)
{
    g_close.HoldAnswer = true;
}

static void
AnswerHeldClose(void* unused)
{
    CHECK(g_close.Held.Operation == SERVICE_CTT_NETADAPTER_CLOSE_ID);
    t_isInRegistry = true;
    Handle(&g_model, &g_close.Held);
    t_isInRegistry = false;
    NetworkAdapterRegistryMarkPort(g_entry);
    SetReady(MOCK_WAKE, true);
}

static void
SetRetryMilliseconds(void* milliseconds)
{
    g_entry->Adapter->Config.RetryMilliseconds = *(uint32_t*)milliseconds;
}

// Every port with a session is closed, and each driver is asked once.
static void
TestStopClosesEveryPort(void)
{
    struct AdapterEntry* second;

    BringAdapterUp();
    second = BringPortUp(&g_secondModel, SECOND_DEVICE);
    CHECK(CountMembers() == 3);
    StartRuntime();
    WaitForInterface();
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(second->State == ADAPTER_ENTRY_CLOSED && second->Adapter == NULL);
    CHECK(g_close.Requests[1] == 1);
    g_close.Requests[1] = 0;
    CheckPortIsClosed();
    ForgetPort(SECOND_DEVICE);
}

// A stop without a port has nothing to close.
static void
TestStopWithoutPorts(void)
{
    ForgetPort(DEVICE);
    OK(NetworkRuntimeStart(true));
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(CountMembers() == 1 && g_close.Requests[0] == 0 && g_openPortsReport[0] == 0);
    CheckRuntimeIsStopped();
}

// The port is closing already when the stop begins. Its driver is not asked again, and
// the worker stays until it has answered.
static void
TestStopWaitsForAClosingPort(void)
{
    uint32_t  retry = 1000000;
    pthread_t stop;

    StartRuntime();
    WaitForInterface();
    OnWorker(HoldCloseAnswer, NULL);
    OnWorker(SetRetryMilliseconds, &retry);
    OK(NetTestRegistryClose(DEVICE, PORT));
    WAIT_UNTIL(ReadOnWorker(&g_close.Requests[0]) == 1);

    CHECK(pthread_create(&stop, NULL, StopRuntime, NULL) == 0);
    WAIT_UNTIL(atomic_load(&g_runtime.State) != NETWORK_RUNTIME_RUNNING &&
               atomic_load(&g_runtime.State) != NETWORK_RUNTIME_STOPPING);
    for (int i = 0; i < 100; i++) {
        Nap();
        CHECK(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_CLOSING);
    }
    OnWorker(AnswerHeldClose, NULL);
    CHECK(pthread_join(stop, NULL) == 0);
    OK(FinishStop(g_stopStatus));
    CheckPortIsClosed();
}

// The driver never answers. The session asks three times and is quarantined, and the
// worker leaves then. It asks no more on top of that, and logs no open port.
static void
TestStopLeavesAQuarantinedPort(void)
{
    uint32_t retry = 100;

    StartRuntime();
    WaitForInterface();
    OnWorker(HoldCloseAnswer, NULL);
    OnWorker(SetRetryMilliseconds, &retry);
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(g_entry->Adapter != NULL && g_entry->Adapter->State == NET_ADAPTER_QUARANTINED);
    CHECK(g_close.Requests[0] == 3 && g_openPortsReport[0] == 0);
    memset(&g_close, 0, sizeof(g_close));

    // The next run finds the port as it is, and its stop does not ask the driver again.
    OK(__StartPacketStack());
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(g_entry->Adapter->State == NET_ADAPTER_QUARANTINED);
    CHECK(g_close.Requests[0] == 0 && g_openPortsReport[0] == 0);
    ForgetPort(DEVICE);
}

// The time for the close is over before the session gives its driver up. The worker
// leaves and names the port.
static void
TestStopHasATimeLimit(void)
{
    uint32_t retry = 1000000;
    uint64_t start;

    StartRuntime();
    WaitForInterface();
    OnWorker(HoldCloseAnswer, NULL);
    OnWorker(SetRetryMilliseconds, &retry);
    start = HostMilliseconds();
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(HostMilliseconds() - start >= CLOSE_TIMEOUT_MILLISECONDS);
    CHECK(g_entry->State == ADAPTER_ENTRY_CLOSING && g_close.Requests[0] == 1);
    CheckReportOfOpenPorts(" 10/0");

    // Without a clock no time is ever over. The worker does not wait then.
    CHECK(!__IsDoneWithPorts(1, 2) && g_openPortsReport[0] == 0);
    CHECK(__IsDoneWithPorts(2, 2));
    CheckReportOfOpenPorts(" 10/0");
    CHECK(__IsDoneWithPorts(0, 2));
    CheckReportOfOpenPorts(" 10/0");

    // The session is still there, and the worker of the next run goes on with it.
    OK(__StartPacketStack());
    OnWorker(AnswerHeldClose, NULL);
    WAIT_UNTIL(PortState(DEVICE) == ADAPTER_ENTRY_CLOSED);
    OK(FinishStop(NetworkRuntimeStop()));
    CheckPortIsClosed();
}

static void
QuarantineSilentPort(void* unused)
{
    struct AdapterEntry* entry = __FindEntry(SILENT_DEVICE, 0);

    entry->Adapter->Info.port_count = 2;
    t_isInRegistry = true;
    NetAdapterQuarantine(entry->Adapter, OS_ETIMEOUT);
    t_isInRegistry = false;
    NetworkAdapterRegistryMarkPort(entry);
    SetReady(MOCK_WAKE, true);
}

static void
StoreSecondSilentPort(void* isAttached)
{
    struct AdapterEntry* entry = __FindEntry(SILENT_DEVICE, 1);

    *(bool*)isAttached = entry != NULL && entry->State == ADAPTER_ENTRY_ATTACHED;
    if (*(bool*)isAttached) {
        // The request that waits for its answer gets no other attempt.
        entry->Adapter->Config.RetryLimit = 1;
        entry->Adapter->Control.Deadline = 0;
    }
}

static void
StoreSecondSilentPortState(void* stateOut)
{
    *(enum AdapterEntryState*)stateOut = __FindEntry(SILENT_DEVICE, 1)->State;
}

static void
MarkSilentPort(void* unused)
{
    NetworkAdapterRegistryMarkPort(__FindEntry(SILENT_DEVICE, 0));
    SetReady(MOCK_WAKE, true);
}

static enum AdapterEntryState
SecondSilentPortState(void)
{
    enum AdapterEntryState state;

    OnWorker(StoreSecondSilentPortState, &state);
    return state;
}

// Port 0 of a device was quarantined before the stop. Its driver gets no request, but the
// port is closed, or its next visit would add port 1 again after that one was closed.
// Another port keeps the worker there for the visit.
static void
TestStopClosesAQuarantinedPort(void)
{
    uint32_t  retry = 1000000;
    bool      isAttached = false;
    unsigned  waits;
    pthread_t stop;

    StartRuntime();
    WaitForInterface();
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_ATTACHED);
    OnWorker(QuarantineSilentPort, NULL);
    WAIT_UNTIL((OnWorker(StoreSecondSilentPort, &isAttached), isAttached));
    OnWorker(HoldCloseAnswer, NULL);
    OnWorker(SetRetryMilliseconds, &retry);

    CHECK(pthread_create(&stop, NULL, StopRuntime, NULL) == 0);
    WAIT_UNTIL(SecondSilentPortState() == ADAPTER_ENTRY_CLOSED);
    waits = atomic_load(&g_waits);
    OnWorker(MarkSilentPort, NULL);
    WAIT_UNTIL(atomic_load(&g_waits) - waits >= 2);
    CHECK(SecondSilentPortState() == ADAPTER_ENTRY_CLOSED);
    OnWorker(AnswerHeldClose, NULL);
    CHECK(pthread_join(stop, NULL) == 0);
    OK(FinishStop(g_stopStatus));
    CHECK(__FindEntry(SILENT_DEVICE, 1)->State == ADAPTER_ENTRY_CLOSED && CountMembers() == 2);
    CHECK(__FindEntry(SILENT_DEVICE, 0)->State == ADAPTER_ENTRY_CLOSING);
    CHECK(__FindEntry(SILENT_DEVICE, 0)->Adapter->State == NET_ADAPTER_QUARANTINED);
    ForgetPort(SILENT_DEVICE);
    CheckPortIsClosed();
}

// A driver that waits to attach gets no session any more.
static void
TestStopDropsAWaitingDriver(void)
{
    StartRuntime();
    WaitForInterface();
    pthread_mutex_lock(&g_mockLock);
    g_failSetAdd = true;
    pthread_mutex_unlock(&g_mockLock);
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    WAIT_UNTIL(ReadEntry(SILENT_DEVICE).AttachAfter != 0);
    CHECK(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_WAITING_FOR_DRIVER);
    OK(FinishStop(NetworkRuntimeStop()));
    g_failSetAdd = false;
    CHECK(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);
    CheckPortIsClosed();
}

static NetAdapterTxPacket_t g_keptPacket;

static void
KeepTransmitSlot(void* unused)
{
    OK(NetworkAdapterRegistryTxAcquire(DEVICE, PORT, g_entry->InstanceId, &g_keptPacket));
}

// The driver has closed the session, and a packet that somebody holds keeps its memory.
// The driver needs nobody any more, so the worker leaves without a warning.
static void
TestStopLeavesAHeldPacket(void)
{
    StartRuntime();
    WaitForInterface();
    OnWorker(KeepTransmitSlot, NULL);
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(g_entry->State == ADAPTER_ENTRY_CLOSING && g_entry->Adapter->State == NET_ADAPTER_CLOSED);
    CHECK(g_openPortsReport[0] == 0);
    OK(NetworkAdapterRegistryTxCancel(DEVICE, PORT, g_entry->InstanceId, &g_keptPacket));
    NetworkAdapterRegistryEndPass(__MonotonicNanoseconds());
    CheckPortIsClosed();
}

static oserr_t
FaultBridge(NetCore_t* core, void* context)
{
    NetBridgeFault(NetCoreGetBridge(core), "made by the test");
    return OS_EOK;
}

static void
HoldTransmits(void* unused)
{
    g_model.HoldTx = true;
}

static void
CompleteHeldTransmit(void* unused)
{
    g_model.HoldTx = false;
    Record(&g_model, &g_lastTxPacket, false, false);
}

// The bridge is faulted and still has a frame with the adapter. The stop gives up and logs
// the fault. The worker stays with the hooks and the open port, and it still serves the
// driver. The result of the frame then lets the next stop finish.
static void
TestStopOfAFaultedBridgeServesTheDriver(void)
{
    NetCommand_t fault = { .Type = NET_COMMAND_CALL, .Function = FaultBridge };
    uint64_t     start;
    uint32_t     batches;
    unsigned     errors;

    StartRuntime();
    WaitForInterface();
    OnWorker(HoldTransmits, NULL);
    SetWorkerServesModel(true);
    batches = ReadOnWorker(&g_txBatches);
    SubmitFrame();
    WAIT_UNTIL(ReadOnWorker(&g_txBatches) == batches + 1);
    OK(RunCommand(&fault));

    errors = atomic_load(&NetTestErrorLines);
    start = HostMilliseconds();
    CHECK(NetworkRuntimeStop() == OS_EBUSY && HostMilliseconds() - start < 5000);
    CHECK(atomic_load(&NetTestErrorLines) == errors + 1);
    CHECK(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPING && g_hooks.Transmitted != NULL);
    CHECK(PortState(DEVICE) == ADAPTER_ENTRY_ATTACHED && ReadOnWorker(&g_close.Requests[0]) == 0);

    // The driver reports a received frame. The bridge refuses it, and the driver gets the
    // buffer back.
    ReceiveFrame();
    CHECK(ReadOnWorker(&g_model.RxCount) == 7);
    SignalClient(g_entry->Endpoint);
    WAIT_UNTIL(ReadOnWorker(&g_model.RxCount) == 8);
    CHECK(atomic_load(&g_runtime.State) == NETWORK_RUNTIME_STOPPING);

    OnWorker(CompleteHeldTransmit, NULL);
    SignalClient(g_entry->Endpoint);
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(g_runtime.Core == NULL && g_hooks.State == NULL);
    SetWorkerServesModel(false);
    CheckPortIsClosed();
}

// A faulted bridge that holds nothing does not keep the stack.
static void
TestStopOfAFaultedIdleBridge(void)
{
    NetCommand_t fault = { .Type = NET_COMMAND_CALL, .Function = FaultBridge };

    StartRuntime();
    WaitForInterface();
    OK(RunCommand(&fault));
    OK(FinishStop(NetworkRuntimeStop()));
    CHECK(g_runtime.Core == NULL);
    CheckPortIsClosed();
}

static void
TestStopClosesThePorts(void)
{
    TestStopClosesEveryPort();
    TestStopWithoutPorts();
    TestStopWaitsForAClosingPort();
    TestStopLeavesAQuarantinedPort();
    TestStopHasATimeLimit();
    TestStopClosesAQuarantinedPort();
    TestStopDropsAWaitingDriver();
    TestStopLeavesAHeldPacket();
    TestStopOfAFaultedBridgeServesTheDriver();
    TestStopOfAFaultedIdleBridge();
}

/**
 * The interface query (runtime/interfaces.c). The runtime runs, and one
 * interface exists.
 */

static atomic_bool g_workerHeld;
static atomic_bool g_workerRelease;

// How long a test can hold the worker. It is far longer than the time limit of any
// caller. A caller without a limit then gets its answer after all, and the test fails
// at the check of the limit. It would wait forever otherwise.
#define HOLD_LIMIT_MILLISECONDS 10000

// If the registry had the silent device when the worker was let go.
static enum AdapterEntryState g_heldPortState;

// Keeps the stack worker inside a command until the test lets it go.
static oserr_t
HoldWorker(NetCore_t* core, void* context)
{
    uint64_t             start = HostMilliseconds();
    struct AdapterEntry* entry;

    atomic_store(&g_workerHeld, true);
    while (!atomic_load(&g_workerRelease) && HostMilliseconds() - start < HOLD_LIMIT_MILLISECONDS) {
        Nap();
    }
    entry = __FindEntry(SILENT_DEVICE, 0);
    g_heldPortState = entry != NULL ? entry->State : ADAPTER_ENTRY_FREE;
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
    OK(FinishStop(NetworkRuntimeStop()));
    CheckPortIsClosed();
}

/**
 * The device events of main.c, which are handed to the worker. AddressSanitizer
 * sees a record that is freed twice or never.
 */

// Fills the command queue behind a worker that is held.
static void
FillCommandQueue(void)
{
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = DoNothing };
    oserr_t      status;

    do {
        status = NetCoreSubmit(g_runtime.Core, &command);
    } while (status == OS_EOK);
    CHECK(status == OS_EBUSY);
}

// Lets a held worker go and returns when it has run every command of a full queue.
// The last command goes in as soon as one place is free, and the queue is full again
// then. So the test waits for that command and submits none behind it.
static void
DrainCommandQueue(void)
{
    NetCommand_t command = { .Type = NET_COMMAND_CALL, .Function = DoNothing, .Completion = CommandDone };

    atomic_store(&g_commandDone, 0);
    atomic_store(&g_workerRelease, true);
    WAIT_UNTIL(NetCoreSubmit(g_runtime.Core, &command) == OS_EOK);
    WAIT_UNTIL(atomic_load(&g_commandDone) == 1);
}

// Events arrive while the worker goes round without a sleep. Nothing here orders the
// server loop and the worker, so ThreadSanitizer sees a registry that both use.
static void
TestDeviceEventsMeetABusyWorker(void)
{
    // This deadline of the stack has always passed.
    atomic_store(&g_stackDeadline, 1);
    for (int i = 0; i < 100; i++) {
        AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
        AnnounceRemoval(SILENT_DEVICE);
        Nap();
    }
    atomic_store(&g_stackDeadline, 0);
    FlushCommands();
    CHECK(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE && PortState(DEVICE) == ADAPTER_ENTRY_ATTACHED);
}

// Events that wait in the queue together keep their order. The last one decides if
// the device is there.
static void
TestDeviceEventsKeepTheirOrder(void)
{
    uint64_t instance;

    StartHoldingWorker();
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    AnnounceRemoval(SILENT_DEVICE);
    atomic_store(&g_workerRelease, true);
    FlushCommands();
    CHECK(g_heldPortState == ADAPTER_ENTRY_FREE);
    CHECK(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);

    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_ATTACHED);
    instance = ReadEntry(SILENT_DEVICE).InstanceId;

    // The device is pulled and comes back at once with a new driver.
    StartHoldingWorker();
    AnnounceRemoval(SILENT_DEVICE);
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER + 1);
    atomic_store(&g_workerRelease, true);
    FlushCommands();
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_ATTACHED);
    CHECK(ReadEntry(SILENT_DEVICE).InstanceId > instance);
    CHECK(ReadEntry(SILENT_DEVICE).Driver == SILENT_DRIVER + 1);

    AnnounceRemoval(SILENT_DEVICE);
    WAIT_UNTIL(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);
}

// Only the events of network adapters that appear or leave reach the worker.
static void
TestOtherDeviceEventsAreIgnored(void)
{
    g_deviceEvents.protocol_device(NULL, NULL, SILENT_DEVICE, SILENT_DRIVER, SERVICE_CTT_NETADAPTER_ID + 1);
    FlushCommands();
    CHECK(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);
    g_deviceEvents.device_update(NULL, NULL, DEVICE, true);
    FlushCommands();
    CHECK(PortState(DEVICE) == ADAPTER_ENTRY_ATTACHED);
}

// An event that finds the queue full is lost with one error line.
static void
TestDeviceEventWithFullQueue(void)
{
    unsigned errors = atomic_load(&NetTestErrorLines);

    StartHoldingWorker();
    FillCommandQueue();
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    CHECK(atomic_load(&NetTestErrorLines) == errors + 1);
    AnnounceRemoval(DEVICE);
    CHECK(atomic_load(&NetTestErrorLines) == errors + 2);
    DrainCommandQueue();
    CHECK(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE && PortState(DEVICE) == ADAPTER_ENTRY_ATTACHED);
}

// A stack that has stopped refuses every event. The port keeps the state in which the
// stop left it.
static void
TestDeviceEventWithoutStack(void)
{
    unsigned errors = atomic_load(&NetTestErrorLines);

    CHECK(NetworkRuntimeCallWorker(DoNothing, NULL) == OS_ENOTSUPPORTED);
    AnnounceDevice(SILENT_DEVICE, SILENT_DRIVER);
    AnnounceRemoval(DEVICE);
    CHECK(atomic_load(&NetTestErrorLines) == errors + 2);
    CHECK(PortState(SILENT_DEVICE) == ADAPTER_ENTRY_FREE);
    CheckPortIsClosed();
}

static void
TestDeviceEvents(void)
{
    StartRuntime();
    WaitForInterface();
    CHECK(NetworkRuntimeCallWorker(NULL, NULL) == OS_EINVALPARAMS);
    TestDeviceEventsMeetABusyWorker();
    TestDeviceEventsKeepTheirOrder();
    TestOtherDeviceEventsAreIgnored();
    TestDeviceEventWithFullQueue();
    OK(FinishStop(NetworkRuntimeStop()));
    TestDeviceEventWithoutStack();
}

/**
 * The registry calls of the acceptance suites (netadapter/registry_worker.h), in a
 * stack without adapters, as main.c starts it in a build with a suite.
 */

static atomic_uint g_suiteStates;

static void
SuiteState(void* context, uuid_t device, uint32_t port, uint64_t instance, const NetAdapterStatus_t* status)
{
    CHECK(t_isWorker && context == &g_suiteStates && device == DEVICE);
    atomic_fetch_add(&g_suiteStates, 1);
}

// Every wrapper makes its call on the worker and brings the result back.
static void
TestSuiteCallsRunOnTheWorker(void)
{
    const NetworkAdapterRegistryHooks_t hooks = { .Context = &g_suiteStates, .State = SuiteState };
    NetAdapterSnapshot_t                snapshot;
    NetAdapterTxPacket_t                packet;
    NetAdapterRxPacket_t                received;

    CHECK(g_hooks.State == NULL);
    OK(NetTestRegistrySetHooks(&hooks));
    CHECK(atomic_load(&g_suiteStates) == 1);
    OK(NetTestRegistrySetHooks(NULL));
    CHECK(g_hooks.State == NULL);

    OK(NetTestRegistrySnapshot(DEVICE, PORT, &snapshot));
    CHECK(snapshot.State == NET_ADAPTER_RUNNING && snapshot.InstanceId == g_entry->InstanceId);
    CHECK(NetTestRegistrySnapshot(SILENT_DEVICE, PORT, &snapshot) == OS_ENOENT);

    OK(NetTestRegistryTxAcquire(DEVICE, PORT, g_entry->InstanceId, &packet));
    CHECK(packet.Data != NULL);
    CHECK(NetTestRegistryTxSubmit(DEVICE, PORT, g_entry->InstanceId + 1, &packet, 60, 1) == OS_ENOENT);
    CHECK(packet.Data != NULL);
    OK(NetTestRegistryTxCancel(DEVICE, PORT, g_entry->InstanceId, &packet));
    CHECK(packet.Data == NULL);

    memset(&received, 0, sizeof(received));
    CHECK(NetTestRegistryRxRelease(DEVICE, PORT, g_entry->InstanceId, &received) != OS_EOK);
    CHECK(NetTestRegistryClose(SILENT_DEVICE, PORT) == OS_ENOENT);
}

// A caller gives up when the worker does not make the call in time, and the worker
// then frees the record. A call that is refused changes nothing.
static void
TestSuiteCallGivesUp(void)
{
    NetAdapterSnapshot_t snapshot;
    NetAdapterSnapshot_t untouched;
    uint64_t             start;

    memset(&snapshot, 0xA5, sizeof(snapshot));
    memset(&untouched, 0xA5, sizeof(untouched));
    StartHoldingWorker();
    start = HostMilliseconds();
    CHECK(NetTestRegistrySnapshot(DEVICE, PORT, &snapshot) == OS_ETIMEOUT);
    CHECK(HostMilliseconds() - start >= NET_TEST_CALL_TIMEOUT_MILLISECONDS - 50);
    FillCommandQueue();
    CHECK(NetTestRegistrySnapshot(DEVICE, PORT, &snapshot) == OS_EBUSY);
    CHECK(memcmp(&snapshot, &untouched, sizeof(snapshot)) == 0);
    DrainCommandQueue();
    OK(NetTestRegistrySnapshot(DEVICE, PORT, &snapshot));
}

static void
TestSuiteCalls(void)
{
    BringAdapterUp();
    OK(NetworkRuntimeStart(false));
    TestSuiteCallsRunOnTheWorker();
    TestSuiteCallGivesUp();
    OK(FinishStop(NetworkRuntimeStop()));
    CheckPortIsClosed();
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

    TestBridgeLimits();
    TestReceiveGate();
    TestFloodDelaysNothing();
    TestMessageQuota();
    TestQueryNeedsRunningRuntime();
    TestFailedStartRemovesTheHooks();
    TestStartInstallsHooksAndReplaysState();
    TestReceiveIsReturnedToTheAdapter();
    TestTransmitReachesTheDriver();
    TestStopReturnsAFrameThatJustArrived();
    TestQueryNeedsRunningRuntime();
    TestStopWaitsForTransmitInFlight();
    TestStopKeepsTheCoreItCannotFree();
    TestInterfaceQueries();
    TestDeviceEvents();
    TestSuiteCalls();
    TestWorkerLoop();
    TestResultAfterThePassIsDelivered();
    TestStopClosesThePorts();
    TestRegistryRemovalReachesCore();
    CheckRuntimeIsStopped();
    printf("stack_adapter_test: ok\n");
    return 0;
}
