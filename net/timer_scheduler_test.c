/**
 * Host tests for the timer queue and the work scheduler. A fake clock drives
 * every step, so no test depends on real time.
 */

#include "net_test.h"
#include "base/util/timer.h"
#include "base/util/scheduler.h"

static NetTimerEvent_t
Event(
    uint32_t type,
    uint64_t target)
{
    NetTimerEvent_t event = { .Kind = type, .TargetId = target, .TargetGeneration = 1 };
    return event;
}

static void
TestOrderingAndCancellation(void)
{
    NetTimerQueue_t* queue;
    NetTimerRef_t    refs[8];
    NetTimerEvent_t  event;
    NetTimerEvent_t  value;

    CHECK_STATUS(OS_EINVALPARAMS, NetTimerQueueCreate(0, &queue));
    CHECK_OK(NetTimerQueueCreate(8, &queue));
    CHECK(NetTimerGetNextDeadline(queue) == NET_TIME_NONE);
    CHECK_STATUS(OS_ENOENT, NetTimerPopExpired(queue, UINT64_MAX, &event));

    event = Event(1, 10);
    CHECK_STATUS(OS_EINVALPARAMS, NetTimerSchedule(queue, NET_TIME_NONE, &event, &refs[0]));

    // Equal deadlines run in scheduling order.
    CHECK_OK(NetTimerSchedule(queue, 200, &(NetTimerEvent_t){ .Kind = 0, .TargetId = 1 }, &refs[0]));
    CHECK_OK(NetTimerSchedule(queue, 100, &(NetTimerEvent_t){ .Kind = 0, .TargetId = 2 }, &refs[1]));
    CHECK_OK(NetTimerSchedule(queue, 200, &(NetTimerEvent_t){ .Kind = 0, .TargetId = 3 }, &refs[2]));
    CHECK_OK(NetTimerSchedule(queue, 100, &(NetTimerEvent_t){ .Kind = 0, .TargetId = 4 }, &refs[3]));
    CHECK_OK(NetTimerSchedule(queue, 50, &(NetTimerEvent_t){ .Kind = 0, .TargetId = 5 }, &refs[4]));
    CHECK(NetTimerGetCount(queue) == 5);
    CHECK(NetTimerGetNextDeadline(queue) == 50);

    // Nothing runs before its deadline, and equal times count as due.
    CHECK_STATUS(OS_ENOENT, NetTimerPopExpired(queue, 49, &value));
    CHECK_OK(NetTimerPopExpired(queue, 50, &value));
    CHECK(value.TargetId == 5);
    CHECK_STATUS(OS_ENOENT, NetTimerPopExpired(queue, 99, &value));

    // A cancelled timer never fires, and its reference becomes stale.
    CHECK_OK(NetTimerCancel(queue, &refs[3]));
    CHECK_STATUS(OS_ENOENT, NetTimerCancel(queue, &refs[3]));
    CHECK_STATUS(OS_ENOENT, NetTimerUpdate(queue, &refs[3], 300));
    CHECK_OK(NetTimerPopExpired(queue, 1000, &value));
    CHECK(value.TargetId == 2);
    CHECK_OK(NetTimerPopExpired(queue, 1000, &value));
    CHECK(value.TargetId == 1);
    CHECK_OK(NetTimerPopExpired(queue, 1000, &value));
    CHECK(value.TargetId == 3);
    CHECK_STATUS(OS_ENOENT, NetTimerPopExpired(queue, 1000, &value));

    // Expired timers are stale too, and a reused record has a new generation.
    CHECK_STATUS(OS_ENOENT, NetTimerCancel(queue, &refs[0]));
    CHECK_OK(NetTimerSchedule(queue, 10, &event, &refs[5]));
    CHECK_STATUS(OS_ENOENT, NetTimerCancel(queue, &refs[1]));
    CHECK_OK(NetTimerCancel(queue, &refs[5]));
    NetTimerQueueDestroy(queue);
}

