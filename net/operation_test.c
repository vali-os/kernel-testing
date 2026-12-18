/**
 * Host tests for the socket operation engine: operation lifecycle, limits,
 * cancel and close when the record table is full, delivery that is held back
 * for one endpoint, and a threaded run with submitters, cancels and closes.
 */

#include "net_test.h"
#include "api/operations/operations-private.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

#define MAX_LOG 256

typedef struct WakePause {
    atomic_bool Entered;
    atomic_bool Resume;
} WakePause_t;

typedef struct Harness {
    NetOpEngine_t*       Engine;
    // The work source of Engine, stepped by hand instead of by a scheduler.
    NetSchedulerSource_t Work;
    // Behavior of the handlers.
    bool                 StartPends;
    bool                 StartCancels;
    uint32_t             StartTransferred;
    uint32_t             CancelTransferred;
    oserr_t              CancelResult;
    bool                 CompleteDuringCancel;
    NetOpEndpointRef_t   StartCancelEndpoint;
    // What happened. StartNow and CancelNow are the times the last Start and
    // Cancel handler were given.
    uint32_t             Started;
    uint32_t             CancelHandlerRuns;
    uint64_t             StartNow;
    uint64_t             CancelNow;
    NetOperation_t       LastStarted;
    NetOperation_t       Pending[MAX_LOG];
    uint32_t             PendingCount;
    NetOpCompletion_t    Completions[MAX_LOG];
    uint32_t             CompletionCount;
    uint64_t             Released[MAX_LOG];
    uint32_t             ReleasedCount;
    uint32_t             Wakes;
    WakePause_t*         WakePause;
    // Keys whose consumer has no room.
    uint64_t             FullKey;
    bool                 Full;
    bool                 ResumeDuringDelivery;
    NetOpEndpointRef_t   ResumeEndpoint;
    // Deliver closes CloseEndpoint once.
    bool                 CloseDuringDelivery;
    NetOpEndpointRef_t   CloseEndpoint;
} Harness_t;

static oserr_t
HandleStart(
    void*                 context,
    uint64_t              now,
    const NetOperation_t* operation,
    uint32_t*             transferredOut)
{
    Harness_t* harness = context;

    harness->Started++;
    harness->StartNow = now;
    harness->LastStarted = *operation;
    if (harness->StartCancels) {
        harness->StartCancels = false;
        CHECK_OK(NetOpCancel(harness->Engine, &harness->StartCancelEndpoint, operation->Request.RequestId));
    }
    if (harness->StartPends) {
        CHECK(harness->PendingCount < MAX_LOG);
        harness->Pending[harness->PendingCount++] = *operation;
        return OS_EINPROGRESS;
    }
    *transferredOut = harness->StartTransferred;
    return OS_EOK;
}

static oserr_t
HandleCancel(
    void*                 context,
    uint64_t              now,
    const NetOperation_t* operation,
    uint32_t*             transferredOut)
{
    Harness_t* harness = context;

    harness->CancelHandlerRuns++;
    harness->CancelNow = now;
    *transferredOut = harness->CancelTransferred;
    if (harness->CompleteDuringCancel) {
        CHECK_OK(NetOpComplete(harness->Engine, &operation->Ref, OS_EOK, harness->CancelTransferred));
    }
    return harness->CancelResult;
}

static oserr_t
HookDeliver(
    void*                    context,
    const NetOpCompletion_t* completion)
{
    Harness_t* harness = context;

    if (harness->CloseDuringDelivery) {
        harness->CloseDuringDelivery = false;
        CHECK_OK(NetOpEndpointClose(harness->Engine, &harness->CloseEndpoint));
    }
    if (harness->Full && completion->EndpointKey == harness->FullKey) {
        if (harness->ResumeDuringDelivery) {
            // The consumer made room after the full check but before the
            // worker could park this completion.
            harness->Full = false;
            NetOpDeliverResume(harness->Engine, &harness->ResumeEndpoint);
        }
        return OS_EBUSY;
    }
    CHECK(harness->CompletionCount < MAX_LOG);
    harness->Completions[harness->CompletionCount++] = *completion;
    return OS_EOK;
}

static void
HookReleased(
    void*    context,
    uint64_t key)
{
    Harness_t* harness = context;

    CHECK(harness->ReleasedCount < MAX_LOG);
    harness->Released[harness->ReleasedCount++] = key;
}

static void
HookWake(
    void* context)
{
    Harness_t* harness = context;

    harness->Wakes++;
    if (harness->WakePause != NULL) {
        atomic_store(&harness->WakePause->Entered, true);
        while (!atomic_load(&harness->WakePause->Resume)) {
            sched_yield();
        }
    }
}

static NetOpConfig_t
BaseConfig(
    Harness_t* harness)
{
    NetOpConfig_t config = {
        .MaxOperations = 8, .MaxEndpoints = 4, .MaxClients = 2,
        .Hooks = { .Context = harness, .Deliver = HookDeliver, .Released = HookReleased, .Wake = HookWake,
                   .WakeContext = harness }
    };
    return config;
}

static Harness_t*
NewHarness(
    NetOpConfig_t config)
{
    Harness_t* harness = calloc(1, sizeof(Harness_t));

    CHECK(harness != NULL);
    config.Hooks.Context = harness;
    config.Hooks.WakeContext = harness;
    CHECK_OK(NetOpEngineCreate(&config, &harness->Engine));
    NetOpGetWorkSource(harness->Engine, &harness->Work);
    CHECK_OK(NetOpSetHandlers(harness->Engine, NET_OP_CONNECT, HandleStart, HandleCancel));
    CHECK_OK(NetOpSetHandlers(harness->Engine, NET_OP_ACCEPT, HandleStart, HandleCancel));
    CHECK_OK(NetOpSetHandlers(harness->Engine, NET_OP_SEND, HandleStart, HandleCancel));
    CHECK_OK(NetOpSetHandlers(harness->Engine, NET_OP_RECEIVE, HandleStart, NULL));
    CHECK_OK(NetOpSetHandlers(harness->Engine, NET_OP_BIND, HandleStart, NULL));
    return harness;
}

static void
FreeHarness(
    Harness_t* harness)
{
    CHECK(NetOpIsIdle(harness->Engine));
    CHECK_OK(NetOpEngineDestroy(harness->Engine));
    free(harness);
}

// Runs the worker until it has nothing to do.
static uint32_t
Drain(
    Harness_t* harness)
{
    uint32_t steps = 0;

    while (NetTestHasWork(&harness->Work, 0)) {
        NetTestRunOne(&harness->Work, 0);
        CHECK(++steps < 10000);
    }
    return steps;
}

static NetOpRequest_t
Send(
    uint64_t id,
    uint32_t length,
    uint32_t descriptors)
{
    NetOpRequest_t request = { .Type = NET_OP_SEND, .RequestId = id, .Descriptors = descriptors };
    request.Data.Send.Length = length;
    return request;
}

static NetOpRequest_t
Receive(
    uint64_t id,
    uint32_t length)
{
    NetOpRequest_t request = { .Type = NET_OP_RECEIVE, .RequestId = id };
    request.Data.Receive.Length = length;
    return request;
}

