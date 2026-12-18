/**
 * Host tests for the interface table and the static route table.
 */

#include "net_test.h"
#include "routing/tables/address.h"
#include "routing/tables/route.h"
#include "base/packet/packet.h"

static NetInterfaceConfig_t
Config(
    uuid_t   device,
    uint32_t port)
{
    NetInterfaceConfig_t config = {
        .Kind = NET_INTERFACE_KIND_ADAPTER,
        .Device = device,
        .Port = port,
        .Mtu = 1500,
        .Framing = NET_LINK_FRAMING_ETHERNET,
        .ReceiveFilters = NET_RECEIVE_FILTER_UNICAST | NET_RECEIVE_FILTER_BROADCAST
    };
    return config;
}

static NetInterfaceAttach_t
Attach(
    uint64_t instance,
    uint32_t mtu)
{
    NetInterfaceAttach_t attach = {
        .InstanceId = instance,
        .Mtu = mtu,
        .Mac = { 2, 0, 0, 0, 0, (uint8_t)instance }
    };
    return attach;
}

// Attaches an adapter and makes the interface usable.
static NetBindingRef_t
BringUp(
    NetInterfaceTable_t*     table,
    const NetInterfaceRef_t* ref,
    uint64_t                 instance,
    uint32_t                 mtu)
{
    NetInterfaceAttach_t attach = Attach(instance, mtu);
    NetInterface_t       entry;
    NetBindingRef_t      binding;

    CHECK_OK(NetInterfaceTableAttach(table, ref, &attach, &binding));
    CHECK_OK(NetInterfaceTableSetAdapterState(table, &binding, NET_INTERFACE_ADAPTER_RUNNING));
    CHECK_OK(NetInterfaceTableSetCarrier(table, &binding, true));
    CHECK_OK(NetInterfaceTableSetAdminState(table, ref, true));
    CHECK_OK(NetInterfaceTableGet(table, ref, &entry));
    CHECK(NetInterfaceIsUsable(&entry));
    return binding;
}

static NetAddress_t
V4(
    uint8_t a,
    uint8_t b,
    uint8_t c,
    uint8_t d)
{
    NetAddress_t address = { .Family = NET_FAMILY_IPV4, .Bytes = { a, b, c, d } };
    return address;
}

static NetAddress_t
V6(
    const uint8_t* bytes,
    uint32_t       scope)
{
    NetAddress_t address = { .Family = NET_FAMILY_IPV6, .ZoneId = scope };
    memcpy(address.Bytes, bytes, 16);
    return address;
}

static NetRoute_t
Route(
    NetAddress_t      destination,
    uint8_t           prefix,
    NetInterfaceRef_t interfaceRef,
    uint32_t          metric)
{
    NetRoute_t route = {
        .Destination = destination,
        .PrefixLength = prefix,
        .Interface = interfaceRef,
        .Metric = metric
    };
    return route;
}

static void
TestInterfaceLifecycle(void)
{
    NetInterfaceTable_t* table;
    NetInterfaceRef_t    first;
    NetInterfaceRef_t    second;
    NetInterfaceRef_t    replaced;
    NetInterfaceRef_t    found;
    NetInterfaceConfig_t config = Config(1, 0);
    NetInterface_t       entry;

    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableCreate(0, &table));
    CHECK_OK(NetInterfaceTableCreate(2, &table));

    CHECK_OK(NetInterfaceTableAdd(table, &config, &first));
    CHECK(NetInterfaceRefIsValid(&first));
    CHECK_OK(NetInterfaceTableGet(table, &first, &entry));
    CHECK(!entry.AdminUp && !entry.Binding.CarrierUp && entry.Binding.InstanceId == 0);
    CHECK(entry.Binding.AdapterState == NET_INTERFACE_ADAPTER_UNAVAILABLE);
    CHECK(!NetInterfaceIsUsable(&entry));

    // The same device and port cannot be added twice, another port can.
    CHECK_STATUS(OS_EEXISTS, NetInterfaceTableAdd(table, &config, &second));
    config = Config(1, 1);
    CHECK_OK(NetInterfaceTableAdd(table, &config, &second));
    config = Config(3, 0);
    CHECK_STATUS(OS_EBUSY, NetInterfaceTableAdd(table, &config, &replaced));

    // Bad configurations are refused.
    config = Config(3, 0);
    config.Mtu = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableAdd(table, &config, &replaced));
    config.Mtu = 1500;
    config.Framing = NET_LINK_FRAMING_UNKNOWN;
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableAdd(table, &config, &replaced));
    config.Framing = NET_LINK_FRAMING_ETHERNET;
    config.Kind = NET_INTERFACE_KIND_NONE;
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableAdd(table, &config, &replaced));

    CHECK_OK(NetInterfaceTableFind(table, 1, 0, &found));
    CHECK(found.Slot == first.Slot && found.Generation == first.Generation);
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFind(table, 9, 0, &found));
    CHECK_OK(NetInterfaceTableSetMtu(table, &first, 9000));
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableSetMtu(table, &first, 0));
    CHECK_OK(NetInterfaceTableGet(table, &first, &entry));
    CHECK(entry.Config.Mtu == 9000);

    // A removed interface makes its references stale, and a slot that is used
    // again gets a new generation.
    CHECK_OK(NetInterfaceTableRemove(table, &first));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableGet(table, &first, &entry));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableRemove(table, &first));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableSetAdminState(table, &first, true));
    config = Config(1, 0);
    CHECK_OK(NetInterfaceTableAdd(table, &config, &replaced));
    CHECK(replaced.Slot == first.Slot && replaced.Generation != first.Generation);
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableGet(table, &first, &entry));

    NetInterfaceTableDestroy(table);
}

