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
static const uint8_t g_broadcastLink[NET_MAC_SIZE] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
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
    uint8_t             LastLink[NET_MAC_SIZE];
    oserr_t             RequestResult;
} Fixture_t;

static oserr_t
SendRequest(
    void*                    context,
    uint64_t                 now,
    const NetInterfaceRef_t* interfaceRef,
    const NetAddress_t*      address,
    const uint8_t*           linkDestination)
{
    Fixture_t* fixture = context;

    CHECK(now == fixture->Now);
    fixture->Requests++;
    fixture->LastInterface = *interfaceRef;
    fixture->LastAddress = *address;
    memcpy(fixture->LastLink, linkDestination, NET_MAC_SIZE);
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
            .StaleNanoseconds = 600 * SECOND,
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
    CHECK(memcmp(fixture.LastLink, g_broadcastLink, NET_MAC_SIZE) == 0);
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
        CHECK(memcmp(fixture.LastLink, g_broadcastLink, NET_MAC_SIZE) == 0);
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

// Resolves an address that must be known, and checks the link address.
static void
CheckKnown(
    Fixture_t*               fixture,
    const NetInterfaceRef_t* interfaceRef,
    uint8_t                  host,
    const uint8_t*           link)
{
    NetNeighbor_t neighbor;

    CHECK_OK(Resolve(fixture, interfaceRef, host, &neighbor));
    CHECK(memcmp(neighbor.LinkAddress, link, NET_MAC_SIZE) == 0 && neighbor.Generation != 0);
}

// A reachable entry is used without a check for the reachable time, counted
// from the last time it was learned. Then it is stale: it stays in the cache,
// and is only forgotten when no packet uses it for the stale time.
static void
TestReachableExpiry(void)
{
    Fixture_t fixture;

    Start(&fixture);
    Learn(&fixture, &g_ifA, 2, g_linkA, true);
    Advance(&fixture, 30 * SECOND);
    Learn(&fixture, &g_ifA, 2, g_linkA, false);
    Advance(&fixture, 59 * SECOND);
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    CHECK(fixture.Requests == 0);

    // The entry becomes stale. That alone sends no request.
    Advance(&fixture, SECOND);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 1 && fixture.Requests == 0);
    CheckTimers(&fixture);
    Advance(&fixture, 600 * SECOND - 1);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 1);
    Advance(&fixture, 1);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0);
    CHECK(NetTimerGetCount(fixture.Timers) == 0);
    // Forgetting a known address is not reported.
    CHECK(g_notifications == 0 && fixture.Requests == 0);
    CHECK(Stats(&fixture).Unanswered == 0 && Stats(&fixture).Refused == 0);
    Stop(&fixture);
}