static NetOpRequest_t
Simple(
    enum NetOpType type,
    uint64_t       id)
{
    NetOpRequest_t request = { .Type = type, .RequestId = id };
    if (type == NET_OP_CONNECT) {
        request.Data.Connect.Address.Family = NET_FAMILY_IPV4;
        request.Data.Connect.Port = 80;
    }
    if (type == NET_OP_BIND) {
        request.Data.Bind.Address.Family = NET_FAMILY_IPV4;
    }
    return request;
}

static NetOpEndpointRef_t
Open(
    Harness_t* harness,
    uint64_t   client,
    uint64_t   key)
{
    NetOpEndpointRef_t endpoint;
    CHECK_OK(NetOpEndpointOpen(harness->Engine, client, key, &endpoint));
    return endpoint;
}

static NetOpRef_t
Submit(
    Harness_t*                harness,
    const NetOpEndpointRef_t* endpoint,
    NetOpRequest_t            request)
{
    NetOpRef_t ref;
    CHECK_OK(NetOpSubmit(harness->Engine, endpoint, &request, &ref));
    return ref;
}

static oserr_t
TrySubmit(
    Harness_t*                harness,
    const NetOpEndpointRef_t* endpoint,
    NetOpRequest_t            request)
{
    NetOpRef_t ref;
    return NetOpSubmit(harness->Engine, endpoint, &request, &ref);
}

static enum NetOpState
StateOf(
    Harness_t*        harness,
    const NetOpRef_t* ref)
{
    enum NetOpState state;
    CHECK_OK(NetOpGetState(harness->Engine, ref, &state));
    return state;
}

// An operation that ends inside Start is queued, started and delivered, and its
// endpoint is released after close.
static void
TestImmediateCompletion(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 7, 100);
    NetOpStats_t       stats;
    NetOpRef_t         ref;

    harness->StartTransferred = 60;
    ref = Submit(harness, &endpoint, Send(1, 100, 2));
    CHECK(harness->Wakes == 1);
    CHECK(StateOf(harness, &ref) == NET_OP_QUEUED);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 100 && stats.LiveDescriptors == 2 && stats.LiveOperations == 1);

    Drain(harness);
    CHECK(harness->Started == 1);
    CHECK(harness->CompletionCount == 1);
    CHECK(harness->Completions[0].RequestId == 1 && harness->Completions[0].Status == OS_EOK);
    CHECK(harness->Completions[0].Transferred == 60 && harness->Completions[0].Type == NET_OP_SEND);
    CHECK(harness->Completions[0].EndpointKey == 100 && harness->Completions[0].Client == 7);
    CHECK(NetOpGetState(harness->Engine, &ref, &(enum NetOpState){ 0 }) == OS_ENOENT);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 0 && stats.LiveDescriptors == 0 && stats.LiveOperations == 0);
    CHECK(stats.Accepted == 1 && stats.Dispatched == 1 && stats.Completed == 1 && stats.Delivered == 1);

    CHECK(harness->ReleasedCount == 0);
    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    CHECK_STATUS(OS_ENOENT, NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    CHECK(harness->ReleasedCount == 1 && harness->Released[0] == 100);
    CHECK_STATUS(OS_ENOENT, NetOpEndpointClose(harness->Engine, &endpoint));
    FreeHarness(harness);
}

// A started operation is not a finished one. It keeps its charges until the
// protocol ends it, and a second end is refused.
static void
TestDispatchedIsNotCompleted(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpStats_t       stats;
    NetOpRef_t         connect;
    NetOpRef_t         send;
    NetOpRef_t         early = NET_OP_REF_INVALID;

    harness->StartPends = true;
    connect = Submit(harness, &endpoint, Simple(NET_OP_CONNECT, 1));
    send = Submit(harness, &endpoint, Send(2, 500, 1));
    early = connect;

    // Not started yet, so it cannot be ended.
    CHECK_STATUS(OS_EINVALPARAMS, NetOpComplete(harness->Engine, &early, OS_EOK, 0));
    Drain(harness);
    CHECK(harness->Started == 2);
    CHECK(StateOf(harness, &connect) == NET_OP_PENDING && StateOf(harness, &send) == NET_OP_PENDING);
    CHECK(harness->CompletionCount == 0);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.Dispatched == 2 && stats.Completed == 0 && stats.LiveBytes == 500);

    // Ending the send gives its bytes back at once, and delivers one result.
    CHECK_OK(NetOpComplete(harness->Engine, &harness->Pending[1].Ref, OS_EOK, 500));
    CHECK(StateOf(harness, &send) == NET_OP_DONE);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 0 && stats.LiveDescriptors == 0 && stats.LiveOperations == 2);
    Drain(harness);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].RequestId == 2);
    CHECK_STATUS(OS_ENOENT, NetOpComplete(harness->Engine, &harness->Pending[1].Ref, OS_EOK, 500));
    CHECK_STATUS(OS_EINVALPARAMS, NetOpComplete(harness->Engine, &harness->Pending[0].Ref, OS_EINPROGRESS, 0));

    CHECK_OK(NetOpComplete(harness->Engine, &harness->Pending[0].Ref, OS_ETIMEOUT, 0));
    Drain(harness);
    CHECK(harness->CompletionCount == 2 && harness->Completions[1].Status == OS_ETIMEOUT);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.StaleResults == 1);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

static void
TestSubmitRefusals(void)
{
    Harness_t*           harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t   endpoint = Open(harness, 1, 10);
    NetOpEndpointRef_t   stale = { 3, 1 };
    NetOpRequest_t       request = Simple(NET_OP_ACCEPT, 5);
    NetOpRequest_t       noRemote = { .Type = NET_OP_CONNECT, .RequestId = 8 };
    NetOpRequest_t       noLocal = { .Type = NET_OP_BIND, .RequestId = 8 };
    NetOpEngine_t*       bare;
    NetSchedulerSource_t bareWork;
    NetOpConfig_t        config = BaseConfig(NULL);
    NetOpEndpointRef_t   bareEndpoint;
    NetOpRef_t           ref;

    harness->StartPends = true;
    Submit(harness, &endpoint, request);
    CHECK_STATUS(OS_EINVALPARAMS, TrySubmit(harness, &endpoint, request));
    CHECK_STATUS(OS_EINVALPARAMS, TrySubmit(harness, &endpoint, Send(6, 0, 0)));
    CHECK_STATUS(OS_EINVALPARAMS, TrySubmit(harness, &endpoint, Receive(7, 0)));
    CHECK_STATUS(OS_EINVALPARAMS, TrySubmit(harness, &endpoint, noRemote));
    CHECK_STATUS(OS_EINVALPARAMS, TrySubmit(harness, &endpoint, noLocal));
    CHECK_STATUS(OS_EINVALPARAMS, TrySubmit(harness, &endpoint, Simple(NET_OP_NONE, 9)));
    CHECK_STATUS(OS_EINVALPARAMS, TrySubmit(harness, &endpoint, Simple(NET_OP_TYPE_COUNT, 9)));
    CHECK_STATUS(OS_ENOENT, TrySubmit(harness, &stale, Simple(NET_OP_ACCEPT, 11)));
    CHECK_STATUS(OS_EINVALPARAMS, NetOpSubmit(harness->Engine, &endpoint, NULL, &ref));

    // Handlers freeze once endpoints exist, and a type without one is refused.
    CHECK_STATUS(OS_EBUSY, NetOpSetHandlers(harness->Engine, NET_OP_SEND, HandleStart, NULL));
    config.Hooks.Context = harness;
    config.Hooks.WakeContext = harness;
    CHECK_OK(NetOpEngineCreate(&config, &bare));
    NetOpGetWorkSource(bare, &bareWork);
    CHECK_OK(NetOpSetHandlers(bare, NET_OP_SEND, HandleStart, NULL));
    CHECK_OK(NetOpEndpointOpen(bare, 1, 1, &bareEndpoint));
    CHECK_STATUS(OS_ENOTSUPPORTED, NetOpSubmit(bare, &bareEndpoint, &request, &ref));
    CHECK_OK(NetOpEndpointClose(bare, &bareEndpoint));
    while (NetTestHasWork(&bareWork, 0)) {
        NetTestRunOne(&bareWork, 0);
    }
    CHECK_OK(NetOpEngineDestroy(bare));

    // A closed endpoint takes nothing new.
    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    CHECK_STATUS(OS_ENOTCONNECTED, TrySubmit(harness, &endpoint, Simple(NET_OP_ACCEPT, 12)));
    Drain(harness);
    FreeHarness(harness);
}