// The logical interface outlives the adapter. Its configuration stays when the
// driver is replaced, and everything that was prepared for the old adapter is
// stale.
static void
TestBindingLifecycle(void)
{
    NetInterfaceTable_t* table;
    NetInterfaceRef_t    eth0;
    NetInterfaceRef_t    eth1;
    NetInterfaceRef_t    found;
    NetInterfaceConfig_t config = Config(1, 0);
    NetInterfaceAttach_t attach;
    NetBindingRef_t      first;
    NetBindingRef_t      second;
    NetBindingRef_t      other;
    NetBindingRef_t      found_binding;
    NetInterface_t       entry;
    uint64_t             generation;

    CHECK_OK(NetInterfaceTableCreate(2, &table));
    CHECK_OK(NetInterfaceTableAdd(table, &config, &eth0));
    config = Config(2, 0);
    CHECK_OK(NetInterfaceTableAdd(table, &config, &eth1));
    CHECK_STATUS(OS_ENOTCONNECTED, NetInterfaceTableGetBinding(table, &eth0, &first));

    attach = Attach(100, 1400);
    CHECK_OK(NetInterfaceTableAttach(table, &eth0, &attach, &first));
    CHECK(first.Interface.Slot == eth0.Slot && first.Generation != 0);
    CHECK_OK(NetInterfaceTableGet(table, &eth0, &entry));
    CHECK(entry.Binding.InstanceId == 100 && entry.Config.Mtu == 1400 && entry.Config.Mac[5] == 100);
    CHECK(NetInterfaceHasBinding(&entry, &first));
    CHECK_OK(NetInterfaceTableGetBinding(table, &eth0, &other));
    CHECK(other.Generation == first.Generation);
    CHECK_OK(NetInterfaceTableFindBinding(table, 1, 0, 100, &found_binding));
    CHECK(found_binding.Generation == first.Generation);
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFindBinding(table, 1, 0, 101, &found_binding));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFindBinding(table, 2, 0, 100, &found_binding));

    // An instance is attached to one interface only, and an interface holds
    // one adapter. Failed calls change nothing.
    generation = NetInterfaceTableGetGeneration(table);
    CHECK_STATUS(OS_EBUSY, NetInterfaceTableAttach(table, &eth0, &attach, &other));
    attach = Attach(100, 1500);
    CHECK_STATUS(OS_EEXISTS, NetInterfaceTableAttach(table, &eth1, &attach, &other));
    attach = Attach(0, 1500);
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableAttach(table, &eth1, &attach, &other));
    attach = Attach(101, 0);
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableAttach(table, &eth1, &attach, &other));
    CHECK(NetInterfaceTableGetGeneration(table) == generation);

    // An interface with an adapter cannot be removed.
    CHECK_STATUS(OS_EBUSY, NetInterfaceTableRemove(table, &eth0));

    // The adapter reports its state through the binding.
    CHECK_OK(NetInterfaceTableSetAdapterState(table, &first, NET_INTERFACE_ADAPTER_RUNNING));
    CHECK_OK(NetInterfaceTableSetCarrier(table, &first, true));
    CHECK_OK(NetInterfaceTableSetAdminState(table, &eth0, true));
    CHECK_OK(NetInterfaceTableGet(table, &eth0, &entry));
    CHECK(NetInterfaceIsUsable(&entry));

    // Detaching keeps the administrative state, and drops carrier and adapter
    // state. The old binding is stale for every call.
    CHECK_OK(NetInterfaceTableDetach(table, &eth0));
    CHECK_STATUS(OS_ENOTCONNECTED, NetInterfaceTableDetach(table, &eth0));
    CHECK_OK(NetInterfaceTableGet(table, &eth0, &entry));
    CHECK(entry.AdminUp && entry.Binding.InstanceId == 0 && !entry.Binding.CarrierUp);
    CHECK(entry.Binding.AdapterState == NET_INTERFACE_ADAPTER_UNAVAILABLE);
    CHECK(!NetInterfaceIsUsable(&entry) && !NetInterfaceHasBinding(&entry, &first));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableSetCarrier(table, &first, true));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableSetAdapterState(table, &first, NET_INTERFACE_ADAPTER_RUNNING));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFindBinding(table, 1, 0, 100, &found_binding));
    CHECK_OK(NetInterfaceTableFind(table, 1, 0, &found));
    CHECK(found.Generation == eth0.Generation);

    // A replacement driver gets a new binding on the same interface. The old
    // binding stays stale, and the administrative state is still up.
    attach = Attach(200, 1500);
    CHECK_OK(NetInterfaceTableAttach(table, &eth0, &attach, &second));
    CHECK(second.Interface.Generation == first.Interface.Generation && second.Generation != first.Generation);
    CHECK_OK(NetInterfaceTableGet(table, &eth0, &entry));
    CHECK(entry.AdminUp && entry.Binding.InstanceId == 200 && !NetInterfaceIsUsable(&entry));
    CHECK(!NetInterfaceHasBinding(&entry, &first) && NetInterfaceHasBinding(&entry, &second));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableSetCarrier(table, &first, true));
    CHECK_OK(NetInterfaceTableSetCarrier(table, &second, true));

    // The instance of a detached adapter can be attached again, as a new binding.
    CHECK_OK(NetInterfaceTableDetach(table, &eth0));
    attach = Attach(100, 1500);
    CHECK_OK(NetInterfaceTableAttach(table, &eth0, &attach, &other));
    CHECK(other.Generation != first.Generation && other.Generation != second.Generation);

    // Once detached, the interface can be removed.
    CHECK_OK(NetInterfaceTableDetach(table, &eth0));
    CHECK_OK(NetInterfaceTableRemove(table, &eth0));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableDetach(table, &eth0));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableSetCarrier(table, &second, true));

    NetInterfaceTableDestroy(table);
}

// Loopback has no adapter and no hardware identity. It is usable once it is
// administratively up.
static void
TestLoopback(void)
{
    NetInterfaceTable_t* table;
    NetInterfaceRef_t    loopback;
    NetInterfaceRef_t    found;
    NetInterfaceConfig_t config = { .Kind = NET_INTERFACE_KIND_LOOPBACK, .Mtu = 65536 };
    NetInterfaceAttach_t attach = Attach(1, 1500);
    NetBindingRef_t      binding;
    NetInterface_t       entry;
    uint8_t              zero[NET_MAC_SIZE] = { 0 };

    CHECK_OK(NetInterfaceTableCreate(2, &table));

    config.Device = 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableAdd(table, &config, &loopback));
    config.Device = 0;
    config.Framing = NET_LINK_FRAMING_ETHERNET;
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableAdd(table, &config, &loopback));
    config.Framing = NET_LINK_FRAMING_UNKNOWN;
    CHECK_OK(NetInterfaceTableAdd(table, &config, &loopback));

    CHECK_OK(NetInterfaceTableGet(table, &loopback, &entry));
    CHECK(!NetInterfaceIsUsable(&entry));
    CHECK(memcmp(entry.Config.Mac, zero, NET_MAC_SIZE) == 0);
    CHECK_OK(NetInterfaceTableSetAdminState(table, &loopback, true));
    CHECK_OK(NetInterfaceTableGet(table, &loopback, &entry));
    CHECK(NetInterfaceIsUsable(&entry));

    // It is not found by a hardware identity, never takes an adapter and a
    // device with the same zero identity gets its own interface.
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableFind(table, 0, 0, &found));
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableAttach(table, &loopback, &attach, &binding));
    CHECK_STATUS(OS_ENOTCONNECTED, NetInterfaceTableGetBinding(table, &loopback, &binding));
    config = Config(0, 0);
    CHECK_OK(NetInterfaceTableAdd(table, &config, &found));
    CHECK(found.Slot != loopback.Slot);
    CHECK_OK(NetInterfaceTableFind(table, 0, 0, &found));
    CHECK(found.Slot != loopback.Slot);

    NetInterfaceTableDestroy(table);
}