static void
TestUpdateLargeDeadlinesAndCapacity(void)
{
    NetTimerQueue_t* queue;
    NetTimerRef_t    refs[3];
    NetTimerRef_t    extra;
    NetTimerEvent_t  event = Event(7, 1);
    NetTimerEvent_t  value;
    uint32_t         i;

    CHECK_OK(NetTimerQueueCreate(3, &queue));
    CHECK_OK(NetTimerSchedule(queue, UINT64_MAX - 1, &event, &refs[0]));
    CHECK_OK(NetTimerSchedule(queue, 500, &event, &refs[1]));
    CHECK_OK(NetTimerSchedule(queue, 600, &event, &refs[2]));
    CHECK_STATUS(OS_EBUSY, NetTimerSchedule(queue, 1, &event, &extra));
    CHECK(NetTimerGetNextDeadline(queue) == 500);

    // Updating moves the entry in place, in both directions.
    CHECK_OK(NetTimerUpdate(queue, &refs[0], 10));
    CHECK(NetTimerGetNextDeadline(queue) == 10);
    CHECK_OK(NetTimerUpdate(queue, &refs[0], UINT64_MAX - 1));
    CHECK(NetTimerGetNextDeadline(queue) == 500);
    CHECK_STATUS(OS_EINVALPARAMS, NetTimerUpdate(queue, &refs[0], NET_TIME_NONE));
    CHECK(NetTimerGetCount(queue) == 3);

    // Repeated updates of one timer leave nothing behind.
    for (i = 0; i < 100000; i++) {
        CHECK_OK(NetTimerUpdate(queue, &refs[1], 500 + (i % 7)));
    }
    CHECK(NetTimerGetCount(queue) == 3);

    // The largest real deadline is valid and fires when time reaches it.
    CHECK_OK(NetTimerCancel(queue, &refs[1]));
    CHECK_OK(NetTimerCancel(queue, &refs[2]));
    CHECK_STATUS(OS_ENOENT, NetTimerPopExpired(queue, UINT64_MAX - 2, &value));
    CHECK_OK(NetTimerPopExpired(queue, UINT64_MAX - 1, &value));
    CHECK(value.Kind == 7);

    NetTimerQueueDestroy(queue);
}

static void
TestRescheduleAfterPop(void)
{
    NetTimerQueue_t* queue;
    NetTimerRef_t    ref;
    NetTimerEvent_t  event = Event(1, 42);
    NetTimerEvent_t  value;

    CHECK_OK(NetTimerQueueCreate(1, &queue));
    CHECK_OK(NetTimerSchedule(queue, 10, &event, &ref));
    CHECK_OK(NetTimerPopExpired(queue, 10, &value));

    // The handler of an expired timer schedules the same event again. It is
    // not due until the new deadline.
    CHECK_OK(NetTimerSchedule(queue, 20, &value, &ref));
    CHECK_STATUS(OS_ENOENT, NetTimerPopExpired(queue, 10, &value));
    CHECK_OK(NetTimerPopExpired(queue, 20, &value));
    CHECK(value.TargetId == 42);
    NetTimerQueueDestroy(queue);
}

// Compares the heap with a plain array that always picks the best entry.
static void
TestAgainstModel(void)
{
    enum { CAPACITY = 32 };
    typedef struct Model {
        bool          Used;
        uint64_t      Deadline;
        uint64_t      Order;
        uint64_t      Id;
        NetTimerRef_t Ref;
    } Model_t;

    NetTimerQueue_t* queue;
    Model_t          model[CAPACITY] = { { 0 } };
    uint64_t         state = 3;
    uint64_t         order = 0;
    uint64_t         nextId = 1;
    uint32_t         step;

    CHECK_OK(NetTimerQueueCreate(CAPACITY, &queue));
    for (step = 0; step < 20000; step++) {
        uint32_t operation = NetTestRandom(&state) % 4;
        uint32_t index = NetTestRandom(&state) % CAPACITY;

        if (operation == 0 && !model[index].Used) {
            NetTimerEvent_t event = { .TargetId = nextId };
            model[index].Deadline = NetTestRandom(&state) % 50;
            CHECK_OK(NetTimerSchedule(queue, model[index].Deadline, &event, &model[index].Ref));
            model[index].Used = true;
            model[index].Order = order++;
            model[index].Id = nextId++;
        } else if (operation == 1 && model[index].Used) {
            CHECK_OK(NetTimerCancel(queue, &model[index].Ref));
            model[index].Used = false;
        } else if (operation == 2 && model[index].Used) {
            model[index].Deadline = NetTestRandom(&state) % 50;
            CHECK_OK(NetTimerUpdate(queue, &model[index].Ref, model[index].Deadline));
            model[index].Order = order++;
        } else if (operation == 3) {
            uint64_t        now = NetTestRandom(&state) % 60;
            NetTimerEvent_t popped;
            int             best = -1;
            uint32_t        i;

            for (i = 0; i < CAPACITY; i++) {
                if (model[i].Used && model[i].Deadline <= now &&
                    (best < 0 || model[i].Deadline < model[best].Deadline ||
                     (model[i].Deadline == model[best].Deadline && model[i].Order < model[best].Order))) {
                    best = (int)i;
                }
            }
            if (best < 0) {
                CHECK_STATUS(OS_ENOENT, NetTimerPopExpired(queue, now, &popped));
            } else {
                CHECK_OK(NetTimerPopExpired(queue, now, &popped));
                CHECK(popped.TargetId == model[best].Id);
                model[best].Used = false;
            }
        }
    }
    NetTimerQueueDestroy(queue);
}

