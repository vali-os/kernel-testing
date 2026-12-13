/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 *
 * Host test for the control module (control/control.h): the hooks it calls on
 * its user, and the functions that change the tables of the stack. The stack
 * has the protocol modules of the runtime (runtime/protocols.h), which add the
 * control module after UDP, and adapters that send nothing.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core_access.h"
#include "runtime/protocols.h"

#define SECOND  1000000000ULL
#define DEVICES 2
#define PORT    0

// The most hook calls of one kind that a test records.
#define MAX_CALLS 8

typedef struct EventCall {
    uint64_t                   Now;
    enum NetInterfaceEventKind Kind;
    NetInterfaceRef_t          Interface;
} EventCall_t;

typedef struct TimerCall {
    uint64_t Now;
    uint64_t TargetId;
    uint64_t TargetGeneration;
} TimerCall_t;

typedef struct Fixture {
    NetProtocolModules_t Modules;
    NetCore_t*           Core;
    uint64_t             Now;
    uint32_t             Random;

    EventCall_t          Events[MAX_CALLS];
    uint32_t             EventCount;
    TimerCall_t          Timers[MAX_CALLS];
    uint32_t             TimerCount;
    uint32_t             QuiesceCount;
    // What NetUdpSocketOpen returned inside the Quiesce hook.
    oserr_t              OpenInQuiesce;
} Fixture_t;

/**
 * The stack.
 */

static uint64_t
Clock(void* context)
{
    return ((Fixture_t*)context)->Now;
}

static uint32_t
TestRandom(void* context)
{
    return ((Fixture_t*)context)->Random;
}

static oserr_t NoRelease(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterRxPacket_t* k) { return OS_EOK; }
static oserr_t NoAcquire(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k) { return OS_ENOENT; }
static oserr_t NoSubmit(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k, uint32_t l, uint64_t o) { return OS_ENOENT; }
static oserr_t NoCancel(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k) { return OS_ENOENT; }
static void    LinkFrameDone(void* c, uint64_t k, oserr_t s) { }

static void    NoReceive(void* c, uint64_t n, NetPacketContext_t* p, NetPacketRef_t* r, const NetUdpDatagram_t* d) { }
static void    NoSendCompleted(void* c, uint64_t k, oserr_t s) { }

static void
Drain(Fixture_t* fixture)
{
    uint32_t pass;
    for (pass = 0; pass < 100 && NetCoreRunPass(fixture->Core); pass++) {
    }
}

/**
 * The user of the control module.
 */

static void
OnInterfaceEvent(void* context, uint64_t now, const NetInterfaceEvent_t* event)
{
    Fixture_t* fixture = context;

    CHECK(fixture->EventCount < MAX_CALLS);
    fixture->Events[fixture->EventCount++] = (EventCall_t) {
        .Now = now, .Kind = event->Kind, .Interface = event->Interface.Self
    };
}

static void
OnTimer(void* context, uint64_t now, uint64_t targetId, uint64_t targetGeneration)
{
    Fixture_t* fixture = context;

    CHECK(fixture->TimerCount < MAX_CALLS);
    fixture->Timers[fixture->TimerCount++] = (TimerCall_t) {
        .Now = now, .TargetId = targetId, .TargetGeneration = targetGeneration
    };
}

// Records the call, and tries to open a UDP socket to see that UDP was
// quiesced before the control module.
static void
Quiesce(void* context)
{
    Fixture_t*        fixture = context;
    NetUdpHandlers_t  handlers = { .Context = fixture, .Receive = NoReceive, .SendCompleted = NoSendCompleted };
    NetUdpSocketRef_t socket;

    fixture->QuiesceCount++;
    fixture->OpenInQuiesce = NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &socket);
    if (fixture->OpenInQuiesce == OS_EOK) {
        CHECK_OK(NetUdpSocketClose(fixture->Modules.Udp, &socket));
    }
}