static void
TestInterfaceGenerationExhaustion(void)
{
    NetInterfaceTable_t* table;
    NetInterfaceRef_t    ref;
    NetInterfaceRef_t    other;
    NetInterfaceConfig_t config = Config(1, 0);

    CHECK_OK(NetInterfaceTableCreate(1, &table));
    CHECK_OK(NetInterfaceTableAdd(table, &config, &ref));
    CHECK_OK(NetInterfaceTableRemove(table, &ref));

    // Run the only slot up to its last generation by adding and removing.
    {
        uint64_t guard;
        for (guard = 0; guard < 1000; guard++) {
            CHECK_OK(NetInterfaceTableAdd(table, &config, &ref));
            CHECK_OK(NetInterfaceTableRemove(table, &ref));
        }
    }
    CHECK_OK(NetInterfaceTableAdd(table, &config, &other));
    CHECK(other.Generation > 1000);
    NetInterfaceTableDestroy(table);
}

static void
TestRouteSelection(void)
{
    NetInterfaceTable_t* interfaces;
    NetRouteTable_t*     routes;
    NetInterfaceRef_t    eth0;
    NetInterfaceRef_t    eth1;
    NetInterfaceConfig_t config;
    NetRoute_t           route;
    NetRouteResult_t     result;
    NetAddress_t         destination;
    uint64_t             generation;

    CHECK_OK(NetInterfaceTableCreate(4, &interfaces));
    config = Config(1, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth0));
    config = Config(2, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth1));
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableCreate(NULL, 4, &routes));
    CHECK_OK(NetRouteTableCreate(interfaces, 6, &routes));

    destination = V4(10, 1, 2, 3);
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(routes, &destination, &result));

    // Default route, then a network and a host route. The longest prefix wins.
    route = Route(V4(0, 0, 0, 0), 0, eth0, 100);
    route.HasNextHop = true;
    route.NextHop = V4(10, 0, 0, 1);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    route = Route(V4(10, 1, 0, 0), 16, eth1, 10);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    route = Route(V4(10, 1, 2, 3), 32, eth0, 50);
    CHECK_OK(NetRouteTableAdd(routes, &route));

    destination = V4(10, 1, 2, 3);
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth0.Slot && result.Metric == 50 && !result.HasNextHop);
    destination = V4(10, 1, 9, 9);
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth1.Slot);
    destination = V4(8, 8, 8, 8);
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.HasNextHop && result.NextHop.Bytes[3] == 1 && result.Interface.Slot == eth0.Slot);

    // The same prefix: the lower metric wins, then the route added first.
    route = Route(V4(172, 16, 0, 0), 12, eth0, 30);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    route = Route(V4(172, 16, 0, 0), 12, eth1, 20);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    destination = V4(172, 17, 1, 1);
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth1.Slot && result.Metric == 20);
    route = Route(V4(172, 16, 0, 0), 12, eth0, 20);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth1.Slot);

    // The result is a copy. A change to the table does not alter it.
    generation = NetRouteTableGetGeneration(routes);
    CHECK(result.ConfigGeneration == generation);
    route = Route(V4(172, 16, 0, 0), 12, eth1, 20);
    CHECK_OK(NetRouteTableRemove(routes, &route));
    CHECK(NetRouteTableGetGeneration(routes) == generation + 1);
    CHECK(result.ConfigGeneration == generation);
    CHECK_STATUS(OS_ENOENT, NetRouteTableRemove(routes, &route));
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Metric == 20 && result.Interface.Slot == eth0.Slot);

    // Removing an interface makes its routes stale. They are skipped at once
    // and can be removed in one step.
    CHECK_OK(NetInterfaceTableRemove(interfaces, &eth0));
    destination = V4(10, 1, 2, 3);
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth1.Slot);
    destination = V4(8, 8, 8, 8);
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(routes, &destination, &result));
    CHECK(NetRouteTableRemoveInterface(routes, &eth0) == 4);
    CHECK(NetRouteTableRemoveInterface(routes, &eth0) == 0);

    // A route cannot be added through a stale interface.
    route = Route(V4(1, 0, 0, 0), 8, eth0, 1);
    CHECK_STATUS(OS_ENOENT, NetRouteTableAdd(routes, &route));

    NetRouteTableDestroy(routes);
    NetInterfaceTableDestroy(interfaces);
}

static void
TestRouteValidation(void)
{
    NetInterfaceTable_t* interfaces;
    NetRouteTable_t*     routes;
    NetInterfaceRef_t    eth0;
    NetInterfaceConfig_t config = Config(1, 0);
    NetRoute_t           route;
    NetAddress_t         bad;
    NetRouteResult_t     result;
    uint8_t              six[16] = { 0x20, 0x01, 0x0D, 0xB8 };

    CHECK_OK(NetInterfaceTableCreate(1, &interfaces));
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth0));
    CHECK_OK(NetRouteTableCreate(interfaces, 2, &routes));

    route = Route(V4(10, 0, 0, 0), 33, eth0, 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));
    // Bits beyond the prefix must be zero.
    route = Route(V4(10, 0, 0, 1), 24, eth0, 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));
    route = Route(V4(10, 0, 0, 0), 6, eth0, 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));
    // Unused bytes of an IPv4 address must be zero, and the family known.
    bad = V4(10, 0, 0, 0);
    bad.Bytes[9] = 1;
    route = Route(bad, 8, eth0, 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));
    bad = V4(10, 0, 0, 0);
    bad.Family = NET_FAMILY_NONE;
    route = Route(bad, 8, eth0, 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableLookup(routes, &bad, &result));
    // A next hop needs the family of its destination.
    route = Route(V4(10, 0, 0, 0), 8, eth0, 1);
    route.HasNextHop = true;
    route.NextHop = V6(six, 0);
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));

    route = Route(V4(10, 0, 0, 0), 8, eth0, 1);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    CHECK_STATUS(OS_EEXISTS, NetRouteTableAdd(routes, &route));
    route.Metric = 2;
    CHECK_OK(NetRouteTableAdd(routes, &route));
    route.Metric = 3;
    CHECK_STATUS(OS_EBUSY, NetRouteTableAdd(routes, &route));

    NetRouteTableDestroy(routes);
    NetInterfaceTableDestroy(interfaces);
}