// The first packet that uses a stale entry gets its address at once and starts
// a check: one request to the known link address. An answer makes the entry
// reachable again.
static void
TestStaleIsChecked(void)
{
    Fixture_t     fixture;
    NetNeighbor_t before;
    NetNeighbor_t neighbor;
    NetAddress_t  expected = Address(2);

    Start(&fixture);
    Learn(&fixture, &g_ifA, 2, g_linkA, true);
    CHECK_OK(Resolve(&fixture, &g_ifA, 2, &before));
    Advance(&fixture, 60 * SECOND);
    CHECK(fixture.Requests == 0);
    CHECK_OK(Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(memcmp(neighbor.LinkAddress, g_linkA, NET_MAC_SIZE) == 0);
    // The address did not change, so its generation did not either.
    CHECK(neighbor.Generation == before.Generation);
    CHECK(fixture.Requests == 1 && NetInterfaceRefEquals(&fixture.LastInterface, &g_ifA));
    CHECK(NetAddressEquals(&fixture.LastAddress, &expected));
    CHECK(memcmp(fixture.LastLink, g_linkA, NET_MAC_SIZE) == 0);
    CheckTimers(&fixture);

    // More packets use the address while the check runs, without a request of
    // their own.
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    Advance(&fixture, SECOND / 2);
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    CHECK(fixture.Requests == 1);

    // The answer. No packet waited for it, so nobody is told.
    Learn(&fixture, &g_ifA, 2, g_linkA, false);
    CHECK(g_notifications == 0 && Stats(&fixture).Resolved == 0);
    CheckTimers(&fixture);
    Advance(&fixture, 60 * SECOND - 1);
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    CHECK(fixture.Requests == 1);

    // The next check starts with the next use, and an answer from another link
    // address is news.
    Advance(&fixture, 1);
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    CHECK(fixture.Requests == 2);
    Learn(&fixture, &g_ifA, 2, g_linkB, false);
    CHECK(g_notifications == 1 && Stats(&fixture).Resolved == 0);
    CheckKnown(&fixture, &g_ifA, 2, g_linkB);

    // A stale entry that hears from its neighbor is reachable without a check.
    Advance(&fixture, 60 * SECOND);
    Learn(&fixture, &g_ifA, 2, g_linkB, false);
    CheckKnown(&fixture, &g_ifA, 2, g_linkB);
    CHECK(fixture.Requests == 2 && g_notifications == 1);
    CHECK(Stats(&fixture).Unanswered == 0);
    CheckTimers(&fixture);
    Stop(&fixture);
}

// Nobody answers a check. The request is repeated to the known link address as
// often as for an unknown address, the address stays in use meanwhile, and then
// the entry is removed, so the next packet asks every host.
static void
TestCheckWithoutAnswer(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;
    uint32_t      i;

    Start(&fixture);
    Learn(&fixture, &g_ifA, 2, g_linkA, true);
    Advance(&fixture, 60 * SECOND);
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    for (i = 2; i <= MAX_REQUESTS; i++) {
        Advance(&fixture, SECOND - 1);
        CHECK(fixture.Requests == i - 1);
        Advance(&fixture, 1);
        CHECK(fixture.Requests == i && memcmp(fixture.LastLink, g_linkA, NET_MAC_SIZE) == 0);
        CheckKnown(&fixture, &g_ifA, 2, g_linkA);
        CheckTimers(&fixture);
    }
    CHECK(Stats(&fixture).Unanswered == 0);
    Advance(&fixture, SECOND);
    CHECK(fixture.Requests == MAX_REQUESTS && Stats(&fixture).Unanswered == 1);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0 && NetTimerGetCount(fixture.Timers) == 0);
    CHECK(g_notifications == 0);

    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));
    CHECK(fixture.Requests == MAX_REQUESTS + 1);
    CHECK(memcmp(fixture.LastLink, g_broadcastLink, NET_MAC_SIZE) == 0);

    // A check whose requests cannot be sent ends the same way, and the packets
    // still get the address.
    Learn(&fixture, &g_ifA, 2, g_linkA, false);
    Advance(&fixture, 60 * SECOND);
    fixture.RequestResult = OS_ENOENT;
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    AdvanceSeconds(&fixture, MAX_REQUESTS - 1);
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    Advance(&fixture, SECOND);
    CHECK(Stats(&fixture).Unanswered == 2 && NetNeighborCacheGetCount(fixture.Cache) == 0);
    Stop(&fixture);
}

// Without a stale time an address is forgotten when its reachable time ends.
static void
TestWithoutStaleTime(void)
{
    Fixture_t               fixture;
    NetNeighborCacheSetup_t setup;

    Start(&fixture);
    NetNeighborCacheDestroy(fixture.Cache);
    setup = DefaultSetup(&fixture);
    setup.Config.StaleNanoseconds = 0;
    CHECK_OK(NetNeighborCacheCreate(&setup, &fixture.Cache));
    NetNeighborCacheSetModule(fixture.Cache, MODULE);

    Learn(&fixture, &g_ifA, 2, g_linkA, true);
    Advance(&fixture, 60 * SECOND - 1);
    CheckKnown(&fixture, &g_ifA, 2, g_linkA);
    Advance(&fixture, 1);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0 && NetTimerGetCount(fixture.Timers) == 0);
    CHECK(fixture.Requests == 0);
    Stop(&fixture);
}