// Creates a stack with the protocol modules and no adapter. The hooks of the
// test are only set if hooks is true.
static Fixture_t*
Start(bool hooks)
{
    Fixture_t*        fixture = calloc(1, sizeof(Fixture_t));
    NetControlHooks_t user = {
        .OnInterfaceEvent = OnInterfaceEvent, .OnTimer = OnTimer, .Quiesce = Quiesce
    };
    NetCoreConfig_t   config = {
        .Bridge = {
            .RxRecords = 4, .TxRecords = 4, .TxPerInterface = 4, .MaxPorts = DEVICES, .RetryNanoseconds = 1000,
            .Backend = { .RxRelease = NoRelease, .TxAcquire = NoAcquire, .TxSubmit = NoSubmit, .TxCancel = NoCancel }
        },
        .Output = {
            .MaxRequests = 16, .MaxBytes = 64 * 1024, .MaxPerAccount = 4, .MaxReselections = 2,
            .WaitNanoseconds = 10 * SECOND, .RetryNanoseconds = 1000
        },
        .MaxInterfaces = DEVICES, .MaxRoutes = 8, .MaxAddresses = 4, .MaxTimers = 8, .MaxCommands = 2,
        .SourceQuota = 8, .MaxItemsPerPass = 64, .MaxPassNanoseconds = SECOND,
        .Now = Clock, .ClockContext = fixture,
        .Random = TestRandom, .RandomContext = fixture,
        .LinkFrameResult = LinkFrameDone
    };

    CHECK(fixture != NULL);
    fixture->Now = 1000 * SECOND;
    fixture->Random = 1234;
    fixture->OpenInQuiesce = OS_EUNKNOWN;
    NetPacketConfigDefault(&config.Packets);
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
    CHECK_OK(NetProtocolsAdd(fixture->Core, &fixture->Modules));
    CHECK(fixture->Modules.Control != NULL);
    if (hooks) {
        user.Context = fixture;
        CHECK_OK(NetControlSetHooks(fixture->Modules.Control, &user));
    }
    return fixture;
}

static void
Stop(Fixture_t* fixture)
{
    Drain(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// Reports a running adapter on port 0 of a device, which adds its interface.
static NetInterfaceRef_t
AttachAdapter(Fixture_t* fixture, uuid_t device)
{
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, (uint8_t)device } };
    NetInterfaceRef_t  ref;

    NetTestOnState(NetCoreGetBridge(fixture->Core), device, PORT, device, &status);
    Drain(fixture);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), device, PORT, &ref));
    return ref;
}

static NetAddress_t
Ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    NetAddress_t address = { .Family = NET_FAMILY_IPV4, .Bytes = { a, b, c, d } };
    return address;
}

/**
 * The tests.
 */