// Limits are checked at accept, and every charge comes back. Each tier is
// tested alone, so a refusal can only come from that tier.
static void
TestLimits(void)
{
    NetOpConfig_t      config = BaseConfig(NULL);
    Harness_t*         harness;
    NetOpEndpointRef_t a;
    NetOpEndpointRef_t b;
    NetOpEndpointRef_t c;
    NetOpStats_t       stats;

    // One endpoint.
    config.PerEndpoint = (NetOpLimits_t) { .Operations = 3, .Bytes = 300, .Descriptors = 2 };
    harness = NewHarness(config);
    harness->StartPends = true;
    a = Open(harness, 1, 10);
    b = Open(harness, 1, 11);
    Submit(harness, &a, Send(1, 100, 0));
    Submit(harness, &a, Send(2, 100, 0));
    Submit(harness, &a, Send(3, 100, 0));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &a, Send(4, 1, 0)));
    CHECK_OK(NetOpCancel(harness->Engine, &a, 3));
    Drain(harness);
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &a, Send(4, 101, 0)));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &a, Send(4, 1, 3)));
    Submit(harness, &a, Send(4, 100, 2));
    Submit(harness, &b, Send(5, 300, 2));
    CHECK_OK(NetOpEndpointClose(harness->Engine, &a));
    CHECK_OK(NetOpEndpointClose(harness->Engine, &b));
    Drain(harness);
    FreeHarness(harness);

    // One client, shared by its endpoints and not by other clients.
    config = BaseConfig(NULL);
    config.PerClient = (NetOpLimits_t) { .Operations = 3, .Bytes = 300, .Descriptors = 2 };
    harness = NewHarness(config);
    harness->StartPends = true;
    a = Open(harness, 1, 10);
    b = Open(harness, 1, 11);
    c = Open(harness, 2, 12);
    Submit(harness, &a, Send(1, 100, 0));
    Submit(harness, &b, Send(2, 100, 2));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &b, Send(3, 50, 1)));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &a, Send(3, 101, 0)));
    Submit(harness, &a, Send(3, 50, 0));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &b, Send(4, 10, 0)));
    Submit(harness, &c, Send(9, 300, 2));
    CHECK(NetOpClientClose(harness->Engine, 1) == 2);
    CHECK_OK(NetOpEndpointClose(harness->Engine, &c));
    Drain(harness);
    FreeHarness(harness);

    // The whole engine. Ending an operation gives its bytes and descriptors
    // back at once, before its result is delivered.
    config = BaseConfig(NULL);
    config.MaxBytes = 1000;
    config.MaxDescriptors = 6;
    harness = NewHarness(config);
    harness->StartPends = true;
    a = Open(harness, 1, 10);
    c = Open(harness, 2, 12);
    Submit(harness, &a, Send(1, 600, 3));
    Submit(harness, &c, Send(2, 400, 3));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &a, Send(3, 1, 0)));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &c, Send(3, 1, 0)));
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 1000 && stats.LiveDescriptors == 6 && stats.Refused == 2);
    Drain(harness);
    CHECK_OK(NetOpComplete(harness->Engine, &harness->Pending[0].Ref, OS_EOK, 600));
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 400 && stats.LiveDescriptors == 3 && stats.LiveOperations == 2);
    Submit(harness, &a, Send(3, 600, 3));
    CHECK_OK(NetOpEndpointClose(harness->Engine, &a));
    CHECK_OK(NetOpEndpointClose(harness->Engine, &c));
    Drain(harness);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 0 && stats.LiveDescriptors == 0 && stats.LiveOperations == 0);
    FreeHarness(harness);
}

// With every operation record in use, ordinary submissions are refused, but
// cancel and close still make progress and every record comes back.
static void
TestCancelAndCloseWhenFull(void)
{
    NetOpConfig_t      config = BaseConfig(NULL);
    Harness_t*         harness;
    NetOpEndpointRef_t a;
    NetOpEndpointRef_t b;
    NetOpRef_t         refs[8];
    uint32_t           i;

    harness = NewHarness(config);
    a = Open(harness, 1, 10);
    b = Open(harness, 1, 11);

    // Four started and pending, two still queued, two more started.
    harness->StartPends = true;
    for (i = 0; i < 4; i++) {
        refs[i] = Submit(harness, &a, Send(i + 1, 10, 0));
    }
    Drain(harness);
    for (i = 4; i < 8; i++) {
        refs[i] = Submit(harness, &b, Send(i + 1, 10, 0));
    }
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &a, Send(100, 1, 0)));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &b, Send(101, 1, 0)));

    // Cancelling a queued operation ends it without calling Start.
    CHECK_OK(NetOpCancel(harness->Engine, &b, 5));
    CHECK(StateOf(harness, &refs[4]) == NET_OP_DONE);
    CHECK(harness->Started == 4);

    // Cancelling a pending operation runs its handler first.
    harness->CancelTransferred = 3;
    CHECK_OK(NetOpCancel(harness->Engine, &a, 1));
    CHECK_OK(NetOpCancel(harness->Engine, &a, 1));
    CHECK(StateOf(harness, &refs[0]) == NET_OP_PENDING);
    Drain(harness);
    CHECK(harness->CancelHandlerRuns == 1);
    CHECK(harness->Started == 7);
    CHECK_STATUS(OS_ENOENT, NetOpCancel(harness->Engine, &a, 999));

    // Closing ends the rest. Their completions are dropped, not delivered.
    CHECK_OK(NetOpEndpointClose(harness->Engine, &a));
    CHECK_OK(NetOpEndpointClose(harness->Engine, &b));
    Drain(harness);
    CHECK(harness->ReleasedCount == 2);
    CHECK(harness->Started == 7);
    for (i = 0; i < harness->CompletionCount; i++) {
        CHECK(harness->Completions[i].Status == OS_ECANCELLED);
    }
    CHECK(harness->CompletionCount == 2);
    CHECK(harness->Completions[0].RequestId == 5 && harness->Completions[0].Transferred == 0);
    CHECK(harness->Completions[1].RequestId == 1 && harness->Completions[1].Transferred == 3);

    FreeHarness(harness);
}