// Among reachable entries a full cache makes room with the one that becomes
// stale first. An entry that waits for a reply is never taken.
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

// The order in which the entries of a full cache make room. The cache holds two
// stale entries, an unreachable and a reachable one. One of the stale entries is
// checked later. Each new address takes the place of the next of them and then
// waits for its own reply, so it is never taken itself.
static void
TestEvictionOrder(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;
    uint32_t      requests;

    Start(&fixture);
    // 2 becomes stale after 3, but 3 was used later, so 2 is the one that no
    // packet used for the longest time.
    Learn(&fixture, &g_ifA, 3, g_linkA, true);
    Advance(&fixture, SECOND);
    Learn(&fixture, &g_ifA, 2, g_linkA, true);
    Advance(&fixture, 10 * SECOND);
    CheckKnown(&fixture, &g_ifA, 3, g_linkA);
    Advance(&fixture, 50 * SECOND);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == 2 && fixture.Requests == 0);

    // 4 is unreachable, and 5 reachable.
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 4, &neighbor));
    AdvanceSeconds(&fixture, MAX_REQUESTS);
    CHECK_STATUS(OS_EHOSTUNREACHABLE, Resolve(&fixture, &g_ifA, 4, &neighbor));
    Learn(&fixture, &g_ifA, 5, g_linkA, true);
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == MAX_NEIGHBORS && Stats(&fixture).Evicted == 0);

    // The stale entry 2 goes first. 3 is still there, and this use of it starts
    // its check.
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 10, &neighbor));
    CHECK(Stats(&fixture).Evicted == 1);
    requests = fixture.Requests;
    CheckKnown(&fixture, &g_ifA, 3, g_linkA);
    CHECK(fixture.Requests == requests + 1 && memcmp(fixture.LastLink, g_linkA, NET_MAC_SIZE) == 0);

    // Then the unreachable one, although its time ends after the next retry of
    // the check of 3.
    CHECK_STATUS(OS_EHOSTUNREACHABLE, Resolve(&fixture, &g_ifA, 4, &neighbor));
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 11, &neighbor));
    CHECK(Stats(&fixture).Evicted == 2);
    CheckKnown(&fixture, &g_ifA, 3, g_linkA);
    CheckKnown(&fixture, &g_ifA, 5, g_linkA);

    // Then the reachable one, and the checking one last.
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 12, &neighbor));
    CHECK(Stats(&fixture).Evicted == 3);
    CheckKnown(&fixture, &g_ifA, 3, g_linkA);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 13, &neighbor));
    CHECK(Stats(&fixture).Evicted == 4 && Stats(&fixture).Refused == 0);

    // Only entries that wait for a reply are left.
    CHECK_STATUS(OS_EBUSY, Resolve(&fixture, &g_ifA, 14, &neighbor));
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 10, &neighbor));
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 11, &neighbor));
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 12, &neighbor));
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 13, &neighbor));
    CHECK(Stats(&fixture).Evicted == 4 && Stats(&fixture).Refused == 1);
    CheckTimers(&fixture);
    Stop(&fixture);
}

// Addresses that did not answer cannot keep a new address out of the cache.
// The entries that still wait for a reply stay.
static void
TestFullOfUnanswered(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;
    uint8_t       host;

    Start(&fixture);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 2, &neighbor));
    Advance(&fixture, SECOND / 2);
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 3, &neighbor));
    AdvanceSeconds(&fixture, MAX_REQUESTS);
    CHECK(Stats(&fixture).Unanswered == 2);
    for (host = 4; host < 2 + MAX_NEIGHBORS; host++) {
        CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, host, &neighbor));
    }
    CHECK(NetNeighborCacheGetCount(fixture.Cache) == MAX_NEIGHBORS);

    // 2 stopped waiting first, so it goes first.
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 50, &neighbor));
    CHECK(Stats(&fixture).Evicted == 1 && Stats(&fixture).Refused == 0);
    CHECK_STATUS(OS_EHOSTUNREACHABLE, Resolve(&fixture, &g_ifA, 3, &neighbor));
    Learn(&fixture, &g_ifA, 51, g_linkA, true);
    CHECK(Stats(&fixture).Evicted == 2 && Stats(&fixture).Refused == 0);
    CheckKnown(&fixture, &g_ifA, 51, g_linkA);
    for (host = 4; host < 2 + MAX_NEIGHBORS; host++) {
        CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, host, &neighbor));
    }
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 50, &neighbor));
    CheckTimers(&fixture);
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