// The hooks are set once, and no hook runs before they are set.
static void
TestHooks(void)
{
    NetControlHooks_t hooks = { .OnTimer = OnTimer };
    Fixture_t*        fixture = Start(false);
    NetInterfaceRef_t ref;

    CHECK_STATUS(OS_EINVALPARAMS, NetControlSetHooks(fixture->Modules.Control, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetControlSetHooks(NULL, &hooks));

    // An interface added without a user is not reported later.
    ref = AttachAdapter(fixture, 1);
    CHECK(fixture->EventCount == 0);

    hooks.Context = fixture;
    hooks.OnInterfaceEvent = OnInterfaceEvent;
    CHECK_OK(NetControlSetHooks(fixture->Modules.Control, &hooks));
    CHECK_STATUS(OS_EEXISTS, NetControlSetHooks(fixture->Modules.Control, &hooks));
    CHECK(fixture->EventCount == 0);

    // The next change, the carrier, is reported with the time of the pass.
    fixture->Now += SECOND;
    NetTestOnLink(NetCoreGetBridge(fixture->Core), 1, PORT, 1,
                  &(struct ctt_netadapter_link) { .status = CTT_NETADAPTER_LINK_STATUS_UP });
    Drain(fixture);
    CHECK(fixture->EventCount == 1);
    CHECK(fixture->Events[0].Kind == NET_INTERFACE_EVENT_LINK_UP);
    CHECK(fixture->Events[0].Now == fixture->Now);
    CHECK(fixture->Events[0].Interface.Slot == ref.Slot);
    CHECK(fixture->Events[0].Interface.Generation == ref.Generation);

    // A user without a Quiesce hook is fine.
    Stop(fixture);
}

// Interface events reach the user with the entry of the interface.
static void
TestInterfaceEvents(void)
{
    Fixture_t*        fixture = Start(true);
    NetInterfaceRef_t ref;
    NetInterface_t    entry;

    fixture->Now += SECOND;
    ref = AttachAdapter(fixture, 2);
    CHECK(fixture->EventCount >= 2);
    CHECK(fixture->Events[0].Kind == NET_INTERFACE_EVENT_ADDED);
    CHECK(fixture->Events[0].Now == fixture->Now);
    CHECK(fixture->Events[0].Interface.Slot == ref.Slot);
    CHECK(fixture->Events[1].Kind == NET_INTERFACE_EVENT_ATTACHED);

    CHECK(NetControlGetInterfaceCapacity(fixture->Modules.Control) == DEVICES);
    CHECK(NetControlGetInterfaceCapacity(NULL) == 0);
    CHECK_OK(NetControlGetInterface(fixture->Modules.Control, &ref, &entry));
    CHECK(entry.Self.Slot == ref.Slot && entry.Self.Generation == ref.Generation);
    CHECK(entry.Config.Kind == NET_INTERFACE_KIND_ADAPTER);
    CHECK(!entry.AdminUp);
    CHECK_STATUS(OS_EINVALPARAMS, NetControlGetInterface(fixture->Modules.Control, NULL, &entry));
    Stop(fixture);
}

// The administrative state, addresses and routes reach the tables of the stack.
static void
TestTables(void)
{
    Fixture_t*            fixture = Start(true);
    NetControl_t*         control = fixture->Modules.Control;
    NetInterfaceRef_t     ref = AttachAdapter(fixture, 1);
    NetInterfaceRef_t     stale = ref;
    NetInterfaceAddress_t address = { 0 };
    NetAddressRef_t       addressRef;
    NetAddressEntry_t     found;
    NetRoute_t            route = { 0 };
    NetRouteResult_t      result;
    NetInterface_t        entry;
    NetAddress_t          local = Ipv4(10, 0, 2, 15);
    NetAddress_t          remote = Ipv4(192, 168, 1, 1);

    CHECK_OK(NetControlSetAdminState(control, &ref, true));
    CHECK_OK(NetControlGetInterface(control, &ref, &entry));
    CHECK(entry.AdminUp);
    stale.Generation++;
    CHECK_STATUS(OS_ENOENT, NetControlSetAdminState(control, &stale, false));
    CHECK_STATUS(OS_EINVALPARAMS, NetControlSetAdminState(control, NULL, false));

    address.Address = local;
    address.PrefixLength = 24;
    address.Interface = ref;
    address.State = NET_ADDRESS_PREFERRED;
    address.PreferredUntil = NET_TIME_NONE;
    address.ValidUntil = NET_TIME_NONE;
    CHECK_OK(NetControlAddAddress(control, &address, &addressRef));
    CHECK_OK(NetAddressTableFindLocal(NetCoreGetAddresses(fixture->Core), &local, &found));
    CHECK(found.Self.Slot == addressRef.Slot && found.Self.Generation == addressRef.Generation);
    CHECK_STATUS(OS_EEXISTS, NetControlAddAddress(control, &address, &addressRef));
    CHECK_STATUS(OS_EINVALPARAMS, NetControlAddAddress(control, &address, NULL));

    CHECK_OK(NetControlSetAddressLifetimes(control, &addressRef, fixture->Now + SECOND, fixture->Now + 2 * SECOND));
    CHECK_OK(NetAddressTableGet(NetCoreGetAddresses(fixture->Core), &addressRef, &found));
    CHECK(found.Value.PreferredUntil == fixture->Now + SECOND);
    CHECK(found.Value.ValidUntil == fixture->Now + 2 * SECOND);
    CHECK_STATUS(OS_EINVALPARAMS,
                 NetControlSetAddressLifetimes(control, &addressRef, fixture->Now + 2 * SECOND, fixture->Now));

    route.Destination = Ipv4(0, 0, 0, 0);
    route.PrefixLength = 0;
    route.Interface = ref;
    route.HasNextHop = true;
    route.NextHop = Ipv4(10, 0, 2, 1);
    CHECK_OK(NetControlAddRoute(control, &route));
    CHECK_OK(NetRouteTableLookup(NetCoreGetRoutes(fixture->Core), &remote, &result));
    CHECK(result.HasNextHop && result.Interface.Slot == ref.Slot);
    CHECK_OK(NetControlRemoveRoute(control, &route));
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(NetCoreGetRoutes(fixture->Core), &remote, &result));
    CHECK_STATUS(OS_ENOENT, NetControlRemoveRoute(control, &route));
    CHECK_STATUS(OS_EINVALPARAMS, NetControlAddRoute(control, NULL));

    CHECK_OK(NetControlRemoveAddress(control, &addressRef));
    CHECK_STATUS(OS_ENOENT, NetAddressTableFindLocal(NetCoreGetAddresses(fixture->Core), &local, &found));
    CHECK_STATUS(OS_ENOENT, NetControlRemoveAddress(control, &addressRef));
    Stop(fixture);
}