// The sources of the test worker, in the order they run. The scheduler knows
// none of them. The timer is the one whose deadline ends a pass.
enum {
    WORK_STORAGE_RETURN = 0,
    WORK_TX_RESULT,
    WORK_LIFECYCLE,
    WORK_COMMAND,
    WORK_MODULE,
    WORK_INGRESS,
    WORK_OUTPUT,
    WORK_EGRESS,
    WORK_TIMER,
    WORK_COUNT
};

typedef struct FakeWork {
    uint64_t Now;
    // How often the scheduler read the clock, and the time it got last.
    uint32_t ClockReads;
    uint64_t LastRead;
    // Items waiting for each class, and the order items ran in.
    uint32_t Pending[WORK_COUNT];
    int      Log[256];
    uint32_t LogCount;
    // Time that one item takes.
    uint64_t Cost;
    uint64_t Deadline[WORK_COUNT];
    // Items that a class adds to itself when it runs, like an immediate timer.
    bool     Refill[WORK_COUNT];
} FakeWork_t;

typedef struct FakeSource {
    FakeWork_t* Work;
    int         Class;
} FakeSource_t;

static uint64_t
FakeNow(
    void* context)
{
    FakeWork_t* work = context;

    work->ClockReads++;
    work->LastRead = work->Now;
    return work->Now;
}

static bool
FakeHasWork(
    void*    context,
    uint64_t now)
{
    FakeSource_t* source = context;

    // Every callback gets the last time that the scheduler read.
    CHECK(now == source->Work->LastRead);
    return source->Work->Pending[source->Class] != 0;
}

static void
FakeRunOne(
    void*    context,
    uint64_t now)
{
    FakeSource_t* source = context;
    FakeWork_t*   work = source->Work;

    CHECK(now == work->LastRead);
    CHECK(work->Pending[source->Class] != 0);
    if (!work->Refill[source->Class]) {
        work->Pending[source->Class]--;
    }
    work->Log[work->LogCount++ % 256] = source->Class;
    work->Now += work->Cost;
}

static uint64_t
FakeDeadline(
    void* context)
{
    FakeSource_t* source = context;
    return source->Work->Deadline[source->Class];
}

static void
SetupScheduler(
    NetScheduler_t* scheduler,
    FakeWork_t*     work,
    FakeSource_t*   sources,
    uint32_t        quota,
    uint32_t        maxItems,
    uint64_t        maxNanoseconds)
{
    NetSchedulerConfig_t config = { 0 };
    int                  c;

    for (c = 0; c < WORK_COUNT; c++) {
        sources[c].Work = work;
        sources[c].Class = c;
        config.Sources[c].Context = &sources[c];
        config.Sources[c].HasWork = FakeHasWork;
        config.Sources[c].RunOne = FakeRunOne;
        config.Sources[c].NextDeadline = FakeDeadline;
        config.Sources[c].Quota = quota;
        work->Deadline[c] = NET_TIME_NONE;
    }
    config.SourceCount = WORK_COUNT;
    config.Sources[WORK_TIMER].DeadlineEndsPass = true;
    config.ClockContext = work;
    config.Now = FakeNow;
    config.MaxItems = maxItems;
    config.MaxPassNanoseconds = maxNanoseconds;
    CHECK_OK(NetSchedulerInit(scheduler, &config));
}