// A cancel that arrives while Start runs is applied when Start returns.
static void
TestCancelWhileStarting(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpRef_t         ref;

    harness->StartPends = true;
    harness->StartCancels = true;
    harness->StartCancelEndpoint = endpoint;
    ref = Submit(harness, &endpoint, Send(1, 10, 0));
    NetTestRunOne(&harness->Work, 0);
    CHECK(harness->Started == 1);
    CHECK(StateOf(harness, &ref) == NET_OP_PENDING);
    Drain(harness);
    CHECK(harness->CancelHandlerRuns == 1);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].Status == OS_ECANCELLED);
    CHECK_STATUS(OS_ENOENT, NetOpComplete(harness->Engine, &ref, OS_EOK, 0));

    // A cancel that loses against Start ending the operation changes nothing.
    harness->StartPends = false;
    harness->StartCancels = true;
    Submit(harness, &endpoint, Send(2, 10, 0));
    Drain(harness);
    CHECK(harness->CompletionCount == 2 && harness->Completions[1].Status == OS_EOK);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

static void
TestAsyncCancelWaitsForCompletion(void)
{
    NetOpConfig_t      config = BaseConfig(NULL);
    Harness_t*         harness;
    NetOpEndpointRef_t endpoint;
    NetOpStats_t       stats;
    NetOpRef_t         ref;

    config.MaxBytes = 10;
    harness = NewHarness(config);
    endpoint = Open(harness, 1, 10);
    harness->StartPends = true;
    harness->CancelResult = OS_EINPROGRESS;
    ref = Submit(harness, &endpoint, Send(1, 10, 2));
    Drain(harness);

    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 1));
    Drain(harness);
    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 1));
    CHECK(Drain(harness) == 0);
    CHECK(harness->CancelHandlerRuns == 1 && harness->CompletionCount == 0);
    CHECK(StateOf(harness, &ref) == NET_OP_PENDING);
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &endpoint, Send(2, 1, 0)));
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 10 && stats.LiveDescriptors == 2 && stats.LiveOperations == 1);

    CHECK_OK(NetOpComplete(harness->Engine, &ref, OS_EOK, 3));
    CHECK_STATUS(OS_ENOENT, NetOpComplete(harness->Engine, &ref, OS_EOK, 5));
    Drain(harness);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].Status == OS_ECANCELLED);
    CHECK(harness->Completions[0].Transferred == 3);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 0 && stats.LiveDescriptors == 0 && stats.LiveOperations == 0);

    // A completion recorded before the worker runs Cancel wins the race.
    ref = Submit(harness, &endpoint, Send(2, 10, 0));
    Drain(harness);
    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 2));
    CHECK_OK(NetOpComplete(harness->Engine, &ref, OS_EOK, 10));
    Drain(harness);
    CHECK(harness->CancelHandlerRuns == 1 && harness->CompletionCount == 2);
    CHECK(harness->Completions[1].Status == OS_EOK && harness->Completions[1].Transferred == 10);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

// The handlers get the time of the work item that runs them, so a protocol
// never reads a clock itself.
static void
TestHandlersGetTheTime(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);

    harness->StartPends = true;
    Submit(harness, &endpoint, Send(1, 10, 0));
    NetTestRunOne(&harness->Work, 1234);
    CHECK(harness->Started == 1 && harness->StartNow == 1234);

    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 1));
    NetTestRunOne(&harness->Work, 5678);
    CHECK(harness->CancelHandlerRuns == 1 && harness->CancelNow == 5678);
    CHECK(harness->CompletionCount == 0);
    Drain(harness);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].Status == OS_ECANCELLED);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

// A bind carries its local address and port to the handler, is charged no
// bytes and ends with a completion of its own type.
static void
TestBindRequest(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpRequest_t     request = { .Type = NET_OP_BIND, .RequestId = 3 };
    NetOpStats_t       stats;

    request.Data.Bind.Address = (NetAddress_t) { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 1 } };
    request.Data.Bind.Port = 0;
    Submit(harness, &endpoint, request);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveBytes == 0 && stats.LiveOperations == 1);

    Drain(harness);
    CHECK(harness->Started == 1 && harness->LastStarted.Request.Type == NET_OP_BIND);
    CHECK(harness->LastStarted.Request.Data.Bind.Address.Bytes[0] == 10);
    CHECK(harness->LastStarted.Request.Data.Bind.Address.Bytes[3] == 1);
    CHECK(harness->LastStarted.Request.Data.Bind.Port == 0);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].Type == NET_OP_BIND);
    CHECK(harness->Completions[0].RequestId == 3 && harness->Completions[0].Status == OS_EOK);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

static void
TestCompletionDuringCancel(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpRef_t         ref;

    harness->StartPends = true;
    harness->CompleteDuringCancel = true;
    harness->CancelTransferred = 4;
    ref = Submit(harness, &endpoint, Send(1, 10, 0));
    Drain(harness);
    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 1));
    Drain(harness);
    CHECK(harness->CancelHandlerRuns == 1 && harness->CompletionCount == 1);
    CHECK(harness->Completions[0].Status == OS_ECANCELLED && harness->Completions[0].Transferred == 4);
    CHECK_STATUS(OS_ENOENT, NetOpComplete(harness->Engine, &ref, OS_EOK, 0));

    // An invalid return cannot prove the protocol has released its resources.
    harness->CompleteDuringCancel = false;
    harness->CancelResult = OS_EUNKNOWN;
    ref = Submit(harness, &endpoint, Send(2, 10, 0));
    Drain(harness);
    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 2));
    Drain(harness);
    CHECK(StateOf(harness, &ref) == NET_OP_PENDING);
    CHECK(harness->CancelHandlerRuns == 2 && harness->CompletionCount == 1);
    CHECK_OK(NetOpComplete(harness->Engine, &ref, OS_EOK, 0));
    Drain(harness);
    CHECK(harness->CompletionCount == 2 && harness->Completions[1].Status == OS_ECANCELLED);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

static void
TestCloseDrainsAsyncCancellation(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpEndpointRef_t client = Open(harness, 2, 11);
    NetOpEndpointRef_t quiesce = Open(harness, 1, 12);
    NetOpRef_t         refs[3];
    uint32_t           i;

    harness->StartPends = true;
    harness->CancelResult = OS_EINPROGRESS;
    refs[0] = Submit(harness, &endpoint, Send(1, 10, 0));
    refs[1] = Submit(harness, &client, Send(2, 10, 0));
    refs[2] = Submit(harness, &quiesce, Send(3, 10, 0));
    Drain(harness);

    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 1));
    Drain(harness);
    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    CHECK(NetOpClientClose(harness->Engine, 2) == 1);
    NetOpQuiesce(harness->Engine);
    Drain(harness);
    CHECK(harness->CancelHandlerRuns == 3 && harness->ReleasedCount == 0);
    CHECK(!NetOpIsIdle(harness->Engine));
    CHECK_STATUS(OS_EBUSY, NetOpEngineDestroy(harness->Engine));

    for (i = 0; i < 3; i++) {
        CHECK_OK(NetOpComplete(harness->Engine, &refs[i], OS_ECANCELLED, 0));
        Drain(harness);
        CHECK(harness->ReleasedCount == i + 1 && harness->Released[i] == 10 + i);
    }
    CHECK(harness->CompletionCount == 0);
    FreeHarness(harness);
}

typedef struct CompletionProducer {
    NetOpEngine_t* Engine;
    NetOpRef_t     Ref;
} CompletionProducer_t;

