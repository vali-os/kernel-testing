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
 * Host test for how the stack worker applies the reports of the adapters
 * (lifecycle.c), and for what the stack tells its modules: interface events and the
 * end of a pass.
 *
 * The bridge has a fixed number of bindings. The binding of an adapter instance
 * that is gone must be handed back, or the bridge runs out of them. It must not
 * be handed back too early either: as long as the logical interface exists, a
 * physical removal has to find the binding. The tests count how many devices
 * fit into the bridge to see which bindings were handed back.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core/core.h"
#include "core_access.h"

// The bridge of the test has this many bindings.
#define MAX_PORTS 4

static uint64_t g_now = 100;

// A test can make the removal of an interface fail. The runner links the calls of the
// stack to the function below.
static bool g_failRemove;

oserr_t __real_NetInterfaceTableRemove(NetInterfaceTable_t* table, const NetInterfaceRef_t* ref);
oserr_t __wrap_NetInterfaceTableRemove(NetInterfaceTable_t* table, const NetInterfaceRef_t* ref);

oserr_t
__wrap_NetInterfaceTableRemove(NetInterfaceTable_t* table, const NetInterfaceRef_t* ref)
{
    if (g_failRemove) {
        return OS_EUNKNOWN;
    }
    return __real_NetInterfaceTableRemove(table, ref);
}

static uint64_t
Clock(void* context)
{
    (void)context;
    return g_now++;
}

static oserr_t NoRelease(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterRxPacket_t* k) { return OS_EOK; }
static oserr_t NoAcquire(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k) { return OS_ENOENT; }
static oserr_t NoSubmit(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k, uint32_t l, uint64_t o) { return OS_ENOENT; }
static oserr_t NoCancel(void* c, uuid_t d, uint32_t p, uint64_t i, NetAdapterTxPacket_t* k) { return OS_ENOENT; }
static void    TxDone(void* c, uint64_t k, oserr_t s) { }

// Creates a core with room for maxRoutes routes. Each interface holds one,
// its limited broadcast route.
static NetCore_t*
NewCoreWithRoutes(
    uint32_t maxRoutes)
{
    NetCoreConfig_t config;
    NetCore_t*      core;

    memset(&config, 0, sizeof(config));
    config.Packets = (NetPacketConfig_t) {
        .MaxPackets = 8, .MaxExternal = 2, .MaxPacketBytes = 2048,
        .BlockPoolCount = 1, .BlockPools = { { 256, 8 } }
    };
    config.Bridge.RxRecords = 4;
    config.Bridge.TxRecords = 4;
    config.Bridge.TxPerInterface = 4;
    config.Bridge.MaxPorts = MAX_PORTS;
    config.Bridge.RetryNanoseconds = 1000;
    config.Bridge.Backend = (NetBridgeBackend_t) {
        .RxRelease = NoRelease, .TxAcquire = NoAcquire, .TxSubmit = NoSubmit, .TxCancel = NoCancel
    };
    config.MaxInterfaces = MAX_PORTS;
    config.MaxRoutes = maxRoutes;
    config.MaxAddresses = 4;
    config.MaxTimers = 2;
    config.MaxCommands = 4;
    config.SourceQuota = 8;
    config.MaxItemsPerPass = 16;
    config.MaxPassNanoseconds = 1000000;
    config.Now = Clock;
    config.LinkFrameResult = TxDone;
    CHECK_OK(NetCoreCreate(&config, &core));
    return core;
}

// Creates a core with a route for every interface it can have.
static NetCore_t*
NewCore(void)
{
    return NewCoreWithRoutes(MAX_PORTS);
}

static void
Settle(
    NetCore_t* core)
{
    uint32_t pass;
    for (pass = 0; pass < 100 && NetCoreRunPass(core); pass++) {
    }
}

// Reports a state of an adapter instance on port 0 of a device, and lets the
// worker apply it.
static void
Report(
    NetCore_t*           core,
    uuid_t               device,
    uint64_t             instance,
    enum NetAdapterState state)
{
    NetAdapterStatus_t status = { .State = state, .Mtu = 1500 };