static void
TestWorkConfigValidation(void)
{
    NetScheduler_t       scheduler;
    NetSchedulerConfig_t config = { 0 };
    FakeWork_t           work = { 0 };
    FakeSource_t         source = { &work, 0 };

    CHECK_STATUS(OS_EINVALPARAMS, NetSchedulerInit(&scheduler, &config));
    config.Now = FakeNow;
    CHECK_STATUS(OS_EINVALPARAMS, NetSchedulerInit(&scheduler, &config));
    config.MaxItems = 1;
    config.MaxPassNanoseconds = 1;
    CHECK_OK(NetSchedulerInit(&scheduler, &config));

    config.SourceCount = 1;
    config.Sources[0].HasWork = FakeHasWork;
    config.Sources[0].Context = &source;
    CHECK_STATUS(OS_EINVALPARAMS, NetSchedulerInit(&scheduler, &config));
    config.Sources[0].RunOne = FakeRunOne;
    CHECK_STATUS(OS_EINVALPARAMS, NetSchedulerInit(&scheduler, &config));
    config.Sources[0].Quota = 1;
    CHECK_OK(NetSchedulerInit(&scheduler, &config));

    // Entries past SourceCount are not looked at, and the count has a limit.
    config.Sources[1].HasWork = FakeHasWork;
    CHECK_OK(NetSchedulerInit(&scheduler, &config));
    config.SourceCount = NET_SCHEDULER_MAX_SOURCES + 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetSchedulerInit(&scheduler, &config));

    // A source can only end the pass at its deadline if it reports one.
    config.SourceCount = 1;
    config.Sources[0].DeadlineEndsPass = true;
    CHECK_STATUS(OS_EINVALPARAMS, NetSchedulerInit(&scheduler, &config));
    config.Sources[0].NextDeadline = FakeDeadline;
    CHECK_OK(NetSchedulerInit(&scheduler, &config));
}

static void
TestPassOrderAndQuotas(void)
{
    NetScheduler_t           scheduler;
    NetSchedulerPassResult_t result;
    FakeWork_t               work = { .Cost = 1 };
    FakeSource_t             sources[WORK_COUNT];
    uint32_t                 i;

    SetupScheduler(&scheduler, &work, sources, 2, 100, 1000);
    work.Pending[WORK_INGRESS] = 5;
    work.Pending[WORK_EGRESS] = 5;
    work.Pending[WORK_TIMER] = 1;
    work.Pending[WORK_TX_RESULT] = 3;
    work.Pending[WORK_STORAGE_RETURN] = 1;

    NetSchedulerRunPass(&scheduler, &result);

    // Every round runs one item of each ready class in class order, so returns
    // and results come before receive, transmit and timers in each round.
    CHECK(work.Log[0] == WORK_STORAGE_RETURN);
    CHECK(work.Log[1] == WORK_TX_RESULT);
    CHECK(work.Log[2] == WORK_INGRESS);
    CHECK(work.Log[3] == WORK_EGRESS);
    CHECK(work.Log[4] == WORK_TIMER);
    CHECK(work.Log[5] == WORK_TX_RESULT);
    CHECK(work.Log[6] == WORK_INGRESS);
    CHECK(work.Log[7] == WORK_EGRESS);

    // The quota of two stops each class, and the rest waits for the next pass.
    CHECK(result.Items[WORK_TX_RESULT] == 2 && work.Pending[WORK_TX_RESULT] == 1);
    CHECK(result.Items[WORK_INGRESS] == 2 && result.Items[WORK_EGRESS] == 2);
    CHECK(result.TotalItems == 8);
    CHECK(result.MoreWork);

    // The next passes finish the rest, and the last one reports no more work.
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.MoreWork);
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(!result.MoreWork);
    for (i = 0; i < WORK_COUNT; i++) {
        CHECK(work.Pending[i] == 0);
    }
}

