/**
 * Host tests for the neighbor cache alone. The protocol is a request function
 * that records each call, the timer queue is the real one, and the clock is
 * set by the test. The output engine is replaced by a function of the same
 * name that counts the notifications, so the test links no output engine.
 */

#include "net_test.h"
#include "routing/output/neighbor.h"

#define SECOND 1000000000ULL
#define MODULE 7

#define MAX_NEIGHBORS 4
#define MAX_REQUESTS  3

static const uint8_t g_linkA[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 0xA };
static const uint8_t g_linkB[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 0xB };
static const NetInterfaceRef_t g_ifA = { .Slot = 0, .Generation = 1 };
static const NetInterfaceRef_t g_ifB = { .Slot = 1, .Generation = 1 };

// The output engine the cache is set up with. It is never dereferenced.
static uint8_t g_outputStandIn;
#define OUTPUT ((NetOutput_t*)&g_outputStandIn)

// What the replacement of the output engine was told.
static uint32_t          g_notifications;
static NetInterfaceRef_t g_lastNotified;

void
NetOutputNeighborChanged(
    NetOutput_t*             output,
    const NetInterfaceRef_t* interfaceRef)
{
    CHECK(output == OUTPUT && interfaceRef != NULL);
    g_notifications++;
    g_lastNotified = *interfaceRef;
}

typedef struct Fixture {
    NetTimerQueue_t*    Timers;
    NetNeighborCache_t* Cache;
    uint64_t            Now;
    // The requests the cache asked for, the last one, and what the next
    // request returns.
    uint32_t            Requests;
    NetInterfaceRef_t   LastInterface;
    NetAddress_t        LastAddress;
    oserr_t             RequestResult;
} Fixture_t;

static oserr_t
SendRequest(
    void*                    context,
    uint64_t                 now,
    const NetInterfaceRef_t* interfaceRef,
    const NetAddress_t*      address)
{
    Fixture_t* fixture = context;

    CHECK(now == fixture->Now);
    fixture->Requests++;
    fixture->LastInterface = *interfaceRef;
    fixture->LastAddress = *address;
    return fixture->RequestResult;
}

static NetAddress_t
Address(
    uint8_t host)
{
    NetAddress_t address;

    NetAddressFromIpv4((uint8_t[4]) { 10, 0, 0, host }, &address);
    return address;
}

static NetNeighborCacheSetup_t
DefaultSetup(
    Fixture_t* fixture)
{
    return (NetNeighborCacheSetup_t) {
        .Config = {
            .MaxNeighbors = MAX_NEIGHBORS,
            .MaxRequests = MAX_REQUESTS,
            .RetryNanoseconds = SECOND,
            .ReachableNanoseconds = 60 * SECOND,
            .UnreachableNanoseconds = 3 * SECOND
        },
        .Timers = fixture->Timers,
        .Output = OUTPUT,
        .SendRequest = SendRequest,
        .Context = fixture
    };
}

static void
StartWithTimers(
    Fixture_t* fixture,
    uint32_t   timerCapacity)
{
    NetNeighborCacheSetup_t setup;

    memset(fixture, 0, sizeof(*fixture));
    g_notifications = 0;
    memset(&g_lastNotified, 0, sizeof(g_lastNotified));
    fixture->Now = 1000 * SECOND;
    CHECK_OK(NetTimerQueueCreate(timerCapacity, &fixture->Timers));
    setup = DefaultSetup(fixture);
    CHECK_OK(NetNeighborCacheCreate(&setup, &fixture->Cache));
    NetNeighborCacheSetModule(fixture->Cache, MODULE);
}

static void
Start(
    Fixture_t* fixture)
{
    StartWithTimers(fixture, 16);
}

// Every entry has one timer, and nothing else uses the queue.
static void
CheckTimers(
    Fixture_t* fixture)
{
    CHECK(NetTimerGetCount(fixture->Timers) == NetNeighborCacheGetCount(fixture->Cache));
}

static void
Stop(
    Fixture_t* fixture)
{
    NetNeighborCacheFlushAll(fixture->Cache);
    CHECK(NetNeighborCacheGetCount(fixture->Cache) == 0);
    CHECK(NetTimerGetCount(fixture->Timers) == 0);
    NetNeighborCacheDestroy(fixture->Cache);
    NetTimerQueueDestroy(fixture->Timers);
}

// Moves the clock and hands every expired timer to the cache, the way the
// stack hands them to the module that holds the cache.
static void
Advance(
    Fixture_t* fixture,
    uint64_t   delta)
{
    NetTimerEvent_t event;

    fixture->Now += delta;
    while (NetTimerPopExpired(fixture->Timers, fixture->Now, &event) == OS_EOK) {
        CHECK(event.Module == MODULE);
        NetNeighborCacheOnTimer(fixture->Cache, fixture->Now, &event);
    }
}