    NetTestOnState(NetCoreGetBridge(core), device, 0, instance, &status);
    Settle(core);
}

static bool
HasInterface(
    NetCore_t* core,
    uuid_t      device)
{
    NetInterfaceRef_t ref;
    return NetInterfaceTableFind(NetCoreGetInterfaces(core), device, 0, &ref) == OS_EOK;
}

// Tells if the interface of a device has the limited broadcast route.
static bool
HasBroadcastRoute(
    NetCore_t* core,
    uuid_t      device)
{
    NetAddress_t      everyone = { .Family = NET_FAMILY_IPV4, .Bytes = { 255, 255, 255, 255 } };
    NetInterfaceRef_t ref;
    NetRouteResult_t  result;

    if (NetInterfaceTableFind(NetCoreGetInterfaces(core), device, 0, &ref) != OS_EOK) {
        return false;
    }
    if (NetRouteTableLookup(NetCoreGetRoutes(core), &everyone, &result) != OS_EOK) {
        return false;
    }
    return !result.HasNextHop && result.Interface.Slot == ref.Slot && result.Interface.Generation == ref.Generation;
}

static bool
IsAttached(
    NetCore_t* core,
    uuid_t      device,
    uint64_t    instance)
{
    NetBindingRef_t binding;
    return NetInterfaceTableFindBinding(NetCoreGetInterfaces(core), device, 0, instance, &binding) == OS_EOK;
}

// The number of state reports the bridge refused because it had no binding left.
static uint64_t
Refused(
    NetCore_t* core)
{
    NetBridgeStats_t stats;

    NetBridgeGetStats(NetCoreGetBridge(core), &stats);
    return stats.LifecycleDropped;
}

static void
RemoveDone(void* context, const NetCommand_t* command, oserr_t status)
{
    *(oserr_t*)context = status;
}

// Removes the interface of a device through the command queue, and returns
// the status that the completion reported.
static oserr_t
Remove(
    NetCore_t* core,
    uuid_t      device)
{
    oserr_t      status = OS_EUNKNOWN;
    NetCommand_t command = {
        .Type = NET_COMMAND_REMOVE_INTERFACE, .Device = device, .Port = 0,
        .Completion = RemoveDone, .CompletionContext = &status
    };

    CHECK_OK(NetCoreSubmit(core, &command));
    Settle(core);
    return status;
}

static void
CheckIdle(
    NetCore_t* core)
{
    CHECK_OK(NetCoreShutdown(core));
    CHECK_OK(NetCoreDestroy(core));
}

// A closed instance keeps its binding for as long as its interface exists, so
// the physical removal of the device still reaches the interface. The binding
// goes back to the bridge after the removal.
static void
TestBindingIsKeptWhileInterfaceExists(void)
{
    NetCore_t* core = NewCore();
    uuid_t     device;

    Report(core, 1, 1, NET_ADAPTER_RUNNING);
    CHECK(IsAttached(core, 1, 1));
    Report(core, 1, 1, NET_ADAPTER_CLOSED);
    CHECK(HasInterface(core, 1) && !IsAttached(core, 1, 1));

    // The other devices take the bindings that are left. The bridge frees a
    // binding that was handed back when a new device needs one, so a binding
    // that went back too early would be lost here.
    for (device = 2; device <= MAX_PORTS; device++) {
        Report(core, device, device, NET_ADAPTER_RUNNING);
        CHECK(IsAttached(core, device, device));
    }
    CHECK(Refused(core) == 0);

    // Device 1 still holds its binding, so one more device does not fit.
    Report(core, 9, 9, NET_ADAPTER_RUNNING);
    CHECK(Refused(core) == 1 && !HasInterface(core, 9));

    // The removal finds the binding and takes the interface away. After that
    // the binding is free for the device that did not fit before.
    NetTestOnRemoved(NetCoreGetBridge(core), 1, 0, 1);
    Settle(core);
    CHECK(!HasInterface(core, 1));
    Report(core, 9, 9, NET_ADAPTER_RUNNING);
    CHECK(Refused(core) == 1 && IsAttached(core, 9, 9));
    CheckIdle(core);
}

