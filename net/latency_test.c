/**
 * Host tests for the rule that decides when the worker of netd reports its
 * latency. The test keeps the last sample the same way as the worker loop does
 * and supplies the clock and the numbers.
 */

#include "net_test.h"
#include "base/util/nettime.h"
#include "runtime/latency.h"

#define BUDGET 50000ULL

// The clock starts well after zero, like the clock of a running system.
#define START (10 * NET_NANOSECONDS_PER_SECOND)

// Does what the worker does after a pass, and tells if it would report.
static bool
Check(
    NetworkLatencySample_t*       last,
    const NetworkLatencySample_t* current)
{
    bool worse;

    if (!NetworkLatencyCheckIsDue(last, current->Time)) {
        return false;
    }
    worse = NetworkLatencyIsWorse(last, current, BUDGET);
    *last = *current;
    return worse;
}

// Moves the time one second on, which is when the next check is due.
static bool
CheckNextSecond(
    NetworkLatencySample_t* last,
    NetworkLatencySample_t* current)
{
    current->Time += NET_NANOSECONDS_PER_SECOND;
    return Check(last, current);
}

static void
TestOverruns(void)
{
    NetworkLatencySample_t last = { 0 };
    NetworkLatencySample_t current = { .Time = START };
    uint64_t               overruns;
    uint32_t               reports = 0;

    // The longest pass stays the same, so only the count can cause a report.
    current.PassMax = BUDGET;
    CHECK(!Check(&last, &current));
    for (overruns = 1; overruns <= 1024; overruns++) {
        bool isPowerOfTwo = (overruns & (overruns - 1)) == 0;

        current.PassOverruns = overruns;
        CHECK(CheckNextSecond(&last, &current) == isPowerOfTwo);
        // The same count is not reported again.
        CHECK(!CheckNextSecond(&last, &current));
        reports += isPowerOfTwo ? 1 : 0;
    }
    CHECK(reports == 11);
}

static void
TestOverrunsThatSkipThePower(void)
{
    NetworkLatencySample_t last = { 0 };
    NetworkLatencySample_t current = { .Time = START };

    // Many passes can run between two checks, so the count can step over a power
    // of two. It is reported once, also when it steps over several.
    current.PassOverruns = 3;
    CHECK(Check(&last, &current));
    current.PassOverruns = 7;
    CHECK(CheckNextSecond(&last, &current));
    current.PassOverruns = 100;
    CHECK(CheckNextSecond(&last, &current));
    current.PassOverruns = 127;
    CHECK(!CheckNextSecond(&last, &current));
    current.PassOverruns = 129;
    CHECK(CheckNextSecond(&last, &current));

    // The largest counts do not break the rule.
    current.PassOverruns = 1ULL << 63;
    CHECK(CheckNextSecond(&last, &current));
    current.PassOverruns = UINT64_MAX;
    CHECK(!CheckNextSecond(&last, &current));
}

// Checks one of the longest times. value is the member of current that holds it.
static void
CheckWorstCase(
    NetworkLatencySample_t* last,
    NetworkLatencySample_t* current,
    uint64_t*               value)
{
    CHECK(!CheckNextSecond(last, current));

    // Up to the budget nothing is reported, although the value is the longest.
    *value = BUDGET - 1;
    CHECK(!CheckNextSecond(last, current));
    *value = BUDGET;
    CHECK(!CheckNextSecond(last, current));

    *value = BUDGET + 1;
    CHECK(CheckNextSecond(last, current));
    CHECK(!CheckNextSecond(last, current));
    *value = BUDGET + 2;
    CHECK(CheckNextSecond(last, current));
    CHECK(!CheckNextSecond(last, current));
}

static void
TestWorstCases(void)
{
    NetworkLatencySample_t last = { 0 };
    NetworkLatencySample_t current = { .Time = START };

    // Five overruns are behind the worker, and the sixth is no power of two.
    current.PassOverruns = 5;
    CHECK(Check(&last, &current));
    current.PassOverruns = 6;
    CheckWorstCase(&last, &current, &current.PassMax);
    CheckWorstCase(&last, &current, &current.LockWaitMax);
    CheckWorstCase(&last, &current, &current.TimerLateMax);
}

static void
TestOncePerSecond(void)
{
    NetworkLatencySample_t last = { 0 };
    NetworkLatencySample_t current = { .Time = START };

    current.PassMax = 2 * BUDGET;
    current.PassOverruns = 1;
    CHECK(Check(&last, &current));

    // Everything gets worse right after the report. It is held back until the
    // second is over, and is not lost.
    current.Time = START + 1;
    current.PassMax = 3 * BUDGET;
    current.LockWaitMax = 3 * BUDGET;
    current.TimerLateMax = 3 * BUDGET;
    current.PassOverruns = 2;
    CHECK(!Check(&last, &current));
    current.Time = START + NET_NANOSECONDS_PER_SECOND - 1;
    CHECK(!Check(&last, &current));
    current.Time = START + NET_NANOSECONDS_PER_SECOND;
    CHECK(Check(&last, &current));
}

static void
TestQuietSystem(void)
{
    NetworkLatencySample_t last = { 0 };
    NetworkLatencySample_t current = { .Time = START };
    uint32_t               i;

    // The longest times grow slowly and stay within the budget.
    CHECK(!Check(&last, &current));
    for (i = 1; i <= 1000; i++) {
        current.PassMax = i * (BUDGET / 1000);
        current.LockWaitMax = i * (BUDGET / 1000);
        current.TimerLateMax = i * (BUDGET / 1000);
        CHECK(!CheckNextSecond(&last, &current));
    }
}

int
main(void)
{
    TestOverruns();
    TestOverrunsThatSkipThePower();
    TestWorstCases();
    TestOncePerSecond();
    TestQuietSystem();
    puts("latency_test: ok");
    return 0;
}