// A timer of the user comes back with its target and the time of the pass,
// and a cancelled timer never comes back.
static void
TestTimers(void)
{
    Fixture_t*    fixture = Start(true);
    NetControl_t* control = fixture->Modules.Control;
    NetTimerRef_t first;
    NetTimerRef_t second;
    uint32_t      count = NetTimerGetCount(NetCoreGetTimers(fixture->Core));

    CHECK_OK(NetControlStartTimer(control, fixture->Now + SECOND, 7, 70, &first));
    CHECK_OK(NetControlStartTimer(control, fixture->Now + 2 * SECOND, 8, 80, &second));
    CHECK(NetTimerGetCount(NetCoreGetTimers(fixture->Core)) == count + 2);
    CHECK_STATUS(OS_EINVALPARAMS, NetControlStartTimer(control, NET_TIME_NONE, 9, 90, &first));
    CHECK_STATUS(OS_EINVALPARAMS, NetControlStartTimer(control, fixture->Now, 9, 90, NULL));

    Drain(fixture);
    CHECK(fixture->TimerCount == 0);

    fixture->Now += SECOND;
    Drain(fixture);
    CHECK(fixture->TimerCount == 1);
    CHECK(fixture->Timers[0].Now == fixture->Now);
    CHECK(fixture->Timers[0].TargetId == 7 && fixture->Timers[0].TargetGeneration == 70);
    CHECK_STATUS(OS_ENOENT, NetControlCancelTimer(control, &first));

    CHECK_OK(NetControlCancelTimer(control, &second));
    fixture->Now += 2 * SECOND;
    Drain(fixture);
    CHECK(fixture->TimerCount == 1);
    CHECK(NetTimerGetCount(NetCoreGetTimers(fixture->Core)) == count);

    CHECK(NetControlRandom(control) == 1234);
    fixture->Random = 99;
    CHECK(NetControlRandom(control) == 99);
    CHECK(NetControlRandom(NULL) == 0);
    Stop(fixture);
}

// Quiesce runs once, after UDP was quiesced. No hook runs after it, not even
// for a timer that expires later, no timer can be started and the hooks cannot
// be set again.
static void
TestQuiesce(void)
{
    Fixture_t*    fixture = Start(true);
    NetControl_t* control = fixture->Modules.Control;
    NetTimerRef_t timer;
    NetTimerRef_t late;
    oserr_t       status;

    CHECK_OK(NetControlStartTimer(control, fixture->Now + SECOND, 1, 1, &timer));
    CHECK_OK(NetControlCancelTimer(control, &timer));
    CHECK_OK(NetControlStartTimer(control, fixture->Now + SECOND, 2, 2, &late));
    status = NetCoreShutdown(fixture->Core);
    CHECK(status == OS_EOK || status == OS_EBUSY);
    CHECK(fixture->QuiesceCount == 1);
    CHECK(fixture->OpenInQuiesce == OS_ENOTCONNECTED);
    CHECK_STATUS(OS_ENOTCONNECTED, NetControlStartTimer(control, fixture->Now + SECOND, 1, 1, &timer));
    CHECK_STATUS(OS_ENOTCONNECTED, NetControlSetHooks(control, &(NetControlHooks_t) { .OnTimer = OnTimer }));
    fixture->Now += 2 * SECOND;
    Drain(fixture);
    CHECK(fixture->TimerCount == 0);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    CHECK(fixture->QuiesceCount == 1);
    free(fixture);
}

int
main(void)
{
    TestHooks();
    TestInterfaceEvents();
    TestTables();
    TestTimers();
    TestQuiesce();
    printf("control_test: ok\n");
    return 0;
}