// Moves the clock one second at a time, so that every retry that a timer
// schedules on the way also runs.
static void
AdvanceSeconds(
    Fixture_t* fixture,
    uint32_t   seconds)
{
    uint32_t i;

    for (i = 0; i < seconds; i++) {
        Advance(fixture, SECOND);
    }
}

static oserr_t
Resolve(
    Fixture_t*               fixture,
    const NetInterfaceRef_t* interfaceRef,
    uint8_t                  host,
    NetNeighbor_t*           neighborOut)
{
    NetAddress_t address = Address(host);

    memset(neighborOut, 0, sizeof(*neighborOut));
    return NetNeighborCacheResolve(fixture->Cache, fixture->Now, interfaceRef, &address, neighborOut);
}

static void
Learn(
    Fixture_t*               fixture,
    const NetInterfaceRef_t* interfaceRef,
    uint8_t                  host,
    const uint8_t*           link,
    bool                     mayAdd)
{
    NetAddress_t address = Address(host);

    NetNeighborCacheLearn(fixture->Cache, fixture->Now, interfaceRef, &address, link, mayAdd);
}

static NetNeighborStats_t
Stats(
    Fixture_t* fixture)
{
    NetNeighborStats_t stats;

    NetNeighborCacheGetStats(fixture->Cache, &stats);
    return stats;
}

// A miss sends one request. Nobody answers, so the request goes out again each
// second until the limit, and then the address is unreachable for a while.
static void
TestMissRetriesAndGivesUp(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;
    NetAddress_t  expected = Address(2);
    uint32_t      i;

    Start(&fixture);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(fixture.Requests == 1 && NetNeighborCacheGetCount(fixture.Cache) == 1);
    CHECK(NetInterfaceRefEquals(&fixture.LastInterface, &g_ifA));
    CHECK(NetAddressEquals(&fixture.LastAddress, &expected));
    CheckTimers(&fixture);

    // A second packet for the same address waits for the same request.
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(fixture.Requests == 1);

    // Just before the retry time nothing happens.
    Advance(&fixture, SECOND - 1);
    CHECK(fixture.Requests == 1);
    Advance(&fixture, 1);
    CHECK(fixture.Requests == 2);
    for (i = 3; i <= MAX_REQUESTS; i++) {
        Advance(&fixture, SECOND);
        CHECK(fixture.Requests == i);
    }
    CHECK(g_notifications == 0 && Stats(&fixture).Unanswered == 0);

    // One more retry time and the cache gives up, without another request.
    Advance(&fixture, SECOND);
    CHECK(fixture.Requests == MAX_REQUESTS);
    CHECK(Stats(&fixture).Unanswered == 1);
    CHECK(g_notifications == 1 && NetInterfaceRefEquals(&g_lastNotified, &g_ifA));
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 1);
    CheckTimers(&fixture);

    // While the address is unreachable a packet fails at once.
    CHECK_STATUS(OS_EHOSTUNREACHABLE, Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(fixture.Requests == MAX_REQUESTS);

    // After the unreachable time the entry is gone, and the address may be
    // asked for again. Its removal is not reported.
    Advance(&fixture, 3 * SECOND - 1);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 1);
    Advance(&fixture, 1);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0 && g_notifications == 1);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(fixture.Requests == MAX_REQUESTS + 1);
    Stop(&fixture);
}