static void
TestPassBudgets(void)
{
    NetScheduler_t           scheduler;
    NetSchedulerPassResult_t result;
    FakeWork_t               work = { .Cost = 10 };
    FakeSource_t             sources[WORK_COUNT];

    // The item limit stops the interleaving, but every ready class still runs
    // once per pass, so none can be starved.
    SetupScheduler(&scheduler, &work, sources, 100, 1, 1000000);
    work.Pending[WORK_INGRESS] = 50;
    work.Pending[WORK_EGRESS] = 50;
    work.Pending[WORK_TIMER] = 50;
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.Items[WORK_INGRESS] == 1);
    CHECK(result.Items[WORK_EGRESS] == 1);
    CHECK(result.Items[WORK_TIMER] == 1);
    CHECK(result.MoreWork);

    // The time budget does the same. One item costs 10, the budget is 25.
    work.Pending[WORK_INGRESS] = 50;
    work.Pending[WORK_EGRESS] = 50;
    work.Pending[WORK_TIMER] = 50;
    SetupScheduler(&scheduler, &work, sources, 100, 1000, 25);
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.TotalItems >= 3 && result.TotalItems <= 5);
    CHECK(result.Items[WORK_INGRESS] >= 1 && result.Items[WORK_EGRESS] >= 1 && result.Items[WORK_TIMER] >= 1);

    // A timer that comes due soon shortens the pass.
    SetupScheduler(&scheduler, &work, sources, 100, 1000, 1000);
    work.Pending[WORK_INGRESS] = 50;
    work.Pending[WORK_EGRESS] = 0;
    work.Pending[WORK_TIMER] = 0;
    work.Deadline[WORK_TIMER] = work.Now + 15;
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.Items[WORK_INGRESS] == 2);

    // The deadline of any other source does not, since only the timer asked
    // for it. The pass runs to its item limit.
    SetupScheduler(&scheduler, &work, sources, 100, 7, 1000);
    work.Pending[WORK_INGRESS] = 50;
    work.Deadline[WORK_EGRESS] = work.Now + 15;
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.Items[WORK_INGRESS] == 7);
}

// The limits of a pass cover the whole pass and never only a part of it. With every
// class flooded and a cost of 10 per item, a pass of 32 items or 50 time units
// must not run all the quotas to their end before it reaches the last class.
static void
TestPassIsBoundedByItsBudget(void)
{
    NetScheduler_t           scheduler;
    NetSchedulerPassResult_t result;
    FakeWork_t               work = { .Cost = 10 };
    FakeSource_t             sources[WORK_COUNT];
    uint64_t                 start;
    uint32_t                 c;

    SetupScheduler(&scheduler, &work, sources, 32, 32, 50);
    for (c = 0; c < WORK_COUNT; c++) {
        work.Pending[c] = 1000;
    }
    start = work.Now;
    NetSchedulerRunPass(&scheduler, &result);

    // Round zero is one item per class. Nothing is added after the time ran out.
    CHECK(result.TotalItems == WORK_COUNT);
    CHECK(work.Now - start == WORK_COUNT * 10);
    for (c = 0; c < WORK_COUNT; c++) {
        CHECK(result.Items[c] == 1);
    }
    // The class that comes last, the timers, was served within the pass.
    CHECK(work.Log[WORK_COUNT - 1] == WORK_TIMER);
    CHECK(result.MoreWork);
}

// The clock is read once per round. The number of sources, the number of items
// and the check for more work at the end do not add reads.
static void
TestClockIsReadOncePerRound(void)
{
    NetScheduler_t           scheduler;
    NetSchedulerPassResult_t result;
    FakeWork_t               work = { .Cost = 1 };
    FakeSource_t             sources[WORK_COUNT];
    uint32_t                 c;

    // A pass without work ends after its first round.
    SetupScheduler(&scheduler, &work, sources, 100, 100, 1000);
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.TotalItems == 0 && !result.MoreWork);
    CHECK(work.ClockReads == 1);

    // One item makes a second round, which finds nothing.
    work.ClockReads = 0;
    work.Pending[WORK_INGRESS] = 1;
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.TotalItems == 1 && !result.MoreWork);
    CHECK(work.ClockReads == 2);

    // Every source is ready in three rounds, and the fourth finds nothing.
    work.ClockReads = 0;
    for (c = 0; c < WORK_COUNT; c++) {
        work.Pending[c] = 3;
    }
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.TotalItems == 3 * WORK_COUNT && !result.MoreWork);
    CHECK(work.ClockReads == 4);

    // The first round uses up the item limit, so no other round starts and the
    // clock is not read for one.
    SetupScheduler(&scheduler, &work, sources, 100, WORK_COUNT, 1000);
    work.ClockReads = 0;
    for (c = 0; c < WORK_COUNT; c++) {
        work.Pending[c] = 3;
    }
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.TotalItems == WORK_COUNT && result.MoreWork);
    CHECK(work.ClockReads == 1);

    // The item limit is still checked before every item, so it can stop a
    // round after its second item.
    SetupScheduler(&scheduler, &work, sources, 100, WORK_COUNT + 2, 1000);
    work.ClockReads = 0;
    for (c = 0; c < WORK_COUNT; c++) {
        work.Pending[c] = 3;
    }
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.TotalItems == WORK_COUNT + 2 && result.MoreWork);
    CHECK(work.ClockReads == 2);
}