static void
TestIpv6Scope(void)
{
    NetInterfaceTable_t* interfaces;
    NetRouteTable_t*     routes;
    NetInterfaceRef_t    eth0;
    NetInterfaceRef_t    eth1;
    NetInterfaceConfig_t config;
    NetRoute_t           route;
    NetRouteResult_t     result;
    NetAddress_t         destination;
    uint8_t              linkLocal[16] = { 0xFE, 0x80 };
    uint8_t              peer[16] = { 0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5 };
    uint8_t              global[16] = { 0x20, 0x01, 0x0D, 0xB8 };
    uint8_t              host[16] = { 0x20, 0x01, 0x0D, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9 };

    CHECK_OK(NetInterfaceTableCreate(2, &interfaces));
    config = Config(1, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth0));
    config = Config(2, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth1));
    CHECK_OK(NetRouteTableCreate(interfaces, 4, &routes));

    // A link-local prefix exists once for each interface, with its own scope.
    route = Route(V6(linkLocal, 1), 10, eth0, 1);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    route = Route(V6(linkLocal, 2), 10, eth1, 1);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    route = Route(V6(global, 0), 32, eth0, 1);
    CHECK_OK(NetRouteTableAdd(routes, &route));

    destination = V6(peer, 2);
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth1.Slot);
    destination = V6(peer, 1);
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth0.Slot);
    // fec0::/10 is outside fe80::/10, which a prefix check on whole bytes would miss.
    {
        uint8_t siteLocal[16] = { 0xFE, 0xC0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5 };
        destination = V6(siteLocal, 0);
        CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(routes, &destination, &result));
    }
    // Without a zone, or with an unknown zone, no link-local route applies.
    destination = V6(peer, 0);
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(routes, &destination, &result));
    destination = V6(peer, 7);
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(routes, &destination, &result));
    destination = V6(host, 0);
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth0.Slot);

    // The families never match each other.
    destination = V4(10, 0, 0, 1);
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(routes, &destination, &result));

    NetRouteTableDestroy(routes);
    NetInterfaceTableDestroy(interfaces);
}

static void
TestAddressZones(void)
{
    const uint8_t scoped[3][16] = {
        { 0xFE, 0x80 }, { 0xFF, 0x01 }, { 0xFF, 0x02 }
    };
    const uint8_t unscoped[3][16] = {
        { 0x20, 0x01, 0x0D, 0xB8 }, { 0xFF, 0x0E },
        { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }
    };
    NetAddress_t address;
    NetAddress_t before;
    uint32_t     i;

    CHECK(!NetAddressIsValid(NULL));
    for (i = 0; i < 3; i++) {
        address = V6(scoped[i], 0);
        CHECK(NetAddressIsValid(&address) && NetAddressNeedsZone(&address));
        before = address;
        CHECK_STATUS(OS_EINVALPARAMS, NetAddressNormalizeZone(&address, 0));
        CHECK(memcmp(&address, &before, sizeof(address)) == 0);
        CHECK_OK(NetAddressNormalizeZone(&address, 7));
        CHECK(address.ZoneId == 7);
        CHECK_OK(NetAddressNormalizeZone(&address, 7));
        before = address;
        CHECK_STATUS(OS_EINVALPARAMS, NetAddressNormalizeZone(&address, 8));
        CHECK(memcmp(&address, &before, sizeof(address)) == 0);
    }

    // Interface-local multicast and loopback share a source ranking, but only
    // the multicast address names an interface zone.
    address = V6(scoped[1], 0);
    CHECK(NetAddressGetScope(&address) == NET_SCOPE_HOST);
    for (i = 0; i < 3; i++) {
        address = V6(unscoped[i], 0);
        CHECK(NetAddressIsValid(&address) && !NetAddressNeedsZone(&address));
        CHECK_OK(NetAddressNormalizeZone(&address, 7));
        CHECK(address.ZoneId == 0);
        address.ZoneId = 7;
        CHECK(!NetAddressIsValid(&address));
        before = address;
        CHECK_STATUS(OS_EINVALPARAMS, NetAddressNormalizeZone(&address, 7));
        CHECK(memcmp(&address, &before, sizeof(address)) == 0);
    }
    address = V4(169, 254, 1, 1);
    CHECK(!NetAddressNeedsZone(&address));
    address.ZoneId = 7;
    CHECK(!NetAddressIsValid(&address));
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressNormalizeZone(&address, 7));
}

static void
TestRouteZones(void)
{
    const uint8_t scoped[3][16] = {
        { 0xFE, 0x80 }, { 0xFF, 0x01 }, { 0xFF, 0x02 }
    };
    const uint8_t gateway[16] = { 0xFE, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    const uint8_t global[16] = { 0x20, 0x01, 0x0D, 0xB8 };
    NetInterfaceTable_t* interfaces;
    NetRouteTable_t*     routes;
    NetInterfaceConfig_t config = Config(1, 0);
    NetInterfaceRef_t    eth0;
    NetInterfaceRef_t    eth1;
    NetInterface_t       entry0;
    NetInterface_t       entry1;
    NetRoute_t           route;
    NetRoute_t           explicitRoute;
    NetRouteResult_t     result;
    NetAddress_t         destination;
    uint64_t             generation;
    uint32_t             i;

    CHECK_OK(NetInterfaceTableCreate(2, &interfaces));
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth0));
    config = Config(2, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth1));
    CHECK_OK(NetInterfaceTableGet(interfaces, &eth0, &entry0));
    CHECK_OK(NetInterfaceTableGet(interfaces, &eth1, &entry1));
    CHECK_OK(NetRouteTableCreate(interfaces, 4, &routes));

    for (i = 0; i < 3; i++) {
        // An omitted destination zone is filled once at admission. The same
        // route can then be found and removed using either form of the key.
        route = Route(V6(scoped[i], 0), i == 0 ? 10 : 16, eth0, 1);
        CHECK_OK(NetRouteTableAdd(routes, &route));
        CHECK(route.Destination.ZoneId == 0);
        destination = V6(scoped[i], entry0.ZoneId);
        destination.Bytes[15] = 5;
        CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
        CHECK(result.Interface.Slot == eth0.Slot);
        explicitRoute = route;
        explicitRoute.Destination.ZoneId = entry0.ZoneId;
        CHECK_STATUS(OS_EEXISTS, NetRouteTableAdd(routes, &explicitRoute));

        generation = NetRouteTableGetGeneration(routes);
        explicitRoute.Destination.ZoneId = entry1.ZoneId;
        CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &explicitRoute));
        CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableRemove(routes, &explicitRoute));
        CHECK(NetRouteTableGetGeneration(routes) == generation);
        CHECK_OK(NetRouteTableRemove(routes, &route));
        CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(routes, &destination, &result));
        CHECK_OK(NetRouteTableAdd(routes, &route));
        explicitRoute.Destination.ZoneId = entry0.ZoneId;
        CHECK_OK(NetRouteTableRemove(routes, &explicitRoute));
    }

    route = Route(V6(global, 0), 32, eth0, 1);
    route.HasNextHop = true;
    route.NextHop = V6(gateway, entry1.ZoneId);
    generation = NetRouteTableGetGeneration(routes);
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));
    CHECK(NetRouteTableGetGeneration(routes) == generation);
    route.NextHop.ZoneId = 0;
    CHECK_OK(NetRouteTableAdd(routes, &route));
    destination = V6(global, 0);
    destination.Bytes[15] = 5;
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.HasNextHop && result.NextHop.ZoneId == entry0.ZoneId);
    CHECK(route.NextHop.ZoneId == 0);
    CHECK_OK(NetRouteTableRemove(routes, &route));

    // A global address never carries an interface zone, whether it is the
    // destination, the next hop or the address passed to a lookup.
    route.NextHop = V6(global, entry0.ZoneId);
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));
    route.HasNextHop = false;
    route.Destination.ZoneId = entry0.ZoneId;
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableAdd(routes, &route));
    destination.ZoneId = entry0.ZoneId;
    CHECK_STATUS(OS_EINVALPARAMS, NetRouteTableLookup(routes, &destination, &result));
    NetRouteTableDestroy(routes);
    NetInterfaceTableDestroy(interfaces);
}