// A learned address is reachable. The output engine is told once when an
// entry becomes reachable and again when its link address changes.
static void
TestLearn(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;
    uint64_t      generation;

    Start(&fixture);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));

    // An entry that exists is brought up to date even if it may not be added.
    Learn(&fixture, &g_ifA, 2, g_linkA, false);
    CHECK(g_notifications == 1 && NetInterfaceRefEquals(&g_lastNotified, &g_ifA));
    CHECK(Stats(&fixture).Resolved == 1);
    CHECK_OK(Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(memcmp(neighbor.LinkAddress, g_linkA, NET_MAC_SIZE) == 0 && neighbor.Generation != 0);
    generation = neighbor.Generation;
    CheckTimers(&fixture);

    // The same link address again is not news.
    Learn(&fixture, &g_ifA, 2, g_linkA, false);
    CHECK(g_notifications == 1 && Stats(&fixture).Resolved == 1);

    // A new link address is.
    Learn(&fixture, &g_ifA, 2, g_linkB, false);
    CHECK(g_notifications == 2 && Stats(&fixture).Resolved == 1);
    CHECK_OK(Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(memcmp(neighbor.LinkAddress, g_linkB, NET_MAC_SIZE) == 0 && neighbor.Generation != generation);

    // An unknown sender is only added when the protocol allows it. A new
    // entry is not reported, and needs no request.
    Learn(&fixture, &g_ifA, 3, g_linkA, false);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 1);
    Learn(&fixture, &g_ifA, 3, g_linkA, true);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 2 && g_notifications == 2);
    CHECK_OK(Resolve(&fixture, &g_ifA, 3, &neighbor));
    CHECK(memcmp(neighbor.LinkAddress, g_linkA, NET_MAC_SIZE) == 0);
    CHECK(fixture.Requests == 1 && Stats(&fixture).Resolved == 1);

    // The same address on another interface is another entry.
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifB, 3, &neighbor));
    CHECK(fixture.Requests == 2 && NetInterfaceRefEquals(&fixture.LastInterface, &g_ifB));

    // An unreachable entry that hears from its neighbor is reachable again.
    AdvanceSeconds(&fixture, MAX_REQUESTS);
    CHECK_STATUS(OS_EHOSTUNREACHABLE, Resolve(&fixture, &g_ifB, 3, &neighbor));
    Learn(&fixture, &g_ifB, 3, g_linkA, false);
    CHECK_OK(Resolve(&fixture, &g_ifB, 3, &neighbor));
    CHECK(Stats(&fixture).Resolved == 2 && Stats(&fixture).Unanswered == 1);
    CheckTimers(&fixture);
    Stop(&fixture);
}

// A reachable entry is forgotten after the reachable time, counted from the
// last time it was learned.
static void
TestReachableExpiry(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;

    Start(&fixture);
    Learn(&fixture, &g_ifA, 2, g_linkA, true);
    Advance(&fixture, 30 * SECOND);
    Learn(&fixture, &g_ifA, 2, g_linkA, false);
    Advance(&fixture, 59 * SECOND);
    CHECK_OK(Resolve(&fixture, &g_ifA, 2, &neighbor));
    Advance(&fixture, SECOND);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0);
    CHECK(NetTimerGetCount(fixture.Timers) == 0);
    // Forgetting a known address is not reported.
    CHECK(g_notifications == 0);
    Stop(&fixture);
}

// A full cache makes room with the reachable entry that expires first. An
// entry that waits for a reply is never taken.
static void
TestEviction(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;

    Start(&fixture);
    // 2 is learned first, but learned again after 3, so 3 expires first.
    Learn(&fixture, &g_ifA, 2, g_linkA, true);
    Advance(&fixture, SECOND / 4);
    Learn(&fixture, &g_ifA, 3, g_linkA, true);
    Advance(&fixture, SECOND / 4);
    Learn(&fixture, &g_ifA, 2, g_linkA, false);
    Learn(&fixture, &g_ifA, 4, g_linkA, true);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 5, &neighbor));
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == MAX_NEIGHBORS);

    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 6, &neighbor));
    CHECK(Stats(&fixture).Evicted == 1 && NetNeighborCacheGetCount(fixture.Cache) == MAX_NEIGHBORS);
    CHECK_OK(Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK_OK(Resolve(&fixture, &g_ifA, 4, &neighbor));
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 5, &neighbor));
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 6, &neighbor));
    CHECK(fixture.Requests == 2 && Stats(&fixture).Refused == 0);
    CheckTimers(&fixture);

    // A learned sender also makes room.
    Learn(&fixture, &g_ifA, 7, g_linkA, true);
    CHECK(Stats(&fixture).Evicted == 2);
    CHECK_OK(Resolve(&fixture, &g_ifA, 7, &neighbor));
    CHECK_OK(Resolve(&fixture, &g_ifA, 4, &neighbor));
    Stop(&fixture);
}

// A cache full of entries that wait for a reply refuses a new one.
static void
TestFullOfIncomplete(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;
    uint8_t       host;

    Start(&fixture);
    for (host = 2; host < 2 + MAX_NEIGHBORS; host++) {
        CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, host, &neighbor));
    }
    CHECK_STATUS(OS_EBUSY, Resolve(&fixture, &g_ifA, 50, &neighbor));
    CHECK(fixture.Requests == MAX_NEIGHBORS);
    CHECK(Stats(&fixture).Refused == 1 && Stats(&fixture).Evicted == 0);

    Learn(&fixture, &g_ifA, 51, g_linkA, true);
    CHECK(Stats(&fixture).Refused == 2);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == MAX_NEIGHBORS);
    CheckTimers(&fixture);
    Stop(&fixture);
}