static void*
CompleteOnProducer(void* context)
{
    CompletionProducer_t* producer = context;

    CHECK_OK(NetOpComplete(producer->Engine, &producer->Ref, OS_ECANCELLED, 0));
    return NULL;
}

static void
TestIdleWaitsForProducerWake(void)
{
    Harness_t*            harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t    endpoint = Open(harness, 1, 10);
    CompletionProducer_t producer = { .Engine = harness->Engine };
    WakePause_t           pause = { .Entered = false, .Resume = false };
    pthread_t             thread;

    harness->StartPends = true;
    harness->CancelResult = OS_EINPROGRESS;
    producer.Ref = Submit(harness, &endpoint, Send(1, 10, 0));
    Drain(harness);
    NetOpQuiesce(harness->Engine);
    Drain(harness);

    harness->WakePause = &pause;
    CHECK(pthread_create(&thread, NULL, CompleteOnProducer, &producer) == 0);
    while (!atomic_load(&pause.Entered)) {
        sched_yield();
    }
    Drain(harness);
    CHECK(harness->ReleasedCount == 1);
    CHECK(!NetTestHasWork(&harness->Work, 0));
    CHECK(!NetOpIsIdle(harness->Engine));
    CHECK_STATUS(OS_EBUSY, NetOpEngineDestroy(harness->Engine));

    atomic_store(&pause.Resume, true);
    CHECK(pthread_join(thread, NULL) == 0);
    FreeHarness(harness);
}

// An endpoint whose consumer is full is held back alone, and keeps its order.
static void
TestDeliveryBackpressure(void)
{
    NetOpConfig_t      config = BaseConfig(NULL);
    Harness_t*         harness;
    NetOpEndpointRef_t slow;
    NetOpEndpointRef_t fast;
    NetOpStats_t       stats;

    config.MaxOperations = 4;
    harness = NewHarness(config);
    slow = Open(harness, 1, 10);
    fast = Open(harness, 1, 11);
    harness->Full = true;
    harness->FullKey = 10;

    Submit(harness, &slow, Send(1, 10, 0));
    Submit(harness, &slow, Send(2, 10, 0));
    Submit(harness, &fast, Send(3, 10, 0));
    Drain(harness);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].RequestId == 3);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.DeliveryDeferred == 1 && stats.LiveOperations == 2);
    CHECK(!NetTestHasWork(&harness->Work, 0));

    // The held records keep counting against the table, so memory is bounded.
    Submit(harness, &fast, Send(4, 10, 0));
    Submit(harness, &fast, Send(5, 10, 0));
    CHECK_STATUS(OS_EBUSY, TrySubmit(harness, &fast, Send(6, 10, 0)));
    Drain(harness);
    CHECK(harness->CompletionCount == 3);

    harness->Full = false;
    CHECK(!NetTestHasWork(&harness->Work, 0));
    NetOpDeliverResume(harness->Engine, &slow);
    Drain(harness);
    CHECK(harness->CompletionCount == 5);
    CHECK(harness->Completions[3].RequestId == 1 && harness->Completions[4].RequestId == 2);

    // A closing endpoint is never held back, even when its consumer is full.
    harness->Full = true;
    Submit(harness, &slow, Send(7, 10, 0));
    Drain(harness);
    CHECK(harness->CompletionCount == 5);
    CHECK_OK(NetOpEndpointClose(harness->Engine, &slow));
    CHECK_OK(NetOpEndpointClose(harness->Engine, &fast));
    Drain(harness);
    CHECK(harness->ReleasedCount == 2);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.DeliveryDropped == 1);
    FreeHarness(harness);
}

static void
TestResumeDuringDelivery(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);

    harness->Full = true;
    harness->FullKey = 10;
    harness->ResumeDuringDelivery = true;
    harness->ResumeEndpoint = endpoint;
    Submit(harness, &endpoint, Send(1, 10, 0));
    Drain(harness);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].RequestId == 1);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

static void
TestClientCloseAndQuiesce(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t a = Open(harness, 1, 10);
    NetOpEndpointRef_t b = Open(harness, 1, 11);
    NetOpEndpointRef_t c = Open(harness, 2, 12);
    NetOpEndpointRef_t extra;

    harness->StartPends = true;
    Submit(harness, &a, Receive(1, 100));
    Submit(harness, &b, Receive(2, 100));
    Submit(harness, &c, Receive(3, 100));
    Drain(harness);

    CHECK(NetOpClientClose(harness->Engine, 1) == 2);
    CHECK(NetOpClientClose(harness->Engine, 1) == 0);
    CHECK(NetOpClientClose(harness->Engine, 99) == 0);
    Drain(harness);
    CHECK(harness->ReleasedCount == 2);
    CHECK(harness->CancelHandlerRuns == 0);
    CHECK(harness->CompletionCount == 0);

    // Quiescing refuses new endpoints and operations, and ends the rest.
    CHECK(!NetOpIsIdle(harness->Engine));
    NetOpQuiesce(harness->Engine);
    CHECK_STATUS(OS_ENOTCONNECTED, NetOpEndpointOpen(harness->Engine, 3, 13, &extra));
    CHECK_STATUS(OS_ENOTCONNECTED, TrySubmit(harness, &c, Receive(4, 10)));
    Drain(harness);
    CHECK(harness->ReleasedCount == 3);
    CHECK(NetOpIsIdle(harness->Engine));
    CHECK(harness->Released[2] == 12);
    FreeHarness(harness);
}

static void
TestTablesAndRetirement(void)
{
    NetOpConfig_t      config = BaseConfig(NULL);
    Harness_t*         harness;
    NetOpEndpointRef_t endpoints[4];
    NetOpEndpointRef_t extra;
    uint32_t           i;

    config.MaxEndpoints = 4;
    config.MaxClients = 2;
    harness = NewHarness(config);

    // Two clients fill the client table, and a third cannot join. A refused
    // open leaves nothing behind.
    endpoints[0] = Open(harness, 1, 10);
    endpoints[1] = Open(harness, 2, 11);
    CHECK_STATUS(OS_EBUSY, NetOpEndpointOpen(harness->Engine, 3, 12, &extra));
    endpoints[2] = Open(harness, 1, 12);
    endpoints[3] = Open(harness, 2, 13);
    CHECK_STATUS(OS_EBUSY, NetOpEndpointOpen(harness->Engine, 1, 14, &extra));
    CHECK_STATUS(OS_EINVALPARAMS, NetOpEndpointOpen(harness->Engine, 1, 14, NULL));

    for (i = 0; i < 4; i++) {
        CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoints[i]));
    }
    CHECK(!NetOpIsIdle(harness->Engine));
    CHECK_STATUS(OS_EBUSY, NetOpEngineDestroy(harness->Engine));
    Drain(harness);
    CHECK(harness->ReleasedCount == 4);

    // Slots come back with a new generation, and a stale reference finds nothing.
    extra = Open(harness, 3, 20);
    CHECK_STATUS(OS_ENOENT, NetOpEndpointClose(harness->Engine, &endpoints[0]));
    CHECK_STATUS(OS_ENOENT, TrySubmit(harness, &endpoints[0], Receive(1, 10)));
    CHECK_OK(NetOpEndpointClose(harness->Engine, &extra));
    Drain(harness);
    FreeHarness(harness);

    {
        NetOpConfig_t bad = BaseConfig(NULL);
        NetOpEngine_t* engine;
        bad.MaxOperations = 0;
        CHECK_STATUS(OS_EINVALPARAMS, NetOpEngineCreate(&bad, &engine));
        bad = BaseConfig(NULL);
        bad.Hooks.Deliver = NULL;
        CHECK_STATUS(OS_EINVALPARAMS, NetOpEngineCreate(&bad, &engine));
        bad = BaseConfig(NULL);
        bad.Hooks.Released = NULL;
        CHECK_STATUS(OS_EINVALPARAMS, NetOpEngineCreate(&bad, &engine));
    }
}