// The raw lookup only looks at prefixes. The path selection also needs an
// interface that frames can leave through, so a route through a down interface
// does not hide a usable one.
static void
TestPathSelection(void)
{
    NetInterfaceTable_t* interfaces;
    NetRouteTable_t*     routes;
    NetInterfaceRef_t    eth0;
    NetInterfaceRef_t    eth1;
    NetInterfaceConfig_t config;
    NetRoute_t           route;
    NetRouteResult_t     result;
    NetPath_t            path;
    NetBindingRef_t      first;
    NetBindingRef_t      second;
    NetAddress_t         destination = V4(8, 8, 8, 8);

    CHECK_OK(NetInterfaceTableCreate(2, &interfaces));
    config = Config(1, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth0));
    config = Config(2, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth1));
    CHECK_OK(NetRouteTableCreate(interfaces, 4, &routes));

    // Without a matching route the destination network cannot be reached. The
    // raw lookup only says that nothing was found.
    CHECK_STATUS(OS_ENETUNREACH, NetPathSelect(routes, &destination, &path));
    CHECK_STATUS(OS_ENOENT, NetRouteTableLookup(routes, &destination, &result));

    route = Route(V4(0, 0, 0, 0), 0, eth0, 1);
    CHECK_OK(NetRouteTableAdd(routes, &route));
    route = Route(V4(0, 0, 0, 0), 0, eth1, 2);
    CHECK_OK(NetRouteTableAdd(routes, &route));

    // Nothing is usable yet. The raw lookup still answers, the path does not.
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth0.Slot);
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetPathSelect(routes, &destination, &path));

    // Only the second interface is up. It is chosen, with its own MTU and the
    // binding it has now.
    second = BringUp(interfaces, &eth1, 2, 1280);
    CHECK_OK(NetPathSelect(routes, &destination, &path));
    CHECK(path.Interface.Slot == eth1.Slot && path.Mtu == 1280 && path.Metric == 2);
    // The raw lookup does not look at the state of an interface. It still
    // answers with the better route, whose interface is down.
    CHECK_OK(NetRouteTableLookup(routes, &destination, &result));
    CHECK(result.Interface.Slot == eth0.Slot && result.Metric == 1);
    CHECK(path.Binding.Interface.Slot == eth1.Slot && path.Binding.Generation == second.Generation);
    CHECK(NetPathIsCurrent(routes, &path));

    // The better route becomes usable too. Any change makes the old path stale.
    CHECK_OK(NetInterfaceTableSetAdminState(interfaces, &eth0, true));
    CHECK(!NetPathIsCurrent(routes, &path));
    first = BringUp(interfaces, &eth0, 1, 1500);
    CHECK_OK(NetPathSelect(routes, &destination, &path));
    CHECK(path.Interface.Slot == eth0.Slot && path.Mtu == 1500 && path.Binding.Generation == first.Generation);

    // A replaced driver keeps the routes of the interface. The path is stale
    // as soon as the old adapter is gone, and unusable until the new one has
    // carrier. It then carries the new binding.
    CHECK(NetPathIsCurrent(routes, &path));
    CHECK_OK(NetInterfaceTableDetach(interfaces, &eth0));
    CHECK(!NetPathIsCurrent(routes, &path));
    CHECK_OK(NetPathSelect(routes, &destination, &path));
    CHECK(path.Interface.Slot == eth1.Slot);
    first = BringUp(interfaces, &eth0, 3, 1500);
    CHECK_OK(NetPathSelect(routes, &destination, &path));
    CHECK(path.Interface.Slot == eth0.Slot && path.Binding.Generation == first.Generation);
    CHECK(first.Generation != second.Generation);

    // A route change makes it stale as well, and a destination without a route
    // is not the same as one without a usable interface.
    CHECK(NetPathIsCurrent(routes, &path));
    route = Route(V4(0, 0, 0, 0), 0, eth0, 1);
    CHECK_OK(NetRouteTableRemove(routes, &route));
    CHECK(!NetPathIsCurrent(routes, &path));
    {
        NetAddress_t scoped = V4(8, 8, 8, 8);
        scoped.ZoneId = 5;
        CHECK_STATUS(OS_EINVALPARAMS, NetPathSelect(routes, &scoped, &path));
    }
    NetRouteTableDestroy(routes);
    NetInterfaceTableDestroy(interfaces);
}