// Flushing one interface leaves the entries of the others. Flushing all
// leaves nothing. Neither is reported.
static void
TestFlush(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;

    Start(&fixture);
    Learn(&fixture, &g_ifA, 2, g_linkA, true);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 3, &neighbor));
    Learn(&fixture, &g_ifB, 2, g_linkB, true);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifB, 3, &neighbor));
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 4);

    NetNeighborCacheFlushInterface(fixture.Cache, &g_ifA);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 2);
    CheckTimers(&fixture);
    CHECK_OK(Resolve(&fixture, &g_ifB, 2, &neighbor));
    CHECK(memcmp(neighbor.LinkAddress, g_linkB, NET_MAC_SIZE) == 0);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifB, 3, &neighbor));
    CHECK(fixture.Requests == 2);

    // The retry of a flushed entry does not reach the cache any more.
    Advance(&fixture, SECOND);
    CHECK(fixture.Requests == 3 && NetInterfaceRefEquals(&fixture.LastInterface, &g_ifB));

    NetNeighborCacheFlushAll(fixture.Cache);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0 && NetTimerGetCount(fixture.Timers) == 0);
    CHECK(g_notifications == 0);
    Stop(&fixture);
}

// The request function fails. OS_ENOENT and OS_ENOTCONNECTED end the
// resolution at once. Any other error is temporary, and the failed request
// still counts as a try.
static void
TestRequestFailures(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;
    oserr_t       final[] = { OS_ENOENT, OS_ENOTCONNECTED };
    uint32_t      i;

    Start(&fixture);
    for (i = 0; i < 2; i++) {
        fixture.RequestResult = final[i];
        CHECK_STATUS(OS_EHOSTUNREACHABLE, Resolve(&fixture, &g_ifA, 2, &neighbor));
        CHECK(fixture.Requests == i + 1);
        CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0 && NetTimerGetCount(fixture.Timers) == 0);
    }
    CHECK(Stats(&fixture).Refused == 0 && g_notifications == 0);

    // Every request of this entry fails. The cache still gives up after the
    // same number of tries.
    fixture.Requests = 0;
    fixture.RequestResult = OS_EBUSY;
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 1);
    AdvanceSeconds(&fixture, MAX_REQUESTS - 1);
    CHECK(fixture.Requests == MAX_REQUESTS && Stats(&fixture).Unanswered == 0);
    Advance(&fixture, SECOND);
    CHECK(fixture.Requests == MAX_REQUESTS && Stats(&fixture).Unanswered == 1);
    CHECK(g_notifications == 1);

    // A retry whose request fails for good is a try too.
    fixture.Requests = 0;
    fixture.RequestResult = OS_EOK;
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 3, &neighbor));
    fixture.RequestResult = OS_ENOENT;
    AdvanceSeconds(&fixture, MAX_REQUESTS - 1);
    CHECK(fixture.Requests == MAX_REQUESTS && NetNeighborCacheGetCount(fixture.Cache) == 2);
    Advance(&fixture, SECOND);
    CHECK(Stats(&fixture).Unanswered == 2);
    CheckTimers(&fixture);
    Stop(&fixture);
}

// Fills the free places of the timer queue with timers of another module.
static uint32_t
FillTimers(
    Fixture_t*     fixture,
    NetTimerRef_t* refs,
    uint32_t       capacity)
{
    NetTimerEvent_t event = { .Module = MODULE + 1 };
    uint32_t        count = 0;

    while (NetTimerGetCount(fixture->Timers) < capacity) {
        CHECK_OK(NetTimerSchedule(fixture->Timers, fixture->Now + 1000 * SECOND, &event, &refs[count]));
        count++;
    }
    return count;
}

static void
ReleaseTimers(
    Fixture_t*     fixture,
    NetTimerRef_t* refs,
    uint32_t       count)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        CHECK_OK(NetTimerCancel(fixture->Timers, &refs[i]));
    }
}