// NetOpEngineCreate makes eight allocations: the engine, the operation records
// with their three link arrays, the endpoint records with their link array,
// and the client records. Each of them is made to fail in turn. The create
// must report it and free what it had allocated, which the leak check of the
// sanitizer verifies when the test program exits.
#define ENGINE_ALLOCATIONS 8

static void
TestCreateFreesAfterFailedAllocation(void)
{
    Harness_t      hooks = { 0 };
    NetOpConfig_t  config = BaseConfig(&hooks);
    NetOpEngine_t* engine;
    uint32_t       failing;

    for (failing = 1; failing <= ENGINE_ALLOCATIONS; failing++) {
        engine = NULL;
        NetOpTestFailAllocation = failing;
        CHECK_STATUS(OS_EOOM, NetOpEngineCreate(&config, &engine));
        CHECK(NetOpTestFailAllocation == 0 && engine == NULL);
    }

    // One allocation later nothing is left to fail, so there are exactly eight.
    NetOpTestFailAllocation = ENGINE_ALLOCATIONS + 1;
    CHECK_OK(NetOpEngineCreate(&config, &engine));
    CHECK(NetOpTestFailAllocation == 1);
    NetOpTestFailAllocation = 0;
    CHECK(NetOpIsIdle(engine));
    CHECK_OK(NetOpEngineDestroy(engine));
}

// An open that is refused for a new client must not keep a client record. The
// endpoint table and the client table are filled one at a time, so each
// refusal has one cause.
static void
TestRefusedOpenTakesNoRecord(void)
{
    NetOpConfig_t      config = BaseConfig(NULL);
    Harness_t*         harness;
    NetOpEndpointRef_t endpoints[3];
    NetOpEndpointRef_t extra;
    NetOpStats_t       stats;

    config.MaxEndpoints = 3;
    config.MaxClients = 2;
    harness = NewHarness(config);

    // Client 1 takes every endpoint record, and one of the two client records.
    endpoints[0] = Open(harness, 1, 10);
    endpoints[1] = Open(harness, 1, 11);
    endpoints[2] = Open(harness, 1, 12);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveEndpoints == 3 && stats.Refused == 0);

    // The endpoint table is full. Clients 2 and 3 are new, and a client record
    // is free, but neither of them may keep it.
    CHECK_STATUS(OS_EBUSY, NetOpEndpointOpen(harness->Engine, 2, 13, &extra));
    CHECK_STATUS(OS_EBUSY, NetOpEndpointOpen(harness->Engine, 3, 14, &extra));
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveEndpoints == 3 && stats.Refused == 2);
    CHECK(NetOpClientClose(harness->Engine, 2) == 0);
    CHECK(NetOpClientClose(harness->Engine, 3) == 0);

    // A closed endpoint keeps its record, and is counted, until the worker
    // has released it.
    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoints[1]));
    CHECK_STATUS(OS_EBUSY, NetOpEndpointOpen(harness->Engine, 1, 15, &extra));
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveEndpoints == 3 && stats.Refused == 3);
    Drain(harness);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveEndpoints == 2 && harness->ReleasedCount == 1);

    // The second client record is still free, so client 4 gets it. It would be
    // gone if a refused open of client 2 or 3 had kept it.
    endpoints[1] = Open(harness, 4, 16);

    // Now the client table is full and the endpoint table has a free record.
    // A fifth client is refused, and client 1 can still open an endpoint.
    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoints[2]));
    Drain(harness);
    CHECK_STATUS(OS_EBUSY, NetOpEndpointOpen(harness->Engine, 5, 17, &extra));
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveEndpoints == 2 && stats.Refused == 4);
    endpoints[2] = Open(harness, 1, 18);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveEndpoints == 3 && stats.Refused == 4);

    CHECK(NetOpClientClose(harness->Engine, 1) == 2);
    CHECK(NetOpClientClose(harness->Engine, 4) == 1);
    Drain(harness);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveEndpoints == 0 && harness->ReleasedCount == 5);

    // Both client records were freed with the last endpoints, so two clients
    // that were never seen before find room.
    endpoints[0] = Open(harness, 6, 19);
    endpoints[1] = Open(harness, 7, 20);
    CHECK(NetOpClientClose(harness->Engine, 6) == 1);
    CHECK(NetOpClientClose(harness->Engine, 7) == 1);
    Drain(harness);
    FreeHarness(harness);
}

// The Wake hook runs when a call left work for the worker, and only then. A
// call that changed nothing must not wake it.
static void
TestWakeOnlyForNewWork(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpEndpointRef_t other = Open(harness, 2, 11);
    NetOpEndpointRef_t stale = { 3, 1 };
    NetOpRef_t         ref;

    // Opening an endpoint is no work for the worker.
    CHECK(harness->Wakes == 0);

    harness->StartPends = true;
    ref = Submit(harness, &endpoint, Send(1, 10, 0));
    CHECK(harness->Wakes == 1);
    CHECK_STATUS(OS_EINVALPARAMS, TrySubmit(harness, &endpoint, Send(1, 10, 0)));
    CHECK_STATUS(OS_ENOENT, TrySubmit(harness, &stale, Send(2, 10, 0)));
    CHECK(harness->Wakes == 1);

    // A result for a queued operation is refused, and a cancel for an unknown
    // request finds nothing.
    CHECK_STATUS(OS_EINVALPARAMS, NetOpComplete(harness->Engine, &ref, OS_EOK, 10));
    CHECK_STATUS(OS_ENOENT, NetOpCancel(harness->Engine, &endpoint, 99));
    CHECK_STATUS(OS_ENOENT, NetOpCancel(harness->Engine, &stale, 1));
    CHECK(harness->Wakes == 1);

    Drain(harness);
    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 1));
    CHECK(harness->Wakes == 2);
    Drain(harness);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].Status == OS_ECANCELLED);

    // The record is freed, so a late result is stale.
    CHECK_STATUS(OS_ENOENT, NetOpComplete(harness->Engine, &ref, OS_EOK, 10));
    CHECK(harness->Wakes == 2);

    ref = Submit(harness, &endpoint, Send(2, 10, 0));
    Drain(harness);
    CHECK(harness->Wakes == 3);
    CHECK_OK(NetOpComplete(harness->Engine, &ref, OS_EOK, 10));
    CHECK(harness->Wakes == 4);
    Drain(harness);

    // A resume wakes the worker for an endpoint that exists.
    NetOpDeliverResume(harness->Engine, &stale);
    CHECK(harness->Wakes == 4);
    NetOpDeliverResume(harness->Engine, &endpoint);
    CHECK(harness->Wakes == 5);

    // Closing wakes the worker once for each call that closed something.
    CHECK(NetOpClientClose(harness->Engine, 99) == 0);
    CHECK(harness->Wakes == 5);
    CHECK(NetOpClientClose(harness->Engine, 1) == 1);
    CHECK(harness->Wakes == 6);
    CHECK(NetOpClientClose(harness->Engine, 1) == 0);
    CHECK_STATUS(OS_ENOENT, NetOpEndpointClose(harness->Engine, &endpoint));
    CHECK_STATUS(OS_ENOENT, NetOpEndpointClose(harness->Engine, &stale));
    CHECK(harness->Wakes == 6);
    CHECK_OK(NetOpEndpointClose(harness->Engine, &other));
    CHECK(harness->Wakes == 7);
    Drain(harness);
    CHECK(harness->ReleasedCount == 2);

    NetOpQuiesce(harness->Engine);
    CHECK(harness->Wakes == 8);
    FreeHarness(harness);
}