// The helpers that compare references and addresses, and the IPv4 address
// rules that ARP and IPv4 share.
static void
TestReferenceAndAddressHelpers(void)
{
    static const uint8_t host[NET_IPV4_SIZE] = { 10, 0, 2, 15 };
    static const uint8_t unspecified[NET_IPV4_SIZE] = { 0, 0, 0, 0 };
    static const uint8_t broadcast[NET_IPV4_SIZE] = { 255, 255, 255, 255 };
    static const uint8_t multicast[NET_IPV4_SIZE] = { 224, 0, 0, 1 };
    static const uint8_t loopback[NET_IPV4_SIZE] = { 127, 0, 0, 1 };
    NetInterfaceRef_t    first = { .Slot = 3, .Generation = 7 };
    NetInterfaceRef_t    same = { .Slot = 3, .Generation = 7 };
    NetInterfaceRef_t    otherSlot = { .Slot = 4, .Generation = 7 };
    NetInterfaceRef_t    otherGeneration = { .Slot = 3, .Generation = 8 };
    NetAddress_t         address;
    NetAddress_t         other;

    // A reference only equals one with the same slot and the same generation.
    CHECK(NetInterfaceRefEquals(&first, &same));
    CHECK(!NetInterfaceRefEquals(&first, &otherSlot));
    CHECK(!NetInterfaceRefEquals(&first, &otherGeneration));

    CHECK(NetAddressGetBits(NET_FAMILY_IPV4) == 32);
    CHECK(NetAddressGetBits(NET_FAMILY_IPV6) == 128);
    CHECK(NetAddressGetBits(NET_FAMILY_NONE) == 0);

    // The address made from packet bytes is valid: the unused bytes and the
    // zone are zero, also when the value held something else before.
    memset(&address, 0xEE, sizeof(address));
    NetAddressFromIpv4(host, &address);
    CHECK(address.Family == NET_FAMILY_IPV4 && address.ZoneId == 0);
    CHECK(memcmp(address.Bytes, host, NET_IPV4_SIZE) == 0);
    CHECK(NetAddressIsValid(&address));

    // Equal addresses have the same family, bytes and zone.
    NetAddressFromIpv4(host, &other);
    CHECK(NetAddressEquals(&address, &other));
    other.Bytes[3]++;
    CHECK(!NetAddressEquals(&address, &other));
    NetAddressFromIpv4(host, &other);
    other.Family = NET_FAMILY_IPV6;
    CHECK(!NetAddressEquals(&address, &other));
    NetAddressFromIpv4(host, &other);
    other.ZoneId = 1;
    CHECK(!NetAddressEquals(&address, &other));

    // The address of one host is not unspecified, broadcast or multicast.
    CHECK(NetAddressIsUnicast(&address) && !NetAddressIsLoopback(&address));
    NetAddressFromIpv4(unspecified, &address);
    CHECK(!NetAddressIsUnicast(&address));
    NetAddressFromIpv4(broadcast, &address);
    CHECK(!NetAddressIsUnicast(&address) && NetAddressIsLimitedBroadcast(&address));
    NetAddressFromIpv4(multicast, &address);
    CHECK(!NetAddressIsUnicast(&address) && !NetAddressIsLimitedBroadcast(&address));
    // Only all four bytes of 255 are the limited broadcast address.
    NetAddressFromIpv4(broadcast, &address);
    address.Bytes[3] = 254;
    CHECK(NetAddressIsUnicast(&address) && !NetAddressIsLimitedBroadcast(&address));
    NetAddressFromIpv4(host, &address);
    CHECK(!NetAddressIsLimitedBroadcast(&address));
    NetAddressFromIpv4(unspecified, &address);
    CHECK(!NetAddressIsLimitedBroadcast(&address));
    // A loopback address is the address of one host, but never leaves it.
    NetAddressFromIpv4(loopback, &address);
    CHECK(NetAddressIsUnicast(&address) && NetAddressIsLoopback(&address));

    // IPv6: "::" and ff02::1 are not unicast, "::1" is the loopback address,
    // and an address that ends in four 0xFF bytes is not a broadcast address.
    memset(&address, 0, sizeof(address));
    address.Family = NET_FAMILY_IPV6;
    CHECK(!NetAddressIsUnicast(&address) && !NetAddressIsLoopback(&address));
    address.Bytes[NET_IPV6_SIZE - 1] = 1;
    CHECK(NetAddressIsUnicast(&address) && NetAddressIsLoopback(&address));
    address.Bytes[0] = 0xFF;
    address.Bytes[1] = 0x02;
    CHECK(!NetAddressIsUnicast(&address) && !NetAddressIsLoopback(&address));
    memset(address.Bytes, 0xFF, NET_IPV4_SIZE);
    address.Bytes[0] = 0x20;
    CHECK(NetAddressIsUnicast(&address));
    // IPv6 has no broadcast address, whatever its first four bytes are.
    memset(&address, 0, sizeof(address));
    address.Family = NET_FAMILY_IPV6;
    memset(address.Bytes, 0xFF, NET_IPV4_SIZE);
    CHECK(!NetAddressIsLimitedBroadcast(&address));
}