// A flush removes entries of every state with their timers.
static void
TestFlushEveryState(void)
{
    Fixture_t     fixture;
    NetNeighbor_t neighbor;
    uint32_t      requests;
    uint32_t      i;

    for (i = 0; i < 2; i++) {
        Start(&fixture);
        // 2 is stale, 3 is checked, 4 is unreachable and 5 waits for a reply.
        Learn(&fixture, &g_ifA, 2, g_linkA, true);
        Learn(&fixture, &g_ifA, 3, g_linkA, true);
        Advance(&fixture, 60 * SECOND);
        CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 4, &neighbor));
        AdvanceSeconds(&fixture, MAX_REQUESTS);
        CheckKnown(&fixture, &g_ifA, 3, g_linkA);
        CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifA, 5, &neighbor));
        CHECK(NetNeighborCacheGetCount(fixture.Cache) == 4);
        CheckTimers(&fixture);

        requests = fixture.Requests;
        if (i == 0) {
            NetNeighborCacheFlushInterface(fixture.Cache, &g_ifA);
        } else {
            NetNeighborCacheFlushAll(fixture.Cache);
        }
        CHECK(NetNeighborCacheGetCount(fixture.Cache) == 0 && NetTimerGetCount(fixture.Timers) == 0);
        AdvanceSeconds(&fixture, MAX_REQUESTS + 1);
        CHECK(fixture.Requests == requests);
        Stop(&fixture);
    }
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

    // An entry that finds no timer when it becomes stale is removed.
    Learn(&fixture, &g_ifA, 3, g_linkA, true);
    count = FillTimers(&fixture, refs, 2);
    fixture.Now += 60 * SECOND;
    CHECK_OK(NetTimerPopExpired(fixture.Timers, fixture.Now, &event));
    count += FillTimers(&fixture, &refs[count], 2);
    NetNeighborCacheOnTimer(fixture.Cache, fixture.Now, &event);
    CHECK(Stats(&fixture).Refused == 3 && NetNeighborCacheGetCount(fixture.Cache) == 0);
    CHECK(fixture.Requests == 1 && g_notifications == 0);
    ReleaseTimers(&fixture, refs, count);

    // An entry whose retry finds no timer is removed, and the senders that
    // wait for it are told.
    CHECK_STATUS(OS_EINPROGRESS, Resolve(&fixture, &g_ifB, 4, &neighbor));
    count = FillTimers(&fixture, refs, 2);
    fixture.Now += SECOND;
    CHECK_OK(NetTimerPopExpired(fixture.Timers, fixture.Now, &event));
    count += FillTimers(&fixture, &refs[count], 2);
    NetNeighborCacheOnTimer(fixture.Cache, fixture.Now, &event);
    CHECK(fixture.Requests == 3 && Stats(&fixture).Refused == 4);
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
    TestStaleIsChecked();
    TestCheckWithoutAnswer();
    TestWithoutStaleTime();
    TestEviction();
    TestEvictionOrder();
    TestFullOfUnanswered();
    TestFullOfIncomplete();
    TestFlush();
    TestFlushEveryState();
    TestRequestFailures();
    TestNoTimer();
    TestStaleTimerEvents();
    TestWithoutOutput();
    TestCreateChecks();
    printf("neighbor_test: ok\n");
    return 0;
}