/**
 * Threaded run. Submitter threads open endpoints, submit, cancel and close, and
 * a worker thread runs the engine and ends pending operations. Every accepted
 * operation must end exactly once, and every endpoint is released exactly once.
 */

#define THREADS      4
#define ENDPOINT_RUNS 200

typedef struct Stress {
    NetOpEngine_t* Engine;
    NetSchedulerSource_t Work;
    atomic_uint    Accepted;
    atomic_uint    Opened;
    atomic_uint    Released;
    atomic_uint    Done;
    // Operations the protocol side holds, as references.
    pthread_mutex_t PendingLock;
    NetOpRef_t     Pending[256];
    uint32_t       PendingCount;
} Stress_t;

static Stress_t g_stress;

static oserr_t
StressStart(
    void*                 context,
    uint64_t              now,
    const NetOperation_t* operation,
    uint32_t*             transferredOut)
{
    pthread_mutex_lock(&g_stress.PendingLock);
    if (operation->Request.RequestId % 3 == 0 || g_stress.PendingCount == 256) {
        pthread_mutex_unlock(&g_stress.PendingLock);
        *transferredOut = operation->Request.Type == NET_OP_SEND ? operation->Request.Data.Send.Length : 0;
        return OS_EOK;
    }
    g_stress.Pending[g_stress.PendingCount++] = operation->Ref;
    pthread_mutex_unlock(&g_stress.PendingLock);
    return OS_EINPROGRESS;
}

static oserr_t
StressCancel(
    void*                 context,
    uint64_t              now,
    const NetOperation_t* operation,
    uint32_t*             transferredOut)
{
    *transferredOut = 0;
    return OS_EOK;
}

static oserr_t
StressDeliver(
    void*                    context,
    const NetOpCompletion_t* completion)
{
    return completion->RequestId % 7 == 0 ? OS_EBUSY : OS_EOK;
}

static void
StressReleased(
    void*    context,
    uint64_t key)
{
    atomic_fetch_add(&g_stress.Released, 1);
}

static void*
StressWorker(
    void* argument)
{
    while (atomic_load(&g_stress.Done) < THREADS || NetTestHasWork(&g_stress.Work, 0) || !NetOpIsIdle(g_stress.Engine)) {
        NetOpRef_t ref = NET_OP_REF_INVALID;

        pthread_mutex_lock(&g_stress.PendingLock);
        if (g_stress.PendingCount != 0) {
            ref = g_stress.Pending[--g_stress.PendingCount];
        }
        pthread_mutex_unlock(&g_stress.PendingLock);
        if (NetOpRefIsValid(&ref)) {
            oserr_t status = NetOpComplete(g_stress.Engine, &ref, OS_EOK, 1);
            CHECK(status == OS_EOK || status == OS_ENOENT);
        }
        NetTestRunOne(&g_stress.Work, 0);
    }
    return NULL;
}

static void*
StressSubmitter(
    void* argument)
{
    uint64_t id = (uint64_t)(uintptr_t)argument * 100000;
    uint32_t run;
    uint32_t i;

    for (run = 0; run < ENDPOINT_RUNS; run++) {
        NetOpEndpointRef_t endpoint;
        oserr_t            status = NetOpEndpointOpen(g_stress.Engine, id, id + run, &endpoint);

        if (status != OS_EOK) {
            CHECK(status == OS_EBUSY);
            continue;
        }
        atomic_fetch_add(&g_stress.Opened, 1);
        for (i = 0; i < 6; i++) {
            NetOpRequest_t request = Send(++id, 10 + i, 1);
            NetOpRef_t     ref;

            status = NetOpSubmit(g_stress.Engine, &endpoint, &request, &ref);
            if (status == OS_EOK) {
                atomic_fetch_add(&g_stress.Accepted, 1);
                if (i % 2 == 0) {
                    status = NetOpCancel(g_stress.Engine, &endpoint, id);
                    CHECK(status == OS_EOK || status == OS_ENOENT);
                }
            } else {
                CHECK(status == OS_EBUSY);
            }
        }
        if (run % 5 == 0) {
            NetOpDeliverResume(g_stress.Engine, &endpoint);
        }
        CHECK_OK(NetOpEndpointClose(g_stress.Engine, &endpoint));
    }
    atomic_fetch_add(&g_stress.Done, 1);
    return NULL;
}

static void
TestThreads(void)
{
    NetOpConfig_t config = {
        .MaxOperations = 24, .MaxEndpoints = 8, .MaxClients = 8,
        .PerEndpoint = { .Operations = 4 },
        .Hooks = { .Deliver = StressDeliver, .Released = StressReleased }
    };
    pthread_t     submitters[THREADS];
    pthread_t     worker;
    NetOpStats_t  stats;
    uintptr_t     i;

    memset(&g_stress, 0, sizeof(g_stress));
    pthread_mutex_init(&g_stress.PendingLock, NULL);
    CHECK_OK(NetOpEngineCreate(&config, &g_stress.Engine));
    NetOpGetWorkSource(g_stress.Engine, &g_stress.Work);
    CHECK_OK(NetOpSetHandlers(g_stress.Engine, NET_OP_SEND, StressStart, StressCancel));

    CHECK(pthread_create(&worker, NULL, StressWorker, NULL) == 0);
    for (i = 0; i < THREADS; i++) {
        CHECK(pthread_create(&submitters[i], NULL, StressSubmitter, (void*)(i + 1)) == 0);
    }
    for (i = 0; i < THREADS; i++) {
        CHECK(pthread_join(submitters[i], NULL) == 0);
    }
    CHECK(pthread_join(worker, NULL) == 0);

    NetOpGetStats(g_stress.Engine, &stats);
    CHECK(stats.Accepted == atomic_load(&g_stress.Accepted));
    CHECK(stats.Completed == stats.Accepted);
    CHECK(stats.Delivered + stats.DeliveryDropped == stats.Accepted);
    CHECK(stats.LiveOperations == 0 && stats.LiveBytes == 0 && stats.LiveDescriptors == 0);
    CHECK(atomic_load(&g_stress.Released) == atomic_load(&g_stress.Opened));
    CHECK(stats.Accepted != 0);
    CHECK(stats.LiveEndpoints == 0);
    CHECK_OK(NetOpEngineDestroy(g_stress.Engine));
    pthread_mutex_destroy(&g_stress.PendingLock);
}
// A result that comes after a cancel was listed, and before the worker calls
// the Cancel handler, takes the operation off the cancel list. The handler is
// never called, and the result is delivered as the protocol gave it.
static void
TestCompletionLeavesCancelList(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpRef_t         ref;

    harness->StartPends = true;
    ref = Submit(harness, &endpoint, Send(1, 10, 0));
    Drain(harness);
    CHECK_OK(NetOpCancel(harness->Engine, &endpoint, 1));
    CHECK_OK(NetOpComplete(harness->Engine, &ref, OS_EOK, 7));

    Drain(harness);
    CHECK(harness->CancelHandlerRuns == 0);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].Status == OS_EOK);
    CHECK(harness->Completions[0].Transferred == 7);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