// Makes a sealed packet of a few bytes that arrived through a binding.
static NetPacketRef_t
MakeReceived(
    NetPacketContext_t*    packets,
    const NetBindingRef_t* binding)
{
    static const uint8_t bytes[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    NetPacketRef_t       packet = NET_PACKET_REF_INVALID;

    CHECK_OK(NetPacketCreate(packets, 0, &packet));
    CHECK_OK(NetPacketAppendCopy(packets, &packet, bytes, sizeof(bytes)));
    CHECK_OK(NetPacketSetOrigin(packets, &packet, binding, false, 0, NET_LINK_FRAMING_ETHERNET));
    CHECK_OK(NetPacketSeal(packets, &packet));
    return packet;
}

// The interface a packet arrived on is only given out while the adapter that
// delivered the packet is still attached and the interface is usable.
static void
TestArrivalInterface(void)
{
    NetInterfaceTable_t* interfaces;
    NetPacketContext_t*  packets;
    NetPacketConfig_t    packetConfig;
    NetInterfaceConfig_t config = Config(1, 0);
    NetInterfaceRef_t    eth0;
    NetInterfaceRef_t    eth1;
    NetBindingRef_t      first;
    NetBindingRef_t      second;
    NetBindingRef_t      none = { 0 };
    NetInterface_t       entry;
    NetPacketRef_t       packet;
    NetPacketRef_t       other;
    NetPacketRef_t       released;

    NetPacketConfigDefault(&packetConfig);
    CHECK_OK(NetPacketContextCreate(&packetConfig, &packets));
    CHECK_OK(NetInterfaceTableCreate(2, &interfaces));
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth0));
    config = Config(2, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth1));
    first = BringUp(interfaces, &eth0, 10, 1500);
    second = BringUp(interfaces, &eth1, 11, 1400);

    // A packet names its own interface, with the values that interface has now.
    packet = MakeReceived(packets, &first);
    other = MakeReceived(packets, &second);
    memset(&entry, 0, sizeof(entry));
    CHECK_OK(NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    CHECK(NetInterfaceRefEquals(&entry.Self, &eth0) && entry.Config.Mtu == 1500 && entry.Config.Mac[5] == 10);
    CHECK(NetInterfaceHasBinding(&entry, &first));
    CHECK_OK(NetInterfaceTableGetArrival(interfaces, packets, &other, &entry));
    CHECK(NetInterfaceRefEquals(&entry.Self, &eth1) && entry.Config.Mtu == 1400);
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableGetArrival(interfaces, packets, &packet, NULL));

    // An interface that cannot carry frames now is not given out: it is
    // administratively down, has no carrier, or its adapter does not run. The
    // entry of the caller is left as it was.
    CHECK_OK(NetInterfaceTableSetAdminState(interfaces, &eth0, false));
    CHECK_STATUS(OS_ENOTCONNECTED, NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    CHECK(NetInterfaceRefEquals(&entry.Self, &eth1));
    CHECK_OK(NetInterfaceTableSetAdminState(interfaces, &eth0, true));
    CHECK_OK(NetInterfaceTableSetCarrier(interfaces, &first, false));
    CHECK_STATUS(OS_ENOTCONNECTED, NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    CHECK_OK(NetInterfaceTableSetCarrier(interfaces, &first, true));
    CHECK_OK(NetInterfaceTableSetAdapterState(interfaces, &first, NET_INTERFACE_ADAPTER_STOPPED));
    CHECK_STATUS(OS_ENOTCONNECTED, NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    CHECK_OK(NetInterfaceTableSetAdapterState(interfaces, &first, NET_INTERFACE_ADAPTER_RUNNING));
    CHECK_OK(NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));

    // The adapter is detached, and a new one is attached and brought up. The
    // packet came through the old one and is not attributed to the new one.
    CHECK_OK(NetInterfaceTableDetach(interfaces, &eth0));
    CHECK_STATUS(OS_ENOTCONNECTED, NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    first = BringUp(interfaces, &eth0, 12, 1500);
    CHECK_STATUS(OS_ENOTCONNECTED, NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    CHECK_OK(NetPacketRelease(packets, &packet));
    packet = MakeReceived(packets, &first);
    CHECK_OK(NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    CHECK(entry.Config.Mac[5] == 12);

    // The interface is removed while the packet waits.
    CHECK_OK(NetInterfaceTableDetach(interfaces, &eth0));
    CHECK_OK(NetInterfaceTableRemove(interfaces, &eth0));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    CHECK_OK(NetPacketRelease(packets, &packet));

    // A packet without an origin names no interface. A packet that cannot be
    // read reports the error of the packet layer.
    packet = MakeReceived(packets, &none);
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));
    released = packet;
    CHECK_OK(NetPacketRelease(packets, &packet));
    CHECK_STATUS(OS_ENOENT, NetInterfaceTableGetArrival(interfaces, packets, &released, &entry));
    CHECK_STATUS(OS_EINVALPARAMS, NetInterfaceTableGetArrival(interfaces, packets, &packet, &entry));

    CHECK_OK(NetPacketRelease(packets, &other));
    CHECK_OK(NetPacketContextDestroy(packets));
    NetInterfaceTableDestroy(interfaces);
}

// An address counts as assigned to an interface while it is on that interface
// and its state allows its use: preferred or deprecated, lifetimes included.
static void
TestAddressAssignedTo(void)
{
    NetInterfaceTable_t*  interfaces;
    NetAddressTable_t*    addresses;
    NetInterfaceConfig_t  config = Config(1, 0);
    NetInterfaceRef_t     eth0;
    NetInterfaceRef_t     eth1;
    NetInterfaceAddress_t value;
    NetAddressRef_t       ref;
    NetAddressRef_t       tentative;
    NetAddress_t          address = V4(10, 0, 0, 1);
    NetAddress_t          unknown = V4(10, 0, 0, 9);
    NetAddress_t          checked = V4(10, 0, 0, 2);
    NetAddress_t          zoned = V4(10, 0, 0, 1);

    CHECK_OK(NetInterfaceTableCreate(2, &interfaces));
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth0));
    config = Config(2, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth1));
    CHECK_OK(NetAddressTableCreate(interfaces, 4, &addresses));

    // Nothing is assigned yet.
    CHECK(!NetAddressTableIsAssignedTo(addresses, &address, &eth0, 100));

    value = (NetInterfaceAddress_t) {
        .Address = address, .PrefixLength = 24, .Interface = eth0, .State = NET_ADDRESS_PREFERRED,
        .PreferredUntil = 1000, .ValidUntil = 2000
    };
    CHECK_OK(NetAddressTableAdd(addresses, &value, &ref));
    value.Address = checked;
    value.State = NET_ADDRESS_TENTATIVE;
    CHECK_OK(NetAddressTableAdd(addresses, &value, &tentative));

    // The address is assigned to its own interface only. The state of the
    // interface plays no part here, and eth0 is not even up.
    CHECK(NetAddressTableIsAssignedTo(addresses, &address, &eth0, 100));
    CHECK(!NetAddressTableIsAssignedTo(addresses, &address, &eth1, 100));
    CHECK(!NetAddressTableIsAssignedTo(addresses, &unknown, &eth0, 100));

    // The whole address value is compared, and an IPv4 address has no zone.
    zoned.ZoneId = 1;
    CHECK(!NetAddressTableIsAssignedTo(addresses, &zoned, &eth0, 100));

    // A deprecated address is still assigned. One whose valid lifetime is
    // over is not, without anyone changing the entry.
    CHECK(NetAddressTableIsAssignedTo(addresses, &address, &eth0, 999));
    CHECK(NetAddressTableIsAssignedTo(addresses, &address, &eth0, 1000));
    CHECK(NetAddressTableIsAssignedTo(addresses, &address, &eth0, 1999));
    CHECK(!NetAddressTableIsAssignedTo(addresses, &address, &eth0, 2000));

    // An address that is still being checked for duplicates is not assigned
    // yet. It is once the check is over, and no longer when it is invalid.
    CHECK(!NetAddressTableIsAssignedTo(addresses, &checked, &eth0, 100));
    CHECK_OK(NetAddressTableSetState(addresses, &tentative, NET_ADDRESS_PREFERRED));
    CHECK(NetAddressTableIsAssignedTo(addresses, &checked, &eth0, 100));
    CHECK_OK(NetAddressTableSetState(addresses, &tentative, NET_ADDRESS_DEPRECATED));
    CHECK(NetAddressTableIsAssignedTo(addresses, &checked, &eth0, 100));
    CHECK_OK(NetAddressTableSetState(addresses, &tentative, NET_ADDRESS_INVALID));
    CHECK(!NetAddressTableIsAssignedTo(addresses, &checked, &eth0, 100));

    // A removed address is assigned to nobody.
    CHECK_OK(NetAddressTableRemove(addresses, &ref));
    CHECK(!NetAddressTableIsAssignedTo(addresses, &address, &eth0, 100));

    NetAddressTableDestroy(addresses);
    NetInterfaceTableDestroy(interfaces);
}