// An entry that cannot get a timer is removed, and the neighbor counts as
// refused.
static void
TestNoTimer(void)
{
    Fixture_t       fixture;
    NetNeighbor_t   neighbor;
    NetTimerRef_t   refs[4];
    NetTimerEvent_t event;
    uint32_t        count;

    StartWithTimers(&fixture, 2);

    // A new entry that waits for a reply. The request was sent, but without a
    // timer the entry would wait forever.
    count = FillTimers(&fixture, refs, 2);
    CHECK_STATUS(OS_EBUSY, Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(fixture.Requests == 1 && Stats(&fixture).Refused == 1);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0);

    // A new learned entry could never be forgotten.
    Learn(&fixture, &g_ifA, 3, g_linkA, true);
    CHECK(Stats(&fixture).Refused == 2 && NetNeighborCacheGetCount(fixture.Cache) == 0);
    CHECK(g_notifications == 0);
    ReleaseTimers(&fixture, refs, count);

    // An entry whose retry finds no timer is removed, and the senders that
    // wait for it are told.
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifB, 4, &neighbor));
    count = FillTimers(&fixture, refs, 2);
    fixture.Now += SECOND;
    CHECK_OK(NetTimerPopExpired(fixture.Timers, fixture.Now, &event));
    count += FillTimers(&fixture, &refs[count], 2);
    NetNeighborCacheOnTimer(fixture.Cache, fixture.Now, &event);
    CHECK(fixture.Requests == 3 && Stats(&fixture).Refused == 3);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0);
    CHECK(g_notifications == 1 && NetInterfaceRefEquals(&g_lastNotified, &g_ifB));
    ReleaseTimers(&fixture, refs, count);
    Stop(&fixture);
}

// Events whose entry is gone, or that name no slot, are ignored.
static void
TestStaleTimerEvents(void)
{
    Fixture_t       fixture;
    NetNeighbor_t   neighbor;
    NetTimerEvent_t event;

    Start(&fixture);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));
    fixture.Now += SECOND;
    CHECK_OK(NetTimerPopExpired(fixture.Timers, fixture.Now, &event));

    // The entry is removed and its slot is taken by a new one before the
    // event is handed over.
    NetNeighborCacheFlushAll(fixture.Cache);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 3, &neighbor));
    CHECK(fixture.Requests == 2);
    NetNeighborCacheOnTimer(fixture.Cache, fixture.Now, &event);
    CHECK(fixture.Requests == 2 && NetNeighborCacheGetCount(fixture.Cache) == 1);
    CheckTimers(&fixture);

    event.TargetId = MAX_NEIGHBORS;
    NetNeighborCacheOnTimer(fixture.Cache, fixture.Now, &event);
    event.TargetId = UINT64_MAX;
    NetNeighborCacheOnTimer(fixture.Cache, fixture.Now, &event);
    CHECK(fixture.Requests == 2 && NetNeighborCacheGetCount(fixture.Cache) == 1);
    Stop(&fixture);
}

// Without an output engine nothing is told, and the cache works the same.
static void
TestWithoutOutput(void)
{
    Fixture_t               fixture;
    NetNeighborCacheSetup_t setup;
    NetNeighbor_t           neighbor;

    Start(&fixture);
    NetNeighborCacheDestroy(fixture.Cache);
    setup = DefaultSetup(&fixture);
    setup.Output = NULL;
    CHECK_OK(NetNeighborCacheCreate(&setup, &fixture.Cache));
    NetNeighborCacheSetModule(fixture.Cache, MODULE);

    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));
    Learn(&fixture, &g_ifA, 2, g_linkA, false);
    CHECK_OK(Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(g_notifications == 0 && Stats(&fixture).Resolved == 1);
    Stop(&fixture);
}

static void
TestCreateChecks(void)
{
    Fixture_t               fixture;
    NetNeighborCacheSetup_t setup;
    NetNeighborCache_t*     cache = NULL;

    Start(&fixture);
    setup = DefaultSetup(&fixture);
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(NULL, &cache));
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(&setup, NULL));
    setup.Timers = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(&setup, &cache));
    setup = DefaultSetup(&fixture);
    setup.SendRequest = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(&setup, &cache));
    setup = DefaultSetup(&fixture);
    setup.Config.MaxNeighbors = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(&setup, &cache));
    setup = DefaultSetup(&fixture);
    setup.Config.MaxRequests = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(&setup, &cache));
    setup = DefaultSetup(&fixture);
    setup.Config.RetryNanoseconds = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(&setup, &cache));
    setup = DefaultSetup(&fixture);
    setup.Config.ReachableNanoseconds = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(&setup, &cache));
    setup = DefaultSetup(&fixture);
    setup.Config.UnreachableNanoseconds = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetNeighborCacheCreate(&setup, &cache));
    CHECK(cache == NULL);
    NetNeighborCacheDestroy(NULL);
    Stop(&fixture);
}

int
main(void)
{
    TestMissRetriesAndGivesUp();
    TestLearn();
    TestReachableExpiry();
    TestEviction();
    TestFullOfIncomplete();
    TestFlush();
    TestRequestFailures();
    TestNoTimer();
    TestStaleTimerEvents();
    TestWithoutOutput();
    TestCreateChecks();
    printf("neighbor_test: ok\n");
    return 0;
}