// The endpoint is closed while Deliver runs for its last completion. The
// completion was handed over, so it counts as delivered. Freeing its record
// must leave the endpoint on the closing list once, so one closing pass
// releases it, and only once.
static void
TestCloseDuringDelivery(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpEndpointRef_t next;
    NetOpStats_t       stats;

    Submit(harness, &endpoint, Send(1, 10, 0));
    NetTestRunOne(&harness->Work, 0);
    CHECK(harness->Started == 1 && harness->CompletionCount == 0);

    harness->CloseDuringDelivery = true;
    harness->CloseEndpoint = endpoint;
    NetTestRunOne(&harness->Work, 0);
    CHECK(!harness->CloseDuringDelivery && harness->CompletionCount == 1);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.Delivered == 1 && stats.LiveOperations == 0 && stats.LiveEndpoints == 1);
    CHECK(harness->ReleasedCount == 0);

    CHECK(Drain(harness) == 1);
    CHECK(harness->ReleasedCount == 1 && harness->Released[0] == 10);
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.LiveEndpoints == 0);

    // The slot is free again and its old reference is stale.
    next = Open(harness, 1, 11);
    CHECK(next.Slot == endpoint.Slot && next.Generation != endpoint.Generation);
    CHECK_STATUS(OS_ENOENT, NetOpEndpointClose(harness->Engine, &endpoint));
    CHECK_OK(NetOpEndpointClose(harness->Engine, &next));
    Drain(harness);
    CHECK(harness->ReleasedCount == 2 && harness->Released[1] == 11);
    FreeHarness(harness);
}

// A second result for an operation whose first result still waits for delivery
// is refused and counted as stale, and the first result is the one delivered.
// A reference that never named a record is a bad parameter and is not counted.
static void
TestResultForDoneOperationIsStale(void)
{
    Harness_t*         harness = NewHarness(BaseConfig(NULL));
    NetOpEndpointRef_t endpoint = Open(harness, 1, 10);
    NetOpRef_t         invalid = NET_OP_REF_INVALID;
    NetOpStats_t       stats;
    NetOpRef_t         ref;

    harness->StartPends = true;
    ref = Submit(harness, &endpoint, Send(1, 10, 0));
    Drain(harness);
    CHECK_OK(NetOpComplete(harness->Engine, &ref, OS_EOK, 4));
    CHECK(StateOf(harness, &ref) == NET_OP_DONE);

    CHECK_STATUS(OS_ENOENT, NetOpComplete(harness->Engine, &ref, OS_ETIMEOUT, 9));
    CHECK_STATUS(OS_EINVALPARAMS, NetOpComplete(harness->Engine, &invalid, OS_EOK, 0));
    NetOpGetStats(harness->Engine, &stats);
    CHECK(stats.StaleResults == 1 && stats.Completed == 1);

    Drain(harness);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].Status == OS_EOK);
    CHECK(harness->Completions[0].Transferred == 4);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    FreeHarness(harness);
}

// An engine created without Deliver/Released hooks refuses endpoints until
// NetOpSetHooks configures them, preserves its existing Wake hook, and refuses
// replacing hooks once set.
static void
TestDeferredHooks(void)
{
    Harness_t*         harness = calloc(1, sizeof(Harness_t));
    NetOpConfig_t      config = {
        .MaxOperations = 4, .MaxEndpoints = 2, .MaxClients = 2,
        .Hooks = { .Wake = HookWake, .WakeContext = harness }
    };
    NetOpHooks_t       hooks = { .Context = harness, .Deliver = HookDeliver, .Released = HookReleased };
    NetOpHooks_t       bad = hooks;
    NetOpEndpointRef_t endpoint;
    NetOpRef_t         ref;

    CHECK(harness != NULL);
    CHECK_OK(NetOpEngineCreate(&config, &harness->Engine));
    NetOpGetWorkSource(harness->Engine, &harness->Work);
    CHECK_OK(NetOpSetHandlers(harness->Engine, NET_OP_BIND, HandleStart, NULL));

    // Endpoints are refused until hooks are set.
    CHECK_STATUS(OS_ENOTCONNECTED, NetOpEndpointOpen(harness->Engine, 1, 10, &endpoint));
    CHECK_STATUS(OS_EINVALPARAMS, NetOpSetHooks(NULL, &hooks));
    CHECK_STATUS(OS_EINVALPARAMS, NetOpSetHooks(harness->Engine, NULL));
    bad.Deliver = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetOpSetHooks(harness->Engine, &bad));
    bad = hooks;
    bad.Released = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetOpSetHooks(harness->Engine, &bad));

    // Setting hooks once succeeds and preserves Wake; setting again is refused.
    CHECK_OK(NetOpSetHooks(harness->Engine, &hooks));
    CHECK_STATUS(OS_EBUSY, NetOpSetHooks(harness->Engine, &hooks));

    endpoint = Open(harness, 1, 10);
    ref = Submit(harness, &endpoint, Simple(NET_OP_BIND, 1));
    CHECK(NetOpRefIsValid(&ref));
    CHECK(harness->Wakes == 1);
    Drain(harness);
    CHECK(harness->CompletionCount == 1 && harness->Completions[0].Status == OS_EOK);

    CHECK_OK(NetOpEndpointClose(harness->Engine, &endpoint));
    Drain(harness);
    CHECK(harness->ReleasedCount == 1 && harness->Released[0] == 10);
    FreeHarness(harness);

    // An engine created with hooks refuses NetOpSetHooks.
    harness = NewHarness(BaseConfig(NULL));
    CHECK_STATUS(OS_EBUSY, NetOpSetHooks(harness->Engine, &hooks));
    FreeHarness(harness);
}

int
main(void)
{
    TestImmediateCompletion();
    TestDispatchedIsNotCompleted();
    TestSubmitRefusals();
    TestLimits();
    TestCancelAndCloseWhenFull();
    TestCancelWhileStarting();
    TestAsyncCancelWaitsForCompletion();
    TestHandlersGetTheTime();
    TestBindRequest();
    TestCompletionDuringCancel();
    TestCompletionLeavesCancelList();
    TestCloseDuringDelivery();
    TestResultForDoneOperationIsStale();
    TestCloseDrainsAsyncCancellation();
    TestIdleWaitsForProducerWake();
    TestDeliveryBackpressure();
    TestResumeDuringDelivery();
    TestClientCloseAndQuiesce();
    TestTablesAndRetirement();
    TestDeferredHooks();
    TestCreateFreesAfterFailedAllocation();
    TestRefusedOpenTakesNoRecord();
    TestWakeOnlyForNewWork();
    TestThreads();
    printf("operation_test: ok\n");
    return 0;
}