// Removing the interface by command hands the binding of its closed instance
// back as well.
static void
TestRemoveCommandHandsBindingBack(void)
{
    NetCore_t* core = NewCore();
    uuid_t     device;

    Report(core, 1, 1, NET_ADAPTER_RUNNING);

    // The interface cannot go while its adapter is attached.
    CHECK_STATUS(OS_EBUSY, Remove(core, 1));
    Report(core, 1, 1, NET_ADAPTER_CLOSED);
    CHECK_OK(Remove(core, 1));
    CHECK(!HasInterface(core, 1));

    for (device = 2; device <= MAX_PORTS + 1; device++) {
        Report(core, device, device, NET_ADAPTER_RUNNING);
        CHECK(IsAttached(core, device, device));
    }
    CHECK(Refused(core) == 0);
    CheckIdle(core);
}

// An instance that ends before it got an interface has nothing that needs its
// binding, so the binding goes straight back. Far more of them than the bridge
// has bindings can come and go.
static void
TestBindingWithoutInterfaceIsHandedBack(void)
{
    NetCore_t* core = NewCore();
    uuid_t     device;

    for (device = 1; device <= MAX_PORTS * 10; device++) {
        Report(core, device, device, NET_ADAPTER_FAILED);
        CHECK(!HasInterface(core, device));
    }
    CHECK(Refused(core) == 0);
    CheckIdle(core);
}

// Every new instance on a device and port replaces what the list holds for
// that binding. Many failed instances in a row therefore use one entry, and
// the last one is still handed back when the interface is removed.
static void
TestReplacedInstancesUseOneEntry(void)
{
    NetCore_t* core = NewCore();
    uint64_t   instance;
    uuid_t     device;

    // More instances than the list has entries.
    for (instance = 1; instance <= NET_BRIDGE_MAX_PORTS * 3; instance++) {
        Report(core, 1, instance, NET_ADAPTER_RUNNING);
        CHECK(IsAttached(core, 1, instance));
        Report(core, 1, instance, NET_ADAPTER_FAILED);
        CHECK(HasInterface(core, 1) && !IsAttached(core, 1, instance));
    }

    // An instance that recovers is attached again, and its binding is no
    // longer waiting to be handed back.
    instance = NET_BRIDGE_MAX_PORTS * 3;
    Report(core, 1, instance, NET_ADAPTER_RUNNING);
    CHECK(IsAttached(core, 1, instance));
    Report(core, 1, instance, NET_ADAPTER_CLOSED);

    CHECK_OK(Remove(core, 1));
    for (device = 2; device <= MAX_PORTS + 1; device++) {
        Report(core, device, device, NET_ADAPTER_RUNNING);
        CHECK(IsAttached(core, device, device));
    }
    CHECK(Refused(core) == 0);
    CheckIdle(core);
}

// Tells if the interface of a device has this interface reference.
static bool
IsInterface(
    NetCore_t*               core,
    uuid_t                   device,
    const NetInterfaceRef_t* expected)
{
    NetInterfaceRef_t ref;

    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), device, 0, &ref));
    return ref.Slot == expected->Slot && ref.Generation == expected->Generation;
}

// A physical removal whose interface could not be removed is tried again with the next
// report of the device, whatever that report is. Here it already describes the instance
// that was discovered after the removal, which must get an interface of its own.
static void
TestFailedRemovalIsTriedAgain(void)
{
    NetCore_t*        core = NewCore();
    NetInterfaceRef_t old;

    Report(core, 1, 1, NET_ADAPTER_RUNNING);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), 1, 0, &old));

    g_failRemove = true;
    NetTestOnRemoved(NetCoreGetBridge(core), 1, 0, 1);
    Settle(core);
    CHECK(IsInterface(core, 1, &old) && !IsAttached(core, 1, 1));
    Report(core, 1, 2, NET_ADAPTER_RUNNING);
    CHECK(IsInterface(core, 1, &old) && !IsAttached(core, 1, 2));

    g_failRemove = false;
    Report(core, 1, 2, NET_ADAPTER_RUNNING);
    CHECK(IsAttached(core, 1, 2) && !IsInterface(core, 1, &old));

    // The removal was applied, so the reports that follow leave the new interface alone.
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), 1, 0, &old));
    Report(core, 1, 2, NET_ADAPTER_PRIME);
    CHECK(IsAttached(core, 1, 2) && IsInterface(core, 1, &old));
    CheckIdle(core);
}