// The time budget is checked between rounds and never within one. One item
// costs 10 in every case, and all classes are ready.
static void
TestTimeBudgetIsCheckedBetweenRounds(void)
{
    NetScheduler_t           scheduler;
    NetSchedulerPassResult_t result;
    FakeWork_t               work = { .Cost = 10 };
    FakeSource_t             sources[WORK_COUNT];
    uint32_t                 c;

    // The budget runs out at the first item of the second round. That round
    // still serves every class, and there is no third round.
    SetupScheduler(&scheduler, &work, sources, 100, 1000, WORK_COUNT * 10 + 5);
    for (c = 0; c < WORK_COUNT; c++) {
        work.Pending[c] = 50;
    }
    NetSchedulerRunPass(&scheduler, &result);
    for (c = 0; c < WORK_COUNT; c++) {
        CHECK(result.Items[c] == 2);
    }
    CHECK(result.MoreWork);
    // The third read is the one that finds the budget used up.
    CHECK(work.ClockReads == 3);

    // A budget that ends exactly when a round ends allows no further round.
    SetupScheduler(&scheduler, &work, sources, 100, 1000, WORK_COUNT * 10);
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.TotalItems == WORK_COUNT);

    // The first item of round zero uses up the whole budget. Every class is
    // still served once.
    SetupScheduler(&scheduler, &work, sources, 100, 1000, 1);
    NetSchedulerRunPass(&scheduler, &result);
    for (c = 0; c < WORK_COUNT; c++) {
        CHECK(result.Items[c] == 1);
    }
    CHECK(result.MoreWork);

    // A timer that comes due during the second round ends the pass after that
    // round, long before the budget does.
    SetupScheduler(&scheduler, &work, sources, 100, 1000, 100000);
    work.Pending[WORK_TIMER] = 0;
    work.Deadline[WORK_TIMER] = work.Now + (WORK_COUNT - 1) * 10 + 5;
    NetSchedulerRunPass(&scheduler, &result);
    for (c = 0; c < WORK_COUNT; c++) {
        CHECK(result.Items[c] == (c == WORK_TIMER ? 0 : 2));
    }
    CHECK(result.MoreWork);
}

static void
TestImmediateTimersAreBounded(void)
{
    NetScheduler_t           scheduler;
    NetSchedulerPassResult_t result;
    FakeWork_t               work = { .Cost = 0 };
    FakeSource_t             sources[WORK_COUNT];

    // A timer class that always has more work, because every timer schedules
    // another one that is due at once, still ends the pass at its quota.
    SetupScheduler(&scheduler, &work, sources, 4, 1000, 1000000);
    work.Pending[WORK_TIMER] = 1;
    work.Refill[WORK_TIMER] = true;
    work.Pending[WORK_INGRESS] = 3;
    NetSchedulerRunPass(&scheduler, &result);
    CHECK(result.Items[WORK_TIMER] == 4);
    CHECK(result.Items[WORK_INGRESS] == 3);
    CHECK(result.MoreWork);
}

static void
TestNextDeadline(void)
{
    NetScheduler_t scheduler;
    FakeWork_t     work = { .Cost = 1 };
    FakeSource_t   sources[WORK_COUNT];

    SetupScheduler(&scheduler, &work, sources, 1, 1, 1);
    CHECK(NetSchedulerGetNextDeadline(&scheduler) == NET_TIME_NONE);
    work.Deadline[WORK_EGRESS] = 900;
    work.Deadline[WORK_TIMER] = 500;
    CHECK(NetSchedulerGetNextDeadline(&scheduler) == 500);
}

int
main(void)
{
    TestOrderingAndCancellation();
    TestUpdateLargeDeadlinesAndCapacity();
    TestRescheduleAfterPop();
    TestAgainstModel();
    TestWorkConfigValidation();
    TestPassOrderAndQuotas();
    TestPassBudgets();
    TestPassIsBoundedByItsBudget();
    TestClockIsReadOncePerRound();
    TestTimeBudgetIsCheckedBetweenRounds();
    TestImmediateTimersAreBounded();
    TestNextDeadline();
    printf("timer_scheduler_test: ok\n");
    return 0;
}