// The directed broadcast of a subnet: the network bits of a member and every
// host bit set, for prefixes up to 30 bits. A /31 and a /32 have none, and
// neither has IPv6.
static void
TestDirectedBroadcastAddress(void)
{
    NetAddress_t member = V4(10, 1, 2, 3);
    NetAddress_t address;

    address = V4(10, 255, 255, 255);
    CHECK(NetAddressIsDirectedBroadcast(&address, &member, 8));
    CHECK(!NetAddressIsDirectedBroadcast(&address, &member, 16));
    address = V4(10, 1, 255, 255);
    CHECK(NetAddressIsDirectedBroadcast(&address, &member, 16));
    address = V4(10, 1, 2, 255);
    CHECK(NetAddressIsDirectedBroadcast(&address, &member, 24));
    CHECK(!NetAddressIsDirectedBroadcast(&address, &member, 30));
    // Another network with every host bit set is not the broadcast of this one.
    address = V4(10, 1, 3, 255);
    CHECK(!NetAddressIsDirectedBroadcast(&address, &member, 24));
    // One host bit clear.
    address = V4(10, 1, 2, 254);
    CHECK(!NetAddressIsDirectedBroadcast(&address, &member, 24));
    // A /30 holds .0 to .3, and .3 is its broadcast.
    address = V4(10, 1, 2, 3);
    member = V4(10, 1, 2, 1);
    CHECK(NetAddressIsDirectedBroadcast(&address, &member, 30));
    CHECK(!NetAddressIsDirectedBroadcast(&address, &member, 31));
    CHECK(!NetAddressIsDirectedBroadcast(&address, &member, 32));
    member.Family = NET_FAMILY_IPV6;
    CHECK(!NetAddressIsDirectedBroadcast(&address, &member, 24));
    member.Family = NET_FAMILY_IPV4;
    address.Family = NET_FAMILY_IPV6;
    CHECK(!NetAddressIsDirectedBroadcast(&address, &member, 24));
}

// The address table finds the directed broadcast of a usable IPv4 address of
// one interface, and nothing for another interface, a /31, a /32 or an
// address whose lifetime is over.
static void
TestAddressDirectedBroadcast(void)
{
    NetInterfaceTable_t*  interfaces;
    NetAddressTable_t*    addresses;
    NetInterfaceConfig_t  config = Config(1, 0);
    NetInterfaceRef_t     eth0;
    NetInterfaceRef_t     eth1;
    NetInterfaceAddress_t value;
    NetAddressRef_t       ref;
    NetAddress_t          subnet8 = V4(10, 255, 255, 255);
    NetAddress_t          subnet24 = V4(192, 168, 1, 255);
    NetAddress_t          subnet30 = V4(172, 16, 0, 3);
    NetAddress_t          pair = V4(172, 16, 1, 1);
    NetAddress_t          single = V4(172, 16, 2, 7);

    CHECK_OK(NetInterfaceTableCreate(2, &interfaces));
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth0));
    config = Config(2, 0);
    CHECK_OK(NetInterfaceTableAdd(interfaces, &config, &eth1));
    CHECK_OK(NetAddressTableCreate(interfaces, 8, &addresses));

    value = (NetInterfaceAddress_t) {
        .Address = V4(10, 0, 0, 1), .PrefixLength = 8, .Interface = eth0, .State = NET_ADDRESS_PREFERRED,
        .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    CHECK_OK(NetAddressTableAdd(addresses, &value, &ref));
    value.Address = V4(192, 168, 1, 10);
    value.PrefixLength = 24;
    value.PreferredUntil = 1000;
    value.ValidUntil = 2000;
    CHECK_OK(NetAddressTableAdd(addresses, &value, &ref));
    value.Address = V4(172, 16, 0, 1);
    value.PrefixLength = 30;
    value.PreferredUntil = NET_TIME_NONE;
    value.ValidUntil = NET_TIME_NONE;
    CHECK_OK(NetAddressTableAdd(addresses, &value, &ref));
    value.Address = V4(172, 16, 1, 0);
    value.PrefixLength = 31;
    CHECK_OK(NetAddressTableAdd(addresses, &value, &ref));
    value.Address = V4(172, 16, 2, 7);
    value.PrefixLength = 32;
    CHECK_OK(NetAddressTableAdd(addresses, &value, &ref));

    CHECK(NetAddressTableIsDirectedBroadcast(addresses, &subnet8, &eth0, 100));
    CHECK(NetAddressTableIsDirectedBroadcast(addresses, &subnet24, &eth0, 100));
    CHECK(NetAddressTableIsDirectedBroadcast(addresses, &subnet30, &eth0, 100));
    CHECK(!NetAddressTableIsDirectedBroadcast(addresses, &pair, &eth0, 100));
    CHECK(!NetAddressTableIsDirectedBroadcast(addresses, &single, &eth0, 100));
    CHECK(!NetAddressTableIsDirectedBroadcast(addresses, &subnet24, &eth1, 100));
    // The address of the /24 is no longer valid at 2000, so its subnet has no
    // broadcast here any more.
    CHECK(NetAddressTableIsDirectedBroadcast(addresses, &subnet24, &eth0, 1999));
    CHECK(!NetAddressTableIsDirectedBroadcast(addresses, &subnet24, &eth0, 2000));

    NetAddressTableDestroy(addresses);
    NetInterfaceTableDestroy(interfaces);
}

int
main(void)
{
    TestReferenceAndAddressHelpers();
    TestDirectedBroadcastAddress();
    TestAddressDirectedBroadcast();
    TestInterfaceLifecycle();
    TestBindingLifecycle();
    TestLoopback();
    TestInterfaceGenerationExhaustion();
    TestRouteSelection();
    TestRouteValidation();
    TestIpv6Scope();
    TestAddressZones();
    TestRouteZones();
    TestPathSelection();
    TestArrivalInterface();
    TestAddressAssignedTo();
    printf("interface_route_test: ok\n");
    return 0;
}