// The device is found again before the worker has read the removal. The old interface
// still goes first, with the state that the old device had.
static void
TestRemovalBeforeRediscoveryIsKept(void)
{
    NetCore_t*         core = NewCore();
    NetAdapterStatus_t running = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    NetInterfaceRef_t  old;

    Report(core, 1, 1, NET_ADAPTER_RUNNING);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(core), 1, 0, &old));
    NetTestOnRemoved(NetCoreGetBridge(core), 1, 0, 1);
    NetTestOnState(NetCoreGetBridge(core), 1, 0, 2, &running);
    Settle(core);
    CHECK(IsAttached(core, 1, 2) && !IsInterface(core, 1, &old));
    CheckIdle(core);
}

// A new interface gets the route 255.255.255.255/32 without a next hop, and
// the route goes away with the interface.
static void
TestInterfaceHasBroadcastRoute(void)
{
    NetCore_t*       core = NewCore();
    NetAddress_t     everyone = { .Family = NET_FAMILY_IPV4, .Bytes = { 255, 255, 255, 255 } };
    NetRouteResult_t result;

    Report(core, 1, 1, NET_ADAPTER_RUNNING);
    CHECK(HasBroadcastRoute(core, 1));
    Report(core, 1, 1, NET_ADAPTER_CLOSED);
    CHECK_OK(Remove(core, 1));
    CHECK(!HasInterface(core, 1));
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(NetCoreGetRoutes(core), &everyone, &result));
    CheckIdle(core);
}

// An interface whose broadcast route cannot be added is removed again, so no
// interface is left without it. The next event of the device tries again.
static void
TestInterfaceWithoutRoomForBroadcastRoute(void)
{
    NetCore_t* core = NewCoreWithRoutes(1);

    Report(core, 1, 1, NET_ADAPTER_RUNNING);
    CHECK(HasBroadcastRoute(core, 1));

    // The table is full, so device 2 gets no interface.
    Report(core, 2, 2, NET_ADAPTER_RUNNING);
    CHECK(!HasInterface(core, 2));

    // Removing device 1 frees its route, and the next report of device 2
    // adds the interface with its route.
    Report(core, 1, 1, NET_ADAPTER_CLOSED);
    CHECK_OK(Remove(core, 1));
    Report(core, 2, 2, NET_ADAPTER_PRIME);
    Report(core, 2, 2, NET_ADAPTER_RUNNING);
    CHECK(HasBroadcastRoute(core, 2) && IsAttached(core, 2, 2));
    CheckIdle(core);
}

// What a module saw of the interfaces: the kinds of the events in order, and
// the entry and the time of the last one.
typedef struct EventLog {
    enum NetInterfaceEventKind Kinds[8];
    uint32_t                   Count;
    NetInterface_t             Last;
    uint64_t                   LastNow;
} EventLog_t;

static void
LogInterfaceEvent(void* context, uint64_t now, const NetInterfaceEvent_t* event)
{
    EventLog_t* log = context;

    CHECK(log->Count < 8);
    log->Kinds[log->Count++] = event->Kind;
    log->Last = event->Interface;
    log->LastNow = now;
}

// A module is told when an interface is added, gets or loses its adapter, and
// is removed, each time with the entry as the event describes it.
static void
TestModulesSeeInterfaceEvents(void)
{
    NetCore_t*  core = NewCore();
    EventLog_t  log = { 0 };
    NetModule_t module = { .Name = "event log", .Context = &log, .OnInterfaceEvent = LogInterfaceEvent };

    CHECK_OK(NetCoreAddModule(core, &module, NULL));

    // A first adapter makes the interface and is attached to it.
    Report(core, 1, 1, NET_ADAPTER_RUNNING);
    CHECK(log.Count == 2 && log.Kinds[0] == NET_INTERFACE_EVENT_ADDED && log.Kinds[1] == NET_INTERFACE_EVENT_ATTACHED);
    CHECK(log.Last.Config.Device == 1 && log.Last.Binding.InstanceId == 1 && log.LastNow != 0);

    // A new state of the same adapter is not an event.
    Report(core, 1, 1, NET_ADAPTER_PRIME);
    CHECK(log.Count == 2);

    // The driver is replaced: the old adapter is detached and the new one is
    // attached to the same interface.
    Report(core, 1, 2, NET_ADAPTER_RUNNING);
    CHECK(log.Count == 4 && log.Kinds[2] == NET_INTERFACE_EVENT_DETACHED && log.Kinds[3] == NET_INTERFACE_EVENT_ATTACHED);
    CHECK(log.Last.Binding.InstanceId == 2);

    // The adapter closes. The interface stays, without an adapter.
    Report(core, 1, 2, NET_ADAPTER_CLOSED);
    CHECK(log.Count == 5 && log.Kinds[4] == NET_INTERFACE_EVENT_DETACHED);
    CHECK(log.Last.Config.Device == 1 && log.Last.Binding.InstanceId == 0 && HasInterface(core, 1));

    // The interface is removed by command. The event still names it.
    CHECK_OK(Remove(core, 1));
    CHECK(log.Count == 6 && log.Kinds[5] == NET_INTERFACE_EVENT_REMOVED);
    CHECK(log.Last.Config.Device == 1 && !HasInterface(core, 1));
    CheckIdle(core);
}

// Reports the carrier of an adapter instance on port 0 of a device, and lets
// the worker apply it.
static void
ReportLink(
    NetCore_t* core,
    uuid_t     device,
    uint64_t   instance,
    bool       up)
{
    struct ctt_netadapter_link link = {
        .status = up ? CTT_NETADAPTER_LINK_STATUS_UP : CTT_NETADAPTER_LINK_STATUS_DOWN
    };

    NetTestOnLink(NetCoreGetBridge(core), device, 0, instance, &link);
    Settle(core);
}

// A module is told when the adapter of an interface comes to run with
// carrier and when it stops doing so, once per change, with the entry as it
// is after the change. A detach is DETACHED, without LINK_DOWN.
static void
TestModulesSeeLinkEvents(void)
{
    NetCore_t*  core = NewCore();
    EventLog_t  log = { 0 };
    NetModule_t module = { .Name = "event log", .Context = &log, .OnInterfaceEvent = LogInterfaceEvent };

    CHECK_OK(NetCoreAddModule(core, &module, NULL));

    // Running without carrier is no link yet.
    Report(core, 1, 1, NET_ADAPTER_RUNNING);
    CHECK(log.Count == 2 && log.Kinds[1] == NET_INTERFACE_EVENT_ATTACHED);

    // Carrier comes, and a second report of it changes nothing.
    ReportLink(core, 1, 1, true);
    CHECK(log.Count == 3 && log.Kinds[2] == NET_INTERFACE_EVENT_LINK_UP);
    CHECK(log.Last.Binding.CarrierUp && log.Last.Binding.AdapterState == NET_INTERFACE_ADAPTER_RUNNING);
    ReportLink(core, 1, 1, true);
    CHECK(log.Count == 3);

    // The adapter reports a state in which it does not run, and runs again.
    Report(core, 1, 1, NET_ADAPTER_PRIME);
    CHECK(log.Count == 4 && log.Kinds[3] == NET_INTERFACE_EVENT_LINK_DOWN);
    CHECK(log.Last.Binding.AdapterState == NET_INTERFACE_ADAPTER_UNAVAILABLE);
    Report(core, 1, 1, NET_ADAPTER_RUNNING);
    CHECK(log.Count == 5 && log.Kinds[4] == NET_INTERFACE_EVENT_LINK_UP);

    // The carrier goes and comes back.
    ReportLink(core, 1, 1, false);
    CHECK(log.Count == 6 && log.Kinds[5] == NET_INTERFACE_EVENT_LINK_DOWN && !log.Last.Binding.CarrierUp);
    ReportLink(core, 1, 1, true);
    CHECK(log.Count == 7 && log.Kinds[6] == NET_INTERFACE_EVENT_LINK_UP);

    // The adapter closes: DETACHED and nothing else.
    Report(core, 1, 1, NET_ADAPTER_CLOSED);
    CHECK(log.Count == 8 && log.Kinds[7] == NET_INTERFACE_EVENT_DETACHED);
    CheckIdle(core);
}

// What the modules of the pass-end test saw: the work items they ran, and
// the order and times of their OnPassEnd calls.
typedef struct PassLog {
    uint32_t WorkLeft;
    uint64_t LastWorkNow;
    uint32_t Calls;
    int      Order[8];
    uint64_t Now[8];
} PassLog_t;

typedef struct PassModule {
    PassLog_t* Log;
    int        Id;
} PassModule_t;

static bool
PassModuleHasWork(void* context, uint64_t now)
{
    return ((PassModule_t*)context)->Log->WorkLeft != 0;
}

static void
PassModuleRunOne(void* context, uint64_t now)
{
    PassLog_t* log = ((PassModule_t*)context)->Log;

    log->WorkLeft--;
    log->LastWorkNow = now;
}

static void
PassModuleEnd(void* context, uint64_t now)
{
    PassModule_t* module = context;
    PassLog_t*    log = module->Log;

    CHECK(log->Calls < 8);
    log->Order[log->Calls] = module->Id;
    log->Now[log->Calls] = now;
    log->Calls++;
}

// OnPassEnd runs once at the end of a pass that ran work, for every module
// that has it, in the order they were added. A pass without work ends no
// pass, and a module without the function is left out.
static void
TestModulesSeePassEnd(void)
{
    NetCore_t*   core = NewCore();
    PassLog_t    log = { 0 };
    PassModule_t first = { .Log = &log, .Id = 1 };
    PassModule_t second = { .Log = &log, .Id = 2 };
    PassModule_t third = { .Log = &log, .Id = 3 };
    NetModule_t  modules[3] = {
        { .Name = "first", .Context = &first, .OnPassEnd = PassModuleEnd,
          .Work = { .Context = &first, .HasWork = PassModuleHasWork, .RunOne = PassModuleRunOne } },
        { .Name = "second", .Context = &second },
        { .Name = "third", .Context = &third, .OnPassEnd = PassModuleEnd }
    };
    uint32_t     i;

    for (i = 0; i < 3; i++) {
        CHECK_OK(NetCoreAddModule(core, &modules[i], NULL));
    }

    // Nothing to do, so the pass ends no work.
    CHECK(!NetCoreRunPass(core));
    CHECK(log.Calls == 0);

    // Three items in one pass, then one call for each module with the
    // function, with a time no earlier than the last item.
    log.WorkLeft = 3;
    CHECK(!NetCoreRunPass(core));
    CHECK(log.WorkLeft == 0 && log.Calls == 2);
    CHECK(log.Order[0] == 1 && log.Order[1] == 3);
    CHECK(log.Now[0] == log.Now[1] && log.Now[0] > log.LastWorkNow);

    CHECK(!NetCoreRunPass(core));
    CHECK(log.Calls == 2);
    CheckIdle(core);
}

int
main(void)
{
    TestBindingIsKeptWhileInterfaceExists();
    TestRemoveCommandHandsBindingBack();
    TestBindingWithoutInterfaceIsHandedBack();
    TestReplacedInstancesUseOneEntry();
    TestRemovalBeforeRediscoveryIsKept();
    TestFailedRemovalIsTriedAgain();
    TestInterfaceHasBroadcastRoute();
    TestInterfaceWithoutRoomForBroadcastRoute();
    TestModulesSeeInterfaceEvents();
    TestModulesSeeLinkEvents();
    TestModulesSeePassEnd();
    printf("stack_lifecycle_test: ok\n");
    return 0;
}
