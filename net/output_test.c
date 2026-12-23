/**
 * Host tests for the address table, source selection and the IP output engine.
 */

#include "net_test.h"
#include "routing/output/output.h"
#include "routing/output/output-private.h"
#include "base/packet/checksum.h"
#include <unistd.h>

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
    uint8_t  first,
    uint8_t  second,
    uint8_t  last,
    uint32_t zone)
{
    NetAddress_t address = { .Family = NET_FAMILY_IPV6, .ZoneId = zone };
    address.Bytes[0] = first;
    address.Bytes[1] = second;
    address.Bytes[15] = last;
    return address;
}

static NetInterfaceRef_t
AddInterface(
    NetInterfaceTable_t* table,
    uuid_t               device)
{
    NetInterfaceConfig_t config = {
        .Kind = NET_INTERFACE_KIND_ADAPTER, .Device = device, .Mtu = 1500,
        .Framing = NET_LINK_FRAMING_ETHERNET
    };
    NetInterfaceRef_t ref;
    CHECK_OK(NetInterfaceTableAdd(table, &config, &ref));
    return ref;
}

// Attaches an adapter and makes the interface usable.
static NetBindingRef_t
BringUp(
    NetInterfaceTable_t*     table,
    const NetInterfaceRef_t* ref,
    uint64_t                 instance,
    uint32_t                 mtu)
{
    NetInterfaceAttach_t attach = { .InstanceId = instance, .Mtu = mtu };
    NetBindingRef_t      binding;

    CHECK_OK(NetInterfaceTableAttach(table, ref, &attach, &binding));
    CHECK_OK(NetInterfaceTableSetAdapterState(table, &binding, NET_INTERFACE_ADAPTER_RUNNING));
    CHECK_OK(NetInterfaceTableSetCarrier(table, &binding, true));
    CHECK_OK(NetInterfaceTableSetAdminState(table, ref, true));
    return binding;
}

static NetAddressRef_t
AddAddress(
    NetAddressTable_t*       table,
    const NetInterfaceRef_t* interfaceRef,
    NetAddress_t             address,
    uint8_t                  prefix,
    enum NetAddressState     state,
    uint64_t                 preferredUntil,
    uint64_t                 validUntil)
{
    NetInterfaceAddress_t value = {
        .Address = address, .PrefixLength = prefix, .Interface = *interfaceRef, .State = state,
        .PreferredUntil = preferredUntil, .ValidUntil = validUntil
    };
    NetAddressRef_t ref;
    CHECK_OK(NetAddressTableAdd(table, &value, &ref));
    return ref;
}

static NetRoute_t
Route(
    NetAddress_t             destination,
    uint8_t                  prefix,
    const NetInterfaceRef_t* interfaceRef,
    uint32_t                 metric)
{
    NetRoute_t route = { .Destination = destination, .PrefixLength = prefix, .Interface = *interfaceRef, .Metric = metric };
    return route;
}

static bool
IsSame(
    NetAddress_t a,
    NetAddress_t b)
{
    return a.Family == b.Family && a.ZoneId == b.ZoneId && memcmp(a.Bytes, b.Bytes, NET_IPV6_SIZE) == 0;
}

typedef struct World {
    NetInterfaceTable_t* Interfaces;
    NetRouteTable_t*     Routes;
    NetAddressTable_t*   Addresses;
} World_t;

static World_t
NewWorld(void)
{
    World_t world;
    CHECK_OK(NetInterfaceTableCreate(4, &world.Interfaces));
    CHECK_OK(NetRouteTableCreate(world.Interfaces, 8, &world.Routes));
    CHECK_OK(NetAddressTableCreate(world.Interfaces, 8, &world.Addresses));
    return world;
}

static void
DestroyWorld(
    World_t* world)
{
    NetAddressTableDestroy(world->Addresses);
    NetRouteTableDestroy(world->Routes);
    NetInterfaceTableDestroy(world->Interfaces);
}

static void
TestScopes(void)
{
    NetAddress_t loopback6 = V6(0, 0, 1, 0);
    NetAddress_t linkLocal = V6(0xFE, 0x80, 5, 0);
    NetAddress_t siteLocal = V6(0xFE, 0xC0, 5, 0);
    NetAddress_t multicastLink = V6(0xFF, 0x02, 1, 0);
    NetAddress_t multicastGlobal = V6(0xFF, 0x0E, 1, 0);
    NetAddress_t multicastHost = V6(0xFF, 0x01, 1, 0);

    CHECK(NetAddressGetScope(&loopback6) == NET_SCOPE_HOST);
    CHECK(NetAddressGetScope(&linkLocal) == NET_SCOPE_LINK && NetAddressNeedsZone(&linkLocal));
    CHECK(NetAddressGetScope(&siteLocal) == NET_SCOPE_GLOBAL && !NetAddressNeedsZone(&siteLocal));
    CHECK(NetAddressGetScope(&multicastLink) == NET_SCOPE_LINK && NetAddressNeedsZone(&multicastLink));
    CHECK(NetAddressGetScope(&multicastGlobal) == NET_SCOPE_GLOBAL);
    CHECK(NetAddressGetScope(&multicastHost) == NET_SCOPE_HOST);
    {
        NetAddress_t loopback4 = V4(127, 0, 0, 1);
        NetAddress_t linkLocal4 = V4(169, 254, 1, 1);
        NetAddress_t control = V4(224, 0, 0, 5);
        NetAddress_t global4 = V4(10, 0, 0, 1);
        CHECK(NetAddressGetScope(&loopback4) == NET_SCOPE_HOST);
        CHECK(NetAddressGetScope(&linkLocal4) == NET_SCOPE_LINK && !NetAddressNeedsZone(&linkLocal4));
        CHECK(NetAddressGetScope(&control) == NET_SCOPE_LINK);
        CHECK(NetAddressGetScope(&global4) == NET_SCOPE_GLOBAL);
    }
}

static void
TestAddressTable(void)
{
    World_t               world = NewWorld();
    NetInterfaceRef_t     eth0 = AddInterface(world.Interfaces, 1);
    NetInterfaceRef_t     eth1 = AddInterface(world.Interfaces, 2);
    NetInterface_t        entry0;
    NetInterface_t        entry1;
    NetInterfaceAddress_t value;
    NetAddressRef_t       ref;
    NetAddressRef_t       other;
    NetAddressEntry_t     found;
    uint64_t              generation;

    CHECK_OK(NetInterfaceTableGet(world.Interfaces, &eth0, &entry0));
    CHECK_OK(NetInterfaceTableGet(world.Interfaces, &eth1, &entry1));
    CHECK(entry0.ZoneId != 0 && entry1.ZoneId != 0 && entry0.ZoneId != entry1.ZoneId);
    {
        NetAddressTable_t* none;
        CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableCreate(world.Interfaces, 0, &none));
    }

    // A link-local address takes the zone of its interface, and the same
    // address on another interface is a different entry.
    ref = AddAddress(world.Addresses, &eth0, V6(0xFE, 0x80, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    CHECK_OK(NetAddressTableGet(world.Addresses, &ref, &found));
    CHECK(found.Value.Address.ZoneId == entry0.ZoneId);
    other = AddAddress(world.Addresses, &eth1, V6(0xFE, 0x80, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    CHECK_OK(NetAddressTableGet(world.Addresses, &other, &found));
    CHECK(found.Value.Address.ZoneId == entry1.ZoneId);
    {
        NetAddress_t query = V6(0xFE, 0x80, 1, entry1.ZoneId);
        CHECK_OK(NetAddressTableFindLocal(world.Addresses, &query, &found));
        CHECK(found.Self.Slot == other.Slot && found.Value.Interface.Slot == eth1.Slot);
        query.ZoneId = 0;
        CHECK_STATUS(OS_ENOENT, NetAddressTableFindLocal(world.Addresses, &query, &found));
    }

    // Bad addresses are refused, and a refused add changes nothing.
    generation = NetAddressTableGetGeneration(world.Addresses);
    value = (NetInterfaceAddress_t) { .Address = V4(10, 0, 0, 1), .PrefixLength = 24, .Interface = eth0, .State = NET_ADDRESS_PREFERRED,
                                      .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE };
    value.PrefixLength = 33;
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.PrefixLength = 24;
    value.Address = V4(0, 0, 0, 0);
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.Address = V4(224, 0, 0, 9);
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.Address = V4(10, 0, 0, 1);
    value.Address.ZoneId = 3;
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.Address.ZoneId = 0;
    value.Address.Bytes[7] = 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.Address.Bytes[7] = 0;
    value.State = NET_ADDRESS_INVALID;
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.State = NET_ADDRESS_PREFERRED;
    value.PreferredUntil = 200;
    value.ValidUntil = 100;
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.PreferredUntil = NET_TIME_NONE;
    value.ValidUntil = 100;
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.PreferredUntil = NET_TIME_NONE;
    value.ValidUntil = NET_TIME_NONE;
    {
        NetAddress_t wrongZone = V6(0xFE, 0x80, 7, entry1.ZoneId);
        NetInterfaceAddress_t link = value;
        link.Address = wrongZone;
        CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableAdd(world.Addresses, &link, &ref));
    }
    value.Interface.Generation += 5;
    CHECK_STATUS(OS_ENOENT, NetAddressTableAdd(world.Addresses, &value, &ref));
    value.Interface = eth0;
    CHECK(NetAddressTableGetGeneration(world.Addresses) == generation);

    CHECK_OK(NetAddressTableAdd(world.Addresses, &value, &ref));
    CHECK_STATUS(OS_EEXISTS, NetAddressTableAdd(world.Addresses, &value, &other));
    value.Interface = eth1;
    CHECK_STATUS(OS_EEXISTS, NetAddressTableAdd(world.Addresses, &value, &other));

    // The lifetimes decide the state at a time, without any change of the entry.
    CHECK_OK(NetAddressTableSetLifetimes(world.Addresses, &ref, 500, 900));
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableSetLifetimes(world.Addresses, &ref, 900, 500));
    CHECK_OK(NetAddressTableGet(world.Addresses, &ref, &found));
    CHECK(NetAddressEntryGetEffectiveState(&found.Value, 499) == NET_ADDRESS_PREFERRED);
    CHECK(NetAddressEntryGetEffectiveState(&found.Value, 500) == NET_ADDRESS_DEPRECATED);
    CHECK(NetAddressEntryGetEffectiveState(&found.Value, 900) == NET_ADDRESS_INVALID);
    CHECK(NetAddressEntryGetNextChange(&found.Value, 100) == 500);
    CHECK(NetAddressEntryGetNextChange(&found.Value, 500) == 900);
    CHECK(NetAddressEntryGetNextChange(&found.Value, 900) == NET_TIME_NONE);
    CHECK_OK(NetAddressTableSetState(world.Addresses, &ref, NET_ADDRESS_TENTATIVE));
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableSetState(world.Addresses, &ref, NET_ADDRESS_NONE));
    CHECK_OK(NetAddressTableGet(world.Addresses, &ref, &found));
    CHECK(NetAddressEntryGetEffectiveState(&found.Value, 0) == NET_ADDRESS_TENTATIVE);
    CHECK(NetAddressEntryGetNextChange(&found.Value, 0) == NET_TIME_NONE);

    // Removal makes the reference stale, and an interface takes its addresses.
    CHECK_OK(NetAddressTableRemove(world.Addresses, &ref));
    CHECK_STATUS(OS_ENOENT, NetAddressTableRemove(world.Addresses, &ref));
    CHECK_STATUS(OS_ENOENT, NetAddressTableGet(world.Addresses, &ref, &found));
    CHECK(NetAddressTableRemoveInterface(world.Addresses, &eth1) == 1);
    CHECK(NetAddressTableRemoveInterface(world.Addresses, &eth1) == 0);
    CHECK(NetAddressTableRemoveInterface(world.Addresses, &eth0) == 1);

    DestroyWorld(&world);
}

static NetAddress_t
Source(
    NetAddressTable_t*       table,
    const NetInterfaceRef_t* interfaceRef,
    NetAddress_t             destination,
    const NetAddress_t*      required,
    uint64_t                 now,
    oserr_t                  expected)
{
    NetAddressEntry_t source;
    NetAddress_t      none = { 0 };
    CHECK_STATUS(expected, NetAddressTableSelectSource(table, interfaceRef, &destination, required, now, &source));
    return expected == OS_EOK ? source.Value.Address : none;
}

// The rules of RFC 6724 section 5 that the table implements, in order.
static void
TestSourceSelection(void)
{
    World_t           world = NewWorld();
    NetInterfaceRef_t eth0 = AddInterface(world.Interfaces, 1);
    NetInterfaceRef_t eth1 = AddInterface(world.Interfaces, 2);
    NetInterface_t    entry0;
    NetAddressRef_t   deprecated;
    NetAddress_t      chosen;
    NetAddress_t      required;

    CHECK_OK(NetInterfaceTableGet(world.Interfaces, &eth0, &entry0));
    CHECK_STATUS(OS_EINVALPARAMS, NetAddressTableSelectSource(NULL, &eth0, &(NetAddress_t){ 0 }, NULL, 0, &(NetAddressEntry_t){ 0 }));

    // Nothing to choose from.
    (void)Source(world.Addresses, &eth0, V4(10, 1, 1, 1), NULL, 0, OS_ENOENT);

    // The longest common prefix, and the first added on a tie.
    AddAddress(world.Addresses, &eth0, V4(192, 168, 1, 5), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    AddAddress(world.Addresses, &eth0, V4(10, 9, 0, 5), 16, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    AddAddress(world.Addresses, &eth1, V4(10, 1, 1, 77), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    chosen = Source(world.Addresses, &eth0, V4(10, 9, 3, 3), NULL, 0, OS_EOK);
    CHECK(IsSame(chosen, V4(10, 9, 0, 5)));
    chosen = Source(world.Addresses, &eth0, V4(8, 8, 8, 8), NULL, 0, OS_EOK);
    CHECK(IsSame(chosen, V4(10, 9, 0, 5)) || IsSame(chosen, V4(192, 168, 1, 5)));
    chosen = Source(world.Addresses, &eth0, V4(172, 16, 0, 1), NULL, 0, OS_EOK);
    CHECK(IsSame(chosen, V4(192, 168, 1, 5)));
    // Only the addresses of the interface are candidates, and only of the family.
    chosen = Source(world.Addresses, &eth1, V4(10, 9, 3, 3), NULL, 0, OS_EOK);
    CHECK(IsSame(chosen, V4(10, 1, 1, 77)));
    (void)Source(world.Addresses, &eth1, V6(0x20, 0x01, 1, 0), NULL, 0, OS_ENOENT);

    // Rule 1: the address of the destination itself.
    chosen = Source(world.Addresses, &eth0, V4(192, 168, 1, 5), NULL, 0, OS_EOK);
    CHECK(IsSame(chosen, V4(192, 168, 1, 5)));

    // Rule 3: a deprecated address only when nothing else fits, and it becomes
    // deprecated at the end of its preferred lifetime.
    deprecated = AddAddress(world.Addresses, &eth0, V4(10, 9, 3, 1), 16, NET_ADDRESS_PREFERRED, 1000, NET_TIME_NONE);
    chosen = Source(world.Addresses, &eth0, V4(10, 9, 3, 3), NULL, 999, OS_EOK);
    CHECK(IsSame(chosen, V4(10, 9, 3, 1)));
    chosen = Source(world.Addresses, &eth0, V4(10, 9, 3, 3), NULL, 1000, OS_EOK);
    CHECK(IsSame(chosen, V4(10, 9, 0, 5)));
    CHECK_OK(NetAddressTableSetState(world.Addresses, &deprecated, NET_ADDRESS_DEPRECATED));
    chosen = Source(world.Addresses, &eth0, V4(10, 9, 3, 3), NULL, 0, OS_EOK);
    CHECK(IsSame(chosen, V4(10, 9, 0, 5)));

    // An invalid or tentative address is never a source.
    CHECK_OK(NetAddressTableSetState(world.Addresses, &deprecated, NET_ADDRESS_TENTATIVE));
    chosen = Source(world.Addresses, &eth0, V4(10, 9, 3, 3), NULL, 0, OS_EOK);
    CHECK(IsSame(chosen, V4(10, 9, 0, 5)));
    CHECK_OK(NetAddressTableSetState(world.Addresses, &deprecated, NET_ADDRESS_DEPRECATED));
    CHECK_OK(NetAddressTableSetLifetimes(world.Addresses, &deprecated, 1, 2));
    (void)Source(world.Addresses, &eth1, V4(10, 9, 3, 3), NULL, 5, OS_EOK);

    // A bound source is the only candidate, and it has to be usable.
    required = V4(192, 168, 1, 5);
    chosen = Source(world.Addresses, &eth0, V4(10, 9, 3, 3), &required, 0, OS_EOK);
    CHECK(IsSame(chosen, required));
    (void)Source(world.Addresses, &eth1, V4(10, 9, 3, 3), &required, 0, OS_ENOENT);
    required = V4(10, 9, 3, 1);
    (void)Source(world.Addresses, &eth0, V4(10, 9, 3, 3), &required, 10, OS_ENOENT);

    // Rule 2: the smallest scope that still reaches the destination. A link
    // scope address is for link scope destinations only, and is preferred there.
    AddAddress(world.Addresses, &eth0, V6(0xFE, 0x80, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    AddAddress(world.Addresses, &eth0, V6(0x20, 0x01, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    chosen = Source(world.Addresses, &eth0, V6(0xFE, 0x80, 9, entry0.ZoneId), NULL, 0, OS_EOK);
    CHECK(chosen.Bytes[0] == 0xFE && chosen.ZoneId == entry0.ZoneId);
    chosen = Source(world.Addresses, &eth0, V6(0x20, 0x01, 9, 0), NULL, 0, OS_EOK);
    CHECK(chosen.Bytes[0] == 0x20);
    // A bound link scope source does not reach a global destination either.
    required = V6(0xFE, 0x80, 1, entry0.ZoneId);
    (void)Source(world.Addresses, &eth0, V6(0x20, 0x01, 9, 0), &required, 0, OS_ENOENT);

    DestroyWorld(&world);
}

static void
TestResolveTarget(void)
{
    World_t           world = NewWorld();
    NetInterfaceRef_t eth0 = AddInterface(world.Interfaces, 1);
    NetInterfaceRef_t eth1 = AddInterface(world.Interfaces, 2);
    NetInterface_t    entry0;
    NetInterface_t    entry1;
    NetOutputTarget_t target;
    uint32_t          scope;

    CHECK_OK(NetInterfaceTableGet(world.Interfaces, &eth0, &entry0));
    CHECK_OK(NetInterfaceTableGet(world.Interfaces, &eth1, &entry1));

    // A global destination needs no zone, and refuses one.
    target = (NetOutputTarget_t) { .Destination = V4(10, 0, 0, 1) };
    CHECK_OK(NetOutputResolveTarget(world.Interfaces, &target));
    CHECK(!target.HasInterface);
    target.Destination.ZoneId = 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputResolveTarget(world.Interfaces, &target));

    // A link scope destination names its interface by zone, which gets pinned.
    target = (NetOutputTarget_t) { .Destination = V6(0xFE, 0x80, 5, entry1.ZoneId) };
    CHECK_OK(NetOutputResolveTarget(world.Interfaces, &target));
    CHECK(target.HasInterface && target.Interface.Slot == eth1.Slot);

    // It needs a zone or an interface, and an interface supplies the zone.
    target = (NetOutputTarget_t) { .Destination = V6(0xFE, 0x80, 5, 0) };
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputResolveTarget(world.Interfaces, &target));
    target.HasInterface = true;
    target.Interface = eth0;
    CHECK_OK(NetOutputResolveTarget(world.Interfaces, &target));
    CHECK(target.Destination.ZoneId == entry0.ZoneId);

    // The zone and the interface cannot disagree, and a zone must exist.
    target = (NetOutputTarget_t) { .Destination = V6(0xFE, 0x80, 5, entry1.ZoneId), .HasInterface = true, .Interface = eth0 };
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputResolveTarget(world.Interfaces, &target));
    target = (NetOutputTarget_t) { .Destination = V6(0xFE, 0x80, 5, 99) };
    CHECK_STATUS(OS_ENOENT, NetOutputResolveTarget(world.Interfaces, &target));

    // A link scope source pins the interface for a destination without a zone,
    // whichever of the two carries the zone.
    target = (NetOutputTarget_t) {
        .Destination = V6(0xFE, 0x80, 5, 0), .HasSource = true, .Source = V6(0xFE, 0x80, 1, entry1.ZoneId)
    };
    CHECK_OK(NetOutputResolveTarget(world.Interfaces, &target));
    CHECK(target.Interface.Slot == eth1.Slot && target.Destination.ZoneId == entry1.ZoneId);
    target = (NetOutputTarget_t) {
        .Destination = V6(0xFE, 0x80, 5, entry0.ZoneId), .HasSource = true, .Source = V6(0xFE, 0x80, 1, entry1.ZoneId)
    };
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputResolveTarget(world.Interfaces, &target));

    // Both interface-local and link-local multicast use the selected interface
    // zone, even though they have different source address rankings.
    for (scope = 1; scope <= 2; scope++) {
        target = (NetOutputTarget_t) { .Destination = V6(0xFF, (uint8_t)scope, 1, entry1.ZoneId) };
        CHECK_OK(NetOutputResolveTarget(world.Interfaces, &target));
        CHECK(target.HasInterface && target.Interface.Slot == eth1.Slot);
        target = (NetOutputTarget_t) { .Destination = V6(0xFF, (uint8_t)scope, 1, 0) };
        CHECK_STATUS(OS_EINVALPARAMS, NetOutputResolveTarget(world.Interfaces, &target));
        target.HasInterface = true;
        target.Interface = eth0;
        CHECK_OK(NetOutputResolveTarget(world.Interfaces, &target));
        CHECK(target.Destination.ZoneId == entry0.ZoneId);
        target.Destination.ZoneId = entry1.ZoneId;
        CHECK_STATUS(OS_EINVALPARAMS, NetOutputResolveTarget(world.Interfaces, &target));
    }

    // A pinned interface that is gone is refused.
    target = (NetOutputTarget_t) { .Destination = V4(10, 0, 0, 1), .HasInterface = true, .Interface = eth0 };
    CHECK_OK(NetInterfaceTableRemove(world.Interfaces, &eth0));
    CHECK_STATUS(OS_ENOENT, NetOutputResolveTarget(world.Interfaces, &target));
    target = (NetOutputTarget_t) { .Destination = V6(0xFE, 0x80, 5, entry0.ZoneId) };
    CHECK_STATUS(OS_ENOENT, NetOutputResolveTarget(world.Interfaces, &target));

    DestroyWorld(&world);
}

// The route and the source are chosen together, so a route whose interface has
// no source for the destination never wins, however good it looks.
static void
TestJointSelection(void)
{
    World_t           world = NewWorld();
    NetInterfaceRef_t eth0 = AddInterface(world.Interfaces, 1);
    NetInterfaceRef_t eth1 = AddInterface(world.Interfaces, 2);
    NetBindingRef_t   binding0 = BringUp(world.Interfaces, &eth0, 10, 1500);
    NetBindingRef_t   binding1 = BringUp(world.Interfaces, &eth1, 11, 1400);
    NetInterface_t    entry1;
    NetOutputTarget_t target = { .Destination = V4(8, 8, 8, 8) };
    NetOutputChoice_t choice;
    NetRoute_t        route;
    NetAddressRef_t   address1;

    CHECK_OK(NetInterfaceTableGet(world.Interfaces, &eth1, &entry1));
    route = Route(V4(0, 0, 0, 0), 0, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(0, 0, 0, 0), 0, &eth1, 5);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));

    // The better route has no address, so it cannot be used.
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    address1 = AddAddress(world.Addresses, &eth1, V4(10, 0, 1, 2), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Path.Interface.Slot == eth1.Slot && IsSame(choice.Source, V4(10, 0, 1, 2)));
    CHECK(choice.SourceRef.Slot == address1.Slot && choice.SourceChange == NET_TIME_NONE);
    CHECK(choice.Path.Binding.Generation == binding1.Generation && choice.EffectiveMtu == 1400);
    CHECK(choice.AddressGeneration == NetAddressTableGetGeneration(world.Addresses));

    // Once the better route has an address, it is chosen with that address.
    AddAddress(world.Addresses, &eth0, V4(192, 168, 0, 9), 24, NET_ADDRESS_PREFERRED, 700, 800);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Path.Interface.Slot == eth0.Slot && IsSame(choice.Source, V4(192, 168, 0, 9)));
    CHECK(choice.Path.Binding.Generation == binding0.Generation && choice.SourceChange == 700);

    // The lifetime runs out: the address becomes deprecated and then unusable,
    // and the choice moves to the other interface without any change of a table.
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 750, &choice));
    CHECK(choice.Path.Interface.Slot == eth0.Slot && choice.SourceChange == 800);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 800, &choice));
    CHECK(choice.Path.Interface.Slot == eth1.Slot);

    // An interface that the caller insists on, and a source that it insists on.
    target.HasInterface = true;
    target.Interface = eth0;
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Path.Interface.Slot == eth0.Slot);
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 900, &choice));
    target.HasInterface = false;
    target.HasSource = true;
    target.Source = V4(10, 0, 1, 2);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Path.Interface.Slot == eth1.Slot && IsSame(choice.Source, target.Source));
    target.Source = V4(10, 0, 1, 3);
    CHECK_STATUS(OS_ENOENT, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));

    // No route at all is not the same as no usable one.
    target = (NetOutputTarget_t) { .Destination = V4(8, 8, 8, 8) };
    route = Route(V4(0, 0, 0, 0), 0, &eth0, 1);
    CHECK_OK(NetRouteTableRemove(world.Routes, &route));
    route = Route(V4(0, 0, 0, 0), 0, &eth1, 5);
    CHECK_OK(NetRouteTableRemove(world.Routes, &route));
    CHECK_STATUS(OS_ENETUNREACH, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));

    // A link scope destination only uses routes of its zone.
    {
        NetOutputTarget_t link = { .Destination = V6(0xFE, 0x80, 9, entry1.ZoneId) };
        NetAddress_t      prefix = V6(0xFE, 0x80, 0, entry1.ZoneId);
        prefix.Bytes[15] = 0;
        route = Route(prefix, 10, &eth1, 1);
        CHECK_OK(NetRouteTableAdd(world.Routes, &route));
        AddAddress(world.Addresses, &eth1, V6(0x20, 0x01, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
        // A global source reaches a link scope destination, but a link scope
        // source is preferred as soon as there is one.
        CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &link, 0, &choice));
        CHECK(choice.Source.Bytes[0] == 0x20);
        AddAddress(world.Addresses, &eth1, V6(0xFE, 0x80, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
        CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &link, 0, &choice));
        CHECK(choice.Path.Interface.Slot == eth1.Slot && choice.Source.Bytes[0] == 0xFE &&
              choice.Source.ZoneId == entry1.ZoneId);
    }
    DestroyWorld(&world);
}

// The limited broadcast 255.255.255.255 takes the 255.255.255.255/32 route of
// an interface, which wins over a default route. A target that is pinned to
// an interface and insists on no source leaves from 0.0.0.0 when the
// interface has no address, which is how a DHCP client sends. Nothing else
// may leave from 0.0.0.0.
static void
TestLimitedBroadcastSelection(void)
{
    World_t           world = NewWorld();
    NetInterfaceRef_t eth0 = AddInterface(world.Interfaces, 1);
    NetInterfaceRef_t eth1 = AddInterface(world.Interfaces, 2);
    NetBindingRef_t   binding1;
    NetOutputTarget_t target = { .Destination = V4(255, 255, 255, 255), .Broadcast = NET_OUTPUT_BROADCAST_ALLOWED };
    NetOutputChoice_t choice;
    NetRoute_t        route;
    NetAddressRef_t   address0;
    NetAddressRef_t   address1;

    BringUp(world.Interfaces, &eth0, 10, 1500);
    binding1 = BringUp(world.Interfaces, &eth1, 11, 1400);
    route = Route(V4(0, 0, 0, 0), 0, &eth0, 1);
    route.HasNextHop = true;
    route.NextHop = V4(10, 0, 0, 254);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(10, 0, 0, 0), 24, &eth1, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));

    // Before the route of the interface exists, the default route matches,
    // and its interface has no address.
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    route = Route(V4(255, 255, 255, 255), 32, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(255, 255, 255, 255), 32, &eth1, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));

    // Not pinned: no interface has an address, so nothing fits.
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));

    // Pinned: it leaves from 0.0.0.0 through the route of the interface, on
    // the link and not through the gateway. No address entry stands behind
    // the source. It is a broadcast, so the target must allow one.
    target.HasInterface = true;
    target.Interface = eth1;
    target.Broadcast = NET_OUTPUT_BROADCAST_DENIED;
    CHECK_STATUS(OS_EPERMISSIONS, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    target.Broadcast = NET_OUTPUT_BROADCAST_ALLOWED;
    memset(&choice, 0xEE, sizeof(choice));
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Delivery == NET_OUTPUT_DELIVERY_LIMITED_BROADCAST);
    CHECK(choice.Path.Interface.Slot == eth1.Slot && choice.Path.Binding.Generation == binding1.Generation);
    CHECK(!choice.Path.HasNextHop && choice.EffectiveMtu == 1400);
    CHECK(IsSame(choice.Source, V4(0, 0, 0, 0)));
    CHECK(choice.SourceRef.Generation == 0 && choice.SourceChange == NET_TIME_NONE);
    CHECK(choice.AddressGeneration == NetAddressTableGetGeneration(world.Addresses));
    target.Interface = eth0;
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Path.Interface.Slot == eth0.Slot && !choice.Path.HasNextHop);
    CHECK(IsSame(choice.Source, V4(0, 0, 0, 0)));

    // A target that insists on a source never leaves from 0.0.0.0, also when
    // its source is an address of another interface.
    target.HasSource = true;
    target.Source = V4(10, 0, 0, 5);
    CHECK_STATUS(OS_ENOENT, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    target.Source = V4(10, 0, 1, 7);
    address0 = AddAddress(world.Addresses, &eth0, target.Source, 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE,
                          NET_TIME_NONE);
    target.Interface = eth1;
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK_OK(NetAddressTableRemove(world.Addresses, &address0));
    target.HasSource = false;

    // Any other destination needs an address, also when pinned.
    target.Destination = V4(10, 0, 0, 9);
    target.Interface = eth1;
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    target.Destination = V4(255, 255, 255, 255);

    // With an address, the address is the source, pinned or not.
    address1 = AddAddress(world.Addresses, &eth1, V4(10, 0, 0, 5), 24, NET_ADDRESS_PREFERRED, 500, 500);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(IsSame(choice.Source, V4(10, 0, 0, 5)) && choice.SourceRef.Slot == address1.Slot);
    CHECK(choice.SourceChange == 500);
    target.HasInterface = false;
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Path.Interface.Slot == eth1.Slot && IsSame(choice.Source, V4(10, 0, 0, 5)));

    // Once the address is no longer valid, the pinned target goes back to
    // 0.0.0.0, and the unpinned one finds nothing.
    target.HasInterface = true;
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 500, &choice));
    CHECK(IsSame(choice.Source, V4(0, 0, 0, 0)));
    target.HasInterface = false;
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 500, &choice));

    // A pinned interface that is down cannot send at all.
    target.HasInterface = true;
    CHECK_OK(NetInterfaceTableSetAdminState(world.Interfaces, &eth1, false));
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    DestroyWorld(&world);
}

// A target that requires 0.0.0.0 leaves from it although its interface has an
// address, which is how a DHCP client checks an old address. Only a limited
// broadcast that names its interface and no source may require it.
static void
TestRequiredUnspecifiedSource(void)
{
    World_t           world = NewWorld();
    NetInterfaceRef_t eth0 = AddInterface(world.Interfaces, 1);
    NetInterfaceRef_t eth1 = AddInterface(world.Interfaces, 2);
    NetOutputTarget_t pinned = {
        .Destination = V4(255, 255, 255, 255), .HasInterface = true, .Interface = eth1,
        .UnspecifiedSource = NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED, .Broadcast = NET_OUTPUT_BROADCAST_ALLOWED
    };
    NetOutputTarget_t target;
    NetOutputChoice_t choice;
    NetRoute_t        route;
    NetAddressRef_t   address1;

    BringUp(world.Interfaces, &eth0, 10, 1500);
    BringUp(world.Interfaces, &eth1, 11, 1400);
    AddAddress(world.Addresses, &eth0, V4(10, 0, 1, 7), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    address1 = AddAddress(world.Addresses, &eth1, V4(10, 0, 0, 5), 24, NET_ADDRESS_PREFERRED, 500, 500);
    route = Route(V4(255, 255, 255, 255), 32, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(255, 255, 255, 255), 32, &eth1, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(10, 0, 0, 0), 24, &eth1, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));

    // No address entry stands behind the source, so the lifetime of the
    // address cannot change the choice.
    memset(&choice, 0xEE, sizeof(choice));
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &pinned, 0, &choice));
    CHECK(IsSame(choice.Source, V4(0, 0, 0, 0)) && choice.Delivery == NET_OUTPUT_DELIVERY_LIMITED_BROADCAST);
    CHECK(choice.Path.Interface.Slot == eth1.Slot && !choice.Path.HasNextHop && choice.EffectiveMtu == 1400);
    CHECK(choice.SourceRef.Generation == 0 && choice.SourceChange == NET_TIME_NONE);

    // The same target without the requirement leaves from the address.
    target = pinned;
    target.UnspecifiedSource = NET_OUTPUT_UNSPECIFIED_SOURCE_FALLBACK;
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(IsSame(choice.Source, V4(10, 0, 0, 5)) && choice.SourceRef.Slot == address1.Slot);

    // It is still a broadcast that the target must allow.
    target = pinned;
    target.Broadcast = NET_OUTPUT_BROADCAST_DENIED;
    CHECK_STATUS(OS_EPERMISSIONS, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));

    // Refused: a unicast destination, a directed broadcast, no interface and
    // a source of its own.
    target = pinned;
    target.Destination = V4(10, 0, 0, 9);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    target.Destination = V4(10, 0, 0, 255);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    target = pinned;
    target.HasInterface = false;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    target = pinned;
    target.HasSource = true;
    target.Source = V4(10, 0, 0, 5);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));

    // Without an address nothing changes, and an interface that is down cannot
    // send.
    CHECK_OK(NetAddressTableRemove(world.Addresses, &address1));
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &pinned, 0, &choice));
    CHECK(IsSame(choice.Source, V4(0, 0, 0, 0)));
    CHECK_OK(NetInterfaceTableSetAdminState(world.Interfaces, &eth1, false));
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSelectChoice(world.Routes, world.Addresses, &pinned, 0, &choice));
    DestroyWorld(&world);
}

// Selection tells a unicast destination from a limited and a directed
// broadcast, from the chosen source and its prefix, and refuses a broadcast
// to a target that does not allow one. Only a destination on the link can be
// a directed broadcast, and a /31 has none.
static void
TestBroadcastDelivery(void)
{
    World_t           world = NewWorld();
    NetInterfaceRef_t eth0 = AddInterface(world.Interfaces, 1);
    NetOutputTarget_t target = { .Broadcast = NET_OUTPUT_BROADCAST_ALLOWED };
    NetOutputChoice_t choice;
    NetRoute_t        route;

    BringUp(world.Interfaces, &eth0, 10, 1500);
    AddAddress(world.Addresses, &eth0, V4(10, 0, 0, 1), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    AddAddress(world.Addresses, &eth0, V4(192, 168, 7, 1), 30, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    AddAddress(world.Addresses, &eth0, V4(172, 16, 0, 0), 31, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V4(10, 0, 0, 0), 24, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(192, 168, 7, 0), 30, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(172, 16, 0, 0), 31, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(255, 255, 255, 255), 32, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    route = Route(V4(0, 0, 0, 0), 0, &eth0, 1);
    route.HasNextHop = true;
    route.NextHop = V4(10, 0, 0, 254);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));

    target.Destination = V4(10, 0, 0, 9);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Delivery == NET_OUTPUT_DELIVERY_UNICAST);
    target.Destination = V4(255, 255, 255, 255);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Delivery == NET_OUTPUT_DELIVERY_LIMITED_BROADCAST && !choice.Path.HasNextHop);
    target.Destination = V4(10, 0, 0, 255);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Delivery == NET_OUTPUT_DELIVERY_DIRECTED_BROADCAST && !choice.Path.HasNextHop);
    CHECK(IsSame(choice.Source, V4(10, 0, 0, 1)));

    // The second subnet of the interface has its own broadcast, from its own
    // address. The broadcast of a /31 does not exist: 172.16.0.1 is the peer.
    target.Destination = V4(192, 168, 7, 3);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Delivery == NET_OUTPUT_DELIVERY_DIRECTED_BROADCAST && IsSame(choice.Source, V4(192, 168, 7, 1)));
    target.Destination = V4(172, 16, 0, 1);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Delivery == NET_OUTPUT_DELIVERY_UNICAST);

    // A subnet broadcast behind the gateway is the gateway's business.
    target.Destination = V4(192, 0, 2, 255);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Delivery == NET_OUTPUT_DELIVERY_UNICAST && choice.Path.HasNextHop);
    // So is 10.0.0.255 while a route sends the top half of 10.0.0.0/24
    // through the gateway, although it is the broadcast of the source.
    route = Route(V4(10, 0, 0, 128), 25, &eth0, 1);
    route.HasNextHop = true;
    route.NextHop = V4(10, 0, 0, 254);
    CHECK_OK(NetRouteTableAdd(world.Routes, &route));
    target.Destination = V4(10, 0, 0, 255);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    CHECK(choice.Delivery == NET_OUTPUT_DELIVERY_UNICAST && choice.Path.HasNextHop);
    CHECK(IsSame(choice.Source, V4(10, 0, 0, 1)));
    CHECK_OK(NetRouteTableRemove(world.Routes, &route));

    // A target that does not allow a broadcast is refused for both kinds,
    // and a unicast destination is not.
    target.Broadcast = NET_OUTPUT_BROADCAST_DENIED;
    target.Destination = V4(10, 0, 0, 255);
    CHECK_STATUS(OS_EPERMISSIONS, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    target.Destination = V4(255, 255, 255, 255);
    CHECK_STATUS(OS_EPERMISSIONS, NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    target.Destination = V4(192, 0, 2, 255);
    CHECK_OK(NetOutputSelectChoice(world.Routes, world.Addresses, &target, 0, &choice));
    DestroyWorld(&world);
}

#define MAX_TX 16

typedef struct Fake {
    NetPacketContext_t* Packets;

    oserr_t             ResolveStatus;
    uint32_t            ResolveCalls;
    NetInterfaceRef_t   ResolveInterface;
    NetAddress_t        ResolveTarget;
    uint64_t            NeighborGeneration;

    uint32_t            PathMtu;
    uint32_t            PathMtuByInterface[4];
    NetOutputChoice_t   PathMtuChoice;
    uint32_t            PathMtuCalls;
    uint32_t            BuildCalls;
    uint32_t            BuildHeaderLength;
    uint32_t            BuildLinkHeaderSize;
    oserr_t             BuildStatus;
    NetOutputChoice_t   BuiltChoice;
    NetOutputIpAttributes_t BuiltIp;
    // What the builder was told and what it appended in its last call.
    uint32_t            BuiltSegmentLength;
    uint32_t            BuiltHeaderLength;
    // The transport segment of the last frame that was committed: the bytes
    // that follow the headers of the builder.
    uint8_t             BuiltPayload[2048];
    uint32_t            BuiltPayloadLength;

    // The frame functions play the bridge. A frame is written into Slot,
    // which holds 0xCC bytes when the frame begins, like an adapter slot that
    // still has an old frame in it. BeginStatus and CommitStatus make the two
    // calls fail, and FrameLimit replaces the 1514 bytes a frame may hold.
    oserr_t             BeginStatus;
    oserr_t             CommitStatus;
    uint32_t            FrameLimit;
    uint32_t            BeginCalls;
    uint32_t            CommitCalls;
    uint32_t            Aborts;
    bool                FrameOpen;
    uint64_t            FrameId;
    NetBindingRef_t     OpenBinding;
    enum NetPacketClass OpenClass;
    uint8_t             Slot[2048];
    uint8_t             LastFrame[2048];
    uint32_t            LastLength;
    NetFrameChecksum_t  LastChecksum;
    uint32_t            Sent;
    uint64_t            Cookies[MAX_TX];
    NetBindingRef_t     Bindings[MAX_TX];
    uint32_t            Lengths[MAX_TX];
    enum NetPacketClass BlockPools[MAX_TX];

    uint32_t            Completions;
    uint64_t            CompletedCookie[MAX_TX];
    oserr_t             CompletedStatus[MAX_TX];
} Fake_t;

static oserr_t
FakeResolve(void* context, uint64_t now, const NetInterfaceRef_t* interfaceRef, const NetAddress_t* nextHop,
            NetNeighbor_t* out)
{
    Fake_t* fake = context;

    fake->ResolveCalls++;
    fake->ResolveInterface = *interfaceRef;
    fake->ResolveTarget = *nextHop;
    if (fake->ResolveStatus == OS_EOK) {
        memset(out, 0, sizeof(*out));
        out->LinkAddress[5] = 0x42;
        out->Generation = fake->NeighborGeneration;
    }
    return fake->ResolveStatus;
}

static oserr_t
FakePathMtu(void* context, uint64_t now, const NetAddress_t* destination, const NetOutputChoice_t* choice,
            NetPathMtu_t* out)
{
    Fake_t* fake = context;
    uint32_t mtu = fake->PathMtuByInterface[choice->Path.Interface.Slot];

    fake->PathMtuChoice = *choice;
    fake->PathMtuCalls++;
    if (mtu == 0) {
        mtu = fake->PathMtu;
    }
    if (mtu == 0) {
        return OS_ENOENT;
    }
    out->Mtu = mtu;
    out->Generation = 7;
    return OS_EOK;
}

// Plays the builder of an address family: appends a header of zero bytes
// in place of the link and IP headers.
static oserr_t
FakeBuild(void* context, uint64_t now, const NetOutputFrameInput_t* input, NetFrame_t* frame,
          uint32_t* linkHeaderSizeOut)
{
    Fake_t*  fake = context;
    uint8_t  header[74] = { 0 };
    uint32_t headerLength = fake->BuildHeaderLength != 0 ? fake->BuildHeaderLength : 34;

    fake->BuildCalls++;
    if (fake->BuildStatus != OS_EOK) {
        return fake->BuildStatus;
    }
    fake->BuiltChoice = *input->Choice;
    fake->BuiltIp = input->Ip;
    fake->BuiltSegmentLength = input->SegmentLength;

    // The builder gets the empty frame of the attempt.
    CHECK(fake->FrameOpen && NetFrameGetLength(frame) == 0);
    CHECK(headerLength <= sizeof(header));
    CHECK_OK(NetFrameAppend(frame, header, headerLength));
    fake->BuiltHeaderLength = headerLength;
    // An Ethernet II link header, unless a test asks for another size.
    *linkHeaderSizeOut = fake->BuildLinkHeaderSize != 0 ? fake->BuildLinkHeaderSize : 14;
    return OS_EOK;
}

static oserr_t
FakeBeginFrame(void* context, const NetBindingRef_t* binding, enum NetPacketClass packetClass, NetFrame_t* frameOut)
{
    Fake_t* fake = context;

    memset(frameOut, 0, sizeof(*frameOut));
    fake->BeginCalls++;
    if (fake->BeginStatus != OS_EOK) {
        return fake->BeginStatus;
    }

    // One frame can be open at a time, as in the bridge. The engine must
    // have ended the frame of the attempt before.
    CHECK(!fake->FrameOpen);
    fake->FrameOpen = true;
    fake->OpenBinding = *binding;
    fake->OpenClass = packetClass;
    memset(fake->Slot, 0xCC, sizeof(fake->Slot));
    CHECK_OK(NetFrameInit(frameOut, fake->Slot, fake->FrameLimit != 0 ? fake->FrameLimit : 1514, ++fake->FrameId));
    return OS_EOK;
}

static oserr_t
FakeCommitFrame(void* context, NetFrame_t* frame, uint64_t cookie)
{
    Fake_t*            fake = context;
    NetFrameChecksum_t checksum;
    uint32_t           length;

    // The frame ends here whatever the status is, as NetBridgeTxCommit does.
    CHECK(fake->FrameOpen && NetFrameIsOpen(frame) && frame->Record == fake->FrameId);
    length = NetFrameGetLength(frame);
    checksum = *NetFrameGetChecksum(frame);
    memset(frame, 0, sizeof(*frame));
    fake->FrameOpen = false;
    fake->CommitCalls++;
    if (fake->CommitStatus != OS_EOK) {
        return fake->CommitStatus;
    }

    CHECK(fake->Sent < MAX_TX && length >= fake->BuiltHeaderLength);
    fake->Cookies[fake->Sent] = cookie;
    fake->Bindings[fake->Sent] = fake->OpenBinding;
    fake->BlockPools[fake->Sent] = fake->OpenClass;
    fake->Lengths[fake->Sent] = length;
    fake->Sent++;
    memcpy(fake->LastFrame, fake->Slot, length);
    fake->LastLength = length;
    fake->LastChecksum = checksum;
    fake->BuiltPayloadLength = length - fake->BuiltHeaderLength;
    memcpy(fake->BuiltPayload, &fake->Slot[fake->BuiltHeaderLength], fake->BuiltPayloadLength);
    return OS_EOK;
}

static oserr_t
FakeAbortFrame(void* context, NetFrame_t* frame)
{
    Fake_t* fake = context;

    CHECK(fake->FrameOpen && NetFrameIsOpen(frame) && frame->Record == fake->FrameId);
    memset(frame, 0, sizeof(*frame));
    fake->FrameOpen = false;
    fake->Aborts++;
    return OS_EOK;
}

static void
FakeCompletion(void* context, uint64_t cookie, oserr_t status)
{
    Fake_t* fake = context;

    CHECK(fake->Completions < MAX_TX);
    fake->CompletedCookie[fake->Completions] = cookie;
    fake->CompletedStatus[fake->Completions++] = status;
}

typedef struct Rig {
    World_t              World;
    Fake_t               Fake;
    NetOutput_t*         Output;
    // The work source of Output, stepped by hand instead of by a scheduler.
    NetSchedulerSource_t Work;
    uint64_t             Now;
} Rig_t;

// Gives the engine the fake neighbor, path MTU and frame functions for one
// address family, the way the modules of that family do.
static void
SetFamilyFunctions(
    Rig_t*                rig,
    enum NetAddressFamily family)
{
    CHECK_OK(NetOutputSetResolver(rig->Output, family, FakeResolve, &rig->Fake));
    CHECK_OK(NetOutputSetPathMtu(rig->Output, family, FakePathMtu, &rig->Fake));
    CHECK_OK(NetOutputSetBuilder(rig->Output, family, FakeBuild, &rig->Fake));
}

static void
NewRigWithReserve(
    Rig_t*   rig,
    uint32_t maxRequests,
    uint32_t maxBytes,
    uint32_t maxPerAccount,
    uint32_t controlRequests,
    uint32_t controlBytes)
{
    NetPacketConfig_t packets;
    NetOutputConfig_t config;

    memset(rig, 0, sizeof(*rig));
    rig->World = NewWorld();
    rig->Now = 1000;
    NetPacketConfigDefault(&packets);
    CHECK_OK(NetPacketContextCreate(&packets, &rig->Fake.Packets));
    rig->Fake.ResolveStatus = OS_EOK;
    config = (NetOutputConfig_t) {
        .MaxRequests = maxRequests, .MaxBytes = maxBytes, .MaxPerAccount = maxPerAccount, .MaxReselections = 2,
        .ControlRequests = controlRequests, .ControlBytes = controlBytes,
        .WaitNanoseconds = 1000, .RetryNanoseconds = 100,
        .BeginFrame = FakeBeginFrame, .CommitFrame = FakeCommitFrame, .AbortFrame = FakeAbortFrame,
        .FrameContext = &rig->Fake
    };
    CHECK_OK(NetOutputCreate(rig->World.Interfaces, rig->World.Routes, rig->World.Addresses, rig->Fake.Packets,
                             &config, &rig->Output));
    NetOutputGetWorkSource(rig->Output, &rig->Work);
    SetFamilyFunctions(rig, NET_FAMILY_IPV4);
    SetFamilyFunctions(rig, NET_FAMILY_IPV6);
}

static void
NewRig(
    Rig_t*   rig,
    uint32_t maxRequests,
    uint32_t maxBytes,
    uint32_t maxPerAccount)
{
    NewRigWithReserve(rig, maxRequests, maxBytes, maxPerAccount, 0, 0);
}

static void
FreeRig(
    Rig_t* rig)
{
    NetPacketStats_t stats;

    CHECK_OK(NetOutputDestroy(rig->Output));
    NetPacketGetStats(rig->Fake.Packets, &stats);
    CHECK(stats.PacketsInUse == 0);
    CHECK_OK(NetPacketContextDestroy(rig->Fake.Packets));
    DestroyWorld(&rig->World);
}

static NetPacketRef_t
MakeClassPayload(
    Rig_t*   rig,
    uint32_t length,
    enum NetPacketClass packetClass)
{
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;
    uint8_t        bytes[2048];

    memset(bytes, 0x5A, sizeof(bytes));
    CHECK_OK(NetPacketCreateWithClass(rig->Fake.Packets, packetClass, 0, &packet));
    CHECK_OK(NetPacketAppendCopy(rig->Fake.Packets, &packet, bytes, length));
    CHECK_OK(NetPacketSeal(rig->Fake.Packets, &packet));
    return packet;
}

static NetPacketRef_t
MakePayload(
    Rig_t*   rig,
    uint32_t length)
{
    return MakeClassPayload(rig, length, NET_PACKET_CLASS_DATA);
}

static NetOutputRequest_t
Request(
    Rig_t*       rig,
    NetAddress_t destination,
    uint64_t     cookie)
{
    NetOutputRequest_t request = {
        .Target = { .Destination = destination }, .Protocol = 17, .Completion = FakeCompletion,
        .CompletionContext = &rig->Fake, .Cookie = cookie
    };
    return request;
}

// The bridge reports that a committed frame was handled, and drops its copy.
static void
FinishSent(
    Rig_t*   rig,
    uint32_t index,
    oserr_t  status)
{
    NetOutputOnTransmitted(rig->Output, rig->Fake.Cookies[index], status, rig->Now);
}

static void
Run(
    Rig_t* rig)
{
    uint32_t guard;
    for (guard = 0; guard < 64 && NetTestHasWork(&rig->Work, rig->Now); guard++) {
        NetTestRunOne(&rig->Work, rig->Now);
    }
    CHECK(guard < 64);
}

// One interface with an address and a default route.
static void
OneInterface(
    Rig_t*             rig,
    NetInterfaceRef_t* ethOut)
{
    NetInterfaceRef_t eth = AddInterface(rig->World.Interfaces, 1);
    NetRoute_t        route;

    BringUp(rig->World.Interfaces, &eth, 10, 1500);
    AddAddress(rig->World.Addresses, &eth, V4(10, 0, 0, 2), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V4(0, 0, 0, 0), 0, &eth, 1);
    CHECK_OK(NetRouteTableAdd(rig->World.Routes, &route));
    *ethOut = eth;
}

static void
TestSendAndComplete(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputStats_t   stats;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);

    // The request is committed at once. The engine holds the payload.
    request = Request(&rig, V4(10, 0, 0, 77), 5);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(!NetPacketRefIsValid(&payload));
    CHECK(rig.Fake.Sent == 1 && rig.Fake.BuildCalls == 1 && rig.Fake.ResolveCalls == 1);
    CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(10, 0, 0, 2)) && rig.Fake.BuiltChoice.HasNeighbor);
    CHECK(rig.Fake.BuiltChoice.Neighbor.LinkAddress[5] == 0x42);
    CHECK(rig.Fake.Bindings[0].Interface.Slot == eth.Slot && rig.Fake.Completions == 0);
    CHECK(IsSame(rig.Fake.ResolveTarget, V4(10, 0, 0, 77)));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 1 && stats.LiveBytes == 100 && stats.Committed == 1);
    CHECK(!NetOutputIsIdle(rig.Output) && !NetTestHasWork(&rig.Work, rig.Now));
    CHECK(NetTestNextDeadline(&rig.Work) == NET_TIME_NONE);

    // A result that is final is reported once, with everything given back.
    FinishSent(&rig, 0, OS_EOK);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedCookie[0] == 5 && rig.Fake.CompletedStatus[0] == OS_EOK);
    CHECK(NetOutputIsIdle(&*rig.Output));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && stats.Completed == 1);

    // The result of a request that is gone is ignored, and never ends another one.
    NetOutputOnTransmitted(rig.Output, rig.Fake.Cookies[0], OS_EOK, rig.Now);
    NetOutputOnTransmitted(rig.Output, 12345, OS_EOK, rig.Now);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.StaleResults == 2 && rig.Fake.Completions == 1);

    // A next hop is what gets resolved, not the destination.
    {
        NetRoute_t route = Route(V4(172, 16, 0, 0), 12, &eth, 1);
        route.HasNextHop = true;
        route.NextHop = V4(10, 0, 0, 1);
        CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    }
    request = Request(&rig, V4(172, 16, 4, 4), 6);
    payload = MakePayload(&rig, 10);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(IsSame(rig.Fake.ResolveTarget, V4(10, 0, 0, 1)));
    FinishSent(&rig, 1, OS_EOK);

    // A new request does not reuse the cookie of an old one.
    CHECK(rig.Fake.Cookies[0] != rig.Fake.Cookies[1]);
    FreeRig(&rig);
}

// A request that requires 0.0.0.0 keeps it through a wait, also when the
// interface gets an address meanwhile. The resolver is only asked for the
// address of every host. A request that falls back to 0.0.0.0 takes the new
// address.
static void
TestRequiredUnspecifiedSourceWaits(void)
{
    static const enum NetOutputUnspecifiedSource kinds[2] = {
        NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED, NET_OUTPUT_UNSPECIFIED_SOURCE_FALLBACK
    };
    uint32_t i;

    for (i = 0; i < 2; i++) {
        Rig_t              rig;
        NetInterfaceRef_t  eth;
        NetOutputRequest_t request;
        NetPacketRef_t     payload;
        NetRoute_t         route;

        NewRig(&rig, 4, 4096, 0);
        eth = AddInterface(rig.World.Interfaces, 1);
        BringUp(rig.World.Interfaces, &eth, 10, 1500);
        route = Route(V4(255, 255, 255, 255), 32, &eth, 1);
        CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));

        request = Request(&rig, V4(255, 255, 255, 255), 5);
        request.Target.HasInterface = true;
        request.Target.Interface = eth;
        request.Target.Broadcast = NET_OUTPUT_BROADCAST_ALLOWED;
        request.Target.UnspecifiedSource = kinds[i];
        payload = MakePayload(&rig, 100);
        rig.Fake.BeginStatus = OS_EBUSY;
        CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
        CHECK(rig.Fake.Sent == 0);

        AddAddress(rig.World.Addresses, &eth, V4(10, 0, 0, 2), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE,
                   NET_TIME_NONE);
        rig.Fake.BeginStatus = OS_EOK;
        rig.Now += 100;
        Run(&rig);
        CHECK(rig.Fake.Sent == 1 && IsSame(rig.Fake.ResolveTarget, V4(255, 255, 255, 255)));
        if (kinds[i] == NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED) {
            CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(0, 0, 0, 0)));
        } else {
            CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(10, 0, 0, 2)));
        }
        FinishSent(&rig, 0, OS_EOK);
        CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_EOK);
        FreeRig(&rig);
    }
}

static void
TestRefusedRequestsKeepThePayload(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetPacketRef_t     builder = NET_PACKET_REF_INVALID;
    NetPacketRef_t     released;
    NetOutputStats_t   stats;

    NewRig(&rig, 2, 4096, 0);
    OneInterface(&rig, &eth);

    // No route, a bad destination zone and an unassigned source.
    request = Request(&rig, V6(0x20, 0x01, 1, 0), 1);
    payload = MakePayload(&rig, 100);
    CHECK_STATUS(OS_ENETUNREACH, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(NetPacketRefIsValid(&payload));
    request = Request(&rig, V6(0xFE, 0x80, 1, 0), 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    request = Request(&rig, V4(10, 0, 0, 9), 1);
    request.Target.HasSource = true;
    request.Target.Source = V4(10, 0, 0, 3);
    CHECK_STATUS(OS_ENOENT, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    request = Request(&rig, V4(10, 0, 0, 9), 1);
    request.Completion = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));

    // A payload that is still being built cannot be sent.
    CHECK_OK(NetPacketCreate(rig.Fake.Packets, 0, &builder));
    request = Request(&rig, V4(10, 0, 0, 9), 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &builder, rig.Now, NULL));

    // A reference to a packet that was released reports that the packet is
    // gone, and a reference that never named a packet is a bad argument. The
    // engine passes on what the packet layer says about the reference.
    released = builder;
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &builder));
    CHECK_STATUS(OS_ENOENT, NetOutputSubmit(rig.Output, &request, &released, rig.Now, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &builder, rig.Now, NULL));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.Accepted == 0);

    // Too big for the interface, and for the path MTU, which is a separate limit.
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    payload = MakePayload(&rig, 1481);
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    payload = MakePayload(&rig, 1480);
    rig.Fake.PathMtu = 1200;
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.PathMtu = 1500;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.BuiltChoice.EffectiveMtu == 1500 && rig.Fake.BuiltChoice.PathMtuGeneration == 7);
    FinishSent(&rig, 0, OS_EOK);
    rig.Fake.PathMtu = 0;

    // Failures of the hooks. Nothing is left charged, and nothing is committed.
    payload = MakePayload(&rig, 100);
    rig.Fake.ResolveStatus = OS_ENOENT;
    CHECK_STATUS(OS_EHOSTUNREACHABLE, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    // A resolver without room is not a host that cannot be reached. The
    // sender gets OS_EBUSY and keeps the payload, so it can try again.
    rig.Fake.ResolveStatus = OS_EBUSY;
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(NetPacketRefIsValid(&payload));
    rig.Fake.ResolveStatus = OS_EOK;
    rig.Fake.BuildStatus = OS_EOOM;
    CHECK_STATUS(OS_EOOM, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.BuildStatus = OS_EOK;
    // An error of the bridge that does not say the frame never left ends the
    // request. TestTransmitRefusalChoosesAgain covers the statuses that do.
    rig.Fake.BeginStatus = OS_EUNKNOWN;
    CHECK_STATUS(OS_EUNKNOWN, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.BeginStatus = OS_EOK;
    CHECK(rig.Fake.Sent == 1 && NetPacketRefIsValid(&payload));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && rig.Fake.Completions == 1);
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));

    // The loopback interface has no adapter, so nothing can leave through it.
    // The address is not in 127.0.0.0/8, which selection refuses earlier.
    {
        NetInterfaceConfig_t config = { .Kind = NET_INTERFACE_KIND_LOOPBACK, .Mtu = 65536 };
        NetInterfaceRef_t    loopback;
        NetRoute_t           route;
        CHECK_OK(NetInterfaceTableAdd(rig.World.Interfaces, &config, &loopback));
        CHECK_OK(NetInterfaceTableSetAdminState(rig.World.Interfaces, &loopback, true));
        AddAddress(rig.World.Addresses, &loopback, V4(172, 31, 0, 1), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE,
                   NET_TIME_NONE);
        route = Route(V4(172, 31, 0, 0), 24, &loopback, 1);
        CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
        request = Request(&rig, V4(172, 31, 0, 1), 1);
        payload = MakePayload(&rig, 10);
        CHECK_STATUS(OS_ENOTSUPPORTED, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
        CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    }
    FreeRig(&rig);
}

// A loopback address never leaves the host, although the default route matches
// it. The target is refused as one without a route, before a neighbor is asked
// for and before a frame begins. The same goes for a source that the caller
// chose, even when an interface has it as an address.
static void
TestLoopbackStaysOnHost(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetOutputTarget_t  target;
    NetOutputChoice_t  choice;
    NetOutputStats_t   stats;
    NetPacketRef_t     payload;
    NetRoute_t         route;
    NetAddress_t       loopbacks[] = { V4(127, 0, 0, 1), V4(127, 0, 0, 0), V4(127, 255, 255, 254), V6(0, 0, 1, 0) };
    uint32_t           i;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    // OneInterface adds the IPv4 default route. This is the one of IPv6.
    AddAddress(rig.World.Addresses, &eth, V6(0x20, 0x01, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V6(0, 0, 0, 0), 0, &eth, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    payload = MakePayload(&rig, 10);

    for (i = 0; i < sizeof(loopbacks) / sizeof(loopbacks[0]); i++) {
        target = (NetOutputTarget_t) { .Destination = loopbacks[i] };
        CHECK_STATUS(OS_ENETUNREACH, NetOutputQueryChoice(rig.Output, &target, rig.Now, &choice));
    }
    request = Request(&rig, V4(127, 0, 0, 1), 1);
    CHECK_STATUS(OS_ENETUNREACH, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));

    AddAddress(rig.World.Addresses, &eth, V4(127, 0, 0, 1), 8, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    CHECK_STATUS(OS_ENETUNREACH, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    request = Request(&rig, V4(8, 8, 8, 8), 2);
    request.Target.HasSource = true;
    request.Target.Source = V4(127, 0, 0, 1);
    CHECK_STATUS(OS_ENETUNREACH, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.Refused == 3 && stats.LiveRequests == 0);
    CHECK(rig.Fake.ResolveCalls == 0 && rig.Fake.BeginCalls == 0 && rig.Fake.Sent == 0);

    // Every other destination takes the default route, also the addresses just
    // below and above the loopback network.
    target = (NetOutputTarget_t) { .Destination = V4(126, 255, 255, 255) };
    CHECK_OK(NetOutputQueryChoice(rig.Output, &target, rig.Now, &choice));
    target.Destination = V4(128, 0, 0, 1);
    CHECK_OK(NetOutputQueryChoice(rig.Output, &target, rig.Now, &choice));
    target.Destination = V6(0x20, 0x01, 2, 0);
    CHECK_OK(NetOutputQueryChoice(rig.Output, &target, rig.Now, &choice));
    request = Request(&rig, V4(8, 8, 8, 8), 3);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Sent == 1 && rig.Fake.ResolveCalls == 1 && IsSame(rig.Fake.ResolveTarget, V4(8, 8, 8, 8)));
    NetOutputOnTransmitted(rig.Output, rig.Fake.Cookies[0], OS_EOK, rig.Now);
    CHECK(rig.Fake.Completions == 1);
    FreeRig(&rig);
}

static void
TestNeighborWait(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetPacketRef_t     second;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);

    // The neighbor is not known yet. The request waits, nothing is built, and
    // nothing runs until the neighbor module reports a change or time passes.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.BuildCalls == 0 && rig.Fake.Sent == 0 && rig.Fake.Completions == 0);
    CHECK(!NetTestHasWork(&rig.Work, rig.Now));
    CHECK(NetTestNextDeadline(&rig.Work) == 2000);

    // A request that comes later waits behind it, in order.
    request = Request(&rig, V4(10, 0, 0, 78), 2);
    second = MakePayload(&rig, 50);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &second, rig.Now, NULL));
    rig.Now = 1500;
    {
        NetInterfaceRef_t unrelated = { eth.Slot + 1, 1 };
        NetOutputNeighborChanged(rig.Output, &unrelated);
    }
    CHECK(!NetTestHasWork(&rig.Work, rig.Now));
    rig.Fake.ResolveStatus = OS_EOK;
    NetOutputNeighborChanged(rig.Output, &eth);
    CHECK(NetTestHasWork(&rig.Work, rig.Now));
    Run(&rig);
    CHECK(rig.Fake.Sent == 2 && rig.Fake.Bindings[0].Interface.Slot == eth.Slot);
    CHECK(IsSame(rig.Fake.ResolveTarget, V4(10, 0, 0, 78)));
    CHECK(rig.Fake.BuiltChoice.Neighbor.LinkAddress[5] == 0x42);
    FinishSent(&rig, 0, OS_EOK);
    FinishSent(&rig, 1, OS_EOK);
    CHECK(rig.Fake.CompletedCookie[0] == 1 && rig.Fake.CompletedCookie[1] == 2);

    // A neighbor that never answers means the host is not reachable.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(10, 0, 0, 79), 3);
    payload = MakePayload(&rig, 10);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Now = 2499;
    CHECK(!NetTestHasWork(&rig.Work, rig.Now));
    rig.Now = 2500;
    CHECK(NetTestHasWork(&rig.Work, rig.Now));
    Run(&rig);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedCookie[2] == 3 && rig.Fake.CompletedStatus[2] == OS_EHOSTUNREACHABLE);
    CHECK(NetOutputIsIdle(rig.Output) && NetTestNextDeadline(&rig.Work) == NET_TIME_NONE);

    // A neighbor that fails for good ends the request when it is tried again.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(10, 0, 0, 80), 4);
    payload = MakePayload(&rig, 10);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.ResolveStatus = OS_EUNKNOWN;
    NetOutputNeighborChanged(rig.Output, NULL);
    Run(&rig);
    CHECK(rig.Fake.Completions == 4 && rig.Fake.CompletedStatus[3] == OS_EHOSTUNREACHABLE && rig.Fake.Sent == 2);

    // A waiting request whose resolver has no room when it is tried again ends
    // with OS_EBUSY, which tells its sender that the neighbor may be there.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(10, 0, 0, 81), 5);
    payload = MakePayload(&rig, 10);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.ResolveStatus = OS_EBUSY;
    NetOutputNeighborChanged(rig.Output, NULL);
    Run(&rig);
    CHECK(rig.Fake.Completions == 5 && rig.Fake.CompletedStatus[4] == OS_EBUSY && rig.Fake.Sent == 2);
    FreeRig(&rig);
}

// A request that waits chooses again when what it chose from changes. The
// destination, the source and the interface constraints stay what they were.
static void
TestReselectionAfterChanges(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth0;
    NetInterfaceRef_t  eth1;
    NetBindingRef_t    binding1;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetRoute_t         route;
    NetAddressRef_t    first;

    NewRig(&rig, 4, 4096, 0);
    eth0 = AddInterface(rig.World.Interfaces, 1);
    eth1 = AddInterface(rig.World.Interfaces, 2);
    BringUp(rig.World.Interfaces, &eth0, 10, 1500);
    binding1 = BringUp(rig.World.Interfaces, &eth1, 11, 1500);
    first = AddAddress(rig.World.Addresses, &eth0, V4(10, 0, 0, 2), 24, NET_ADDRESS_PREFERRED, 1800, 5000);
    AddAddress(rig.World.Addresses, &eth1, V4(10, 0, 1, 2), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V4(0, 0, 0, 0), 0, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    route = Route(V4(0, 0, 0, 0), 0, &eth1, 9);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));

    // Waiting for a neighbor on eth0. Its route goes away.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(8, 8, 8, 8), 1);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.ResolveCalls == 1 && rig.Fake.ResolveInterface.Slot == eth0.Slot);
    route = Route(V4(0, 0, 0, 0), 0, &eth0, 1);
    CHECK_OK(NetRouteTableRemove(rig.World.Routes, &route));
    CHECK(NetTestHasWork(&rig.Work, rig.Now));
    rig.Fake.ResolveStatus = OS_EOK;
    Run(&rig);
    CHECK(rig.Fake.Sent == 1 && rig.Fake.Bindings[0].Interface.Slot == eth1.Slot);
    CHECK(rig.Fake.Bindings[0].Generation == binding1.Generation);
    CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(10, 0, 1, 2)));
    FinishSent(&rig, 0, OS_EOK);

    // The route is back and the request waits again. The address of eth0 runs
    // out of lifetime while it waits, and the request moves on its own to eth1.
    route = Route(V4(0, 0, 0, 0), 0, &eth0, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    rig.Now = 1500;
    request = Request(&rig, V4(8, 8, 8, 8), 2);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.ResolveInterface.Slot == eth0.Slot);
    CHECK(NetTestNextDeadline(&rig.Work) == 1800);
    rig.Now = 1799;
    CHECK(!NetTestHasWork(&rig.Work, rig.Now));
    rig.Now = 1800;
    CHECK(NetTestHasWork(&rig.Work, rig.Now));
    NetTestRunOne(&rig.Work, rig.Now);
    // Deprecated still beats nothing on its own interface, and the route is better.
    CHECK(rig.Fake.ResolveInterface.Slot == eth0.Slot);
    CHECK(NetTestNextDeadline(&rig.Work) == 2500);

    // The address is removed. The request goes to eth1 on the next change.
    CHECK_OK(NetAddressTableRemove(rig.World.Addresses, &first));
    rig.Fake.ResolveStatus = OS_EOK;
    Run(&rig);
    CHECK(rig.Fake.Sent == 2 && rig.Fake.Bindings[1].Interface.Slot == eth1.Slot);
    FinishSent(&rig, 1, OS_EOK);

    // When nothing fits any more, the request ends instead of waiting for ever.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(8, 8, 8, 8), 3);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetInterfaceTableSetAdminState(rig.World.Interfaces, &eth1, false));
    Run(&rig);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedCookie[2] == 3 && rig.Fake.CompletedStatus[2] == OS_EHOSTUNREACHABLE);

    // A request that insists on a source and an interface keeps both through
    // the wait, and fails if they stop matching.
    CHECK_OK(NetInterfaceTableSetAdminState(rig.World.Interfaces, &eth1, true));
    request = Request(&rig, V4(8, 8, 8, 8), 4);
    request.Target.HasSource = true;
    request.Target.Source = V4(10, 0, 1, 2);
    request.Target.HasInterface = true;
    request.Target.Interface = eth1;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    {
        NetAddressEntry_t entry;
        NetAddress_t      address = V4(10, 0, 1, 2);
        CHECK_OK(NetAddressTableFindLocal(rig.World.Addresses, &address, &entry));
        CHECK_OK(NetAddressTableRemove(rig.World.Addresses, &entry.Self));
    }
    rig.Fake.ResolveStatus = OS_EOK;
    Run(&rig);
    CHECK(rig.Fake.Completions == 4 && rig.Fake.CompletedCookie[3] == 4 && rig.Fake.CompletedStatus[3] == OS_ENOENT);
    CHECK(rig.Fake.Sent == 2);
    FreeRig(&rig);
}

static void
TestCapacityWait(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputStats_t   stats;
    uint32_t           i;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);

    // The bridge is full. No frame begins, so nothing is built, and the
    // request stays.
    rig.Fake.BeginStatus = OS_EBUSY;
    for (i = 0; i < 2; i++) {
        request = Request(&rig, V4(10, 0, 0, 77), i + 1);
        payload = MakePayload(&rig, 100);
        CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    }
    CHECK(rig.Fake.Sent == 0 && rig.Fake.BeginCalls == 2 && rig.Fake.BuildCalls == 0 && rig.Fake.Completions == 0);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.CapacityWaits == 2 && stats.LiveRequests == 2);
    CHECK(!NetTestHasWork(&rig.Work, rig.Now) && NetTestNextDeadline(&rig.Work) == 1100);

    // Time alone makes them try again, the oldest first. They are still refused,
    // and each waits for its own next retry.
    rig.Now = 1100;
    CHECK(NetTestHasWork(&rig.Work, rig.Now));
    NetTestRunOne(&rig.Work, rig.Now);
    CHECK(rig.Fake.BeginCalls == 3);
    NetTestRunOne(&rig.Work, rig.Now);
    CHECK(rig.Fake.BeginCalls == 4 && !NetTestHasWork(&rig.Work, rig.Now));
    CHECK(NetTestNextDeadline(&rig.Work) == 1200);

    // Room is made: the requests go out in the order they came.
    rig.Fake.BeginStatus = OS_EOK;
    rig.Now = 1200;
    Run(&rig);
    CHECK(rig.Fake.Sent == 2);
    FinishSent(&rig, 0, OS_EOK);
    FinishSent(&rig, 1, OS_EOK);
    CHECK(rig.Fake.CompletedCookie[0] == 1 && rig.Fake.CompletedCookie[1] == 2);

    // A finished transmit wakes a waiting request before its retry time.
    rig.Fake.BeginStatus = OS_EBUSY;
    request = Request(&rig, V4(10, 0, 0, 77), 10);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.BeginStatus = OS_EOK;
    request = Request(&rig, V4(10, 0, 0, 78), 11);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(!NetTestHasWork(&rig.Work, rig.Now));
    FinishSent(&rig, 2, OS_EOK);
    CHECK(NetTestHasWork(&rig.Work, rig.Now));
    Run(&rig);
    CHECK(rig.Fake.Sent == 4);
    FinishSent(&rig, 3, OS_EOK);

    // A bridge that never has room ends the request after the wait time.
    rig.Fake.BeginStatus = OS_EBUSY;
    request = Request(&rig, V4(10, 0, 0, 77), 20);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    for (rig.Now += 100; rig.Now <= 2200 + 1000; rig.Now += 100) {
        Run(&rig);
    }
    CHECK(rig.Fake.CompletedCookie[rig.Fake.Completions - 1] == 20);
    CHECK(rig.Fake.CompletedStatus[rig.Fake.Completions - 1] == OS_ETIMEOUT);
    CHECK(NetOutputIsIdle(rig.Output));
    FreeRig(&rig);
}

// A frame is only bound to an adapter when the bridge takes it. A result that
// says it never left voids that, and the request chooses again. A final result
// is never answered with a second frame.
// The bridge refuses a frame at once when its binding is gone (OS_ENOENT) or
// cannot send (OS_ENOTCONNECTED). The frame never left, so the request is not
// ended. It chooses again, a bounded number of times, and its payload stays
// with the engine meanwhile.
static void
TestTransmitRefusalChoosesAgain(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputStats_t   stats;

    NewRig(&rig, 4, 4096, 4);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 9), 1);

    // The first attempt is refused. The request is accepted all the same and
    // waits to choose again. When the bridge takes the frame, it is sent.
    rig.Fake.BeginStatus = OS_ENOENT;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(!NetPacketRefIsValid(&payload) && rig.Fake.Sent == 0 && rig.Fake.BeginCalls == 1);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.Accepted == 1 && stats.FramesRefused == 1 && stats.Committed == 0 && stats.LiveRequests == 1);
    rig.Fake.BeginStatus = OS_EOK;
    Run(&rig);
    CHECK(rig.Fake.Sent == 1 && rig.Fake.BeginCalls == 2 && rig.Fake.Completions == 0);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.Committed == 1 && stats.Reselections == 1 && stats.CommitsVoided == 0);
    FinishSent(&rig, 0, OS_EOK);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_EOK);

    // A bridge that keeps refusing ends the request once its two
    // reselections are used up. The request then ends with the status of the
    // last refusal, and everything it was charged is given back.
    rig.Fake.BeginStatus = OS_ENOTCONNECTED;
    rig.Fake.BeginCalls = 0;
    request.Cookie = 2;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    Run(&rig);
    CHECK(rig.Fake.BeginCalls == 3 && rig.Fake.Sent == 1);
    CHECK(rig.Fake.Completions == 2 && rig.Fake.CompletedCookie[1] == 2);
    CHECK(rig.Fake.CompletedStatus[1] == OS_ENOTCONNECTED);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.FramesRefused == 3 && stats.LiveRequests == 0 && stats.LiveBytes == 0);
    rig.Fake.BeginStatus = OS_EOK;

    // A refusal and a voided commit share the reselections of a request.
    request.Cookie = 3;
    rig.Fake.BeginStatus = OS_ENOENT;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.BeginStatus = OS_EOK;
    Run(&rig);
    CHECK(rig.Fake.Sent == 2);
    FinishSent(&rig, 1, OS_ENOENT);
    Run(&rig);
    CHECK(rig.Fake.Sent == 3 && rig.Fake.Completions == 2);
    FinishSent(&rig, 2, OS_ENOENT);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedStatus[2] == OS_ENOENT);
    FreeRig(&rig);
}

// No frame waits in the bridge, so the engine decides which waiting request
// tries first when there is room again. Control and data take turns, starting
// with control, and each class keeps the order its requests came in.
static void
TestControlAndDataTakeTurns(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    const enum NetPacketClass expectedClass[5] = {
        NET_PACKET_CLASS_CONTROL, NET_PACKET_CLASS_DATA, NET_PACKET_CLASS_CONTROL,
        NET_PACKET_CLASS_DATA, NET_PACKET_CLASS_DATA
    };
    const uint64_t     expectedCookie[5] = { 10, 1, 11, 2, 3 };
    uint32_t           i;

    NewRigWithReserve(&rig, 8, 4096, 0, 3, 1024);
    OneInterface(&rig, &eth);

    // The bridge has no room. Three data requests come first, then two
    // control requests, and all of them wait.
    rig.Fake.BeginStatus = OS_EBUSY;
    for (i = 0; i < 3; i++) {
        request = Request(&rig, V4(10, 0, 0, 77), i + 1);
        payload = MakePayload(&rig, 100);
        CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    }
    for (i = 0; i < 2; i++) {
        request = Request(&rig, V4(10, 0, 0, 77), i + 10);
        payload = MakeClassPayload(&rig, 100, NET_PACKET_CLASS_CONTROL);
        CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    }
    CHECK(rig.Fake.Sent == 0 && !NetTestHasWork(&rig.Work, rig.Now));

    // There is room again at the retry time. A control request goes first
    // although it came last, and data is not held back by the second one.
    rig.Fake.BeginStatus = OS_EOK;
    rig.Now += 100;
    Run(&rig);
    CHECK(rig.Fake.Sent == 5);
    for (i = 0; i < 5; i++) {
        CHECK(rig.Fake.BlockPools[i] == expectedClass[i]);
        FinishSent(&rig, i, OS_EOK);
        CHECK(rig.Fake.CompletedCookie[i] == expectedCookie[i]);
    }

    // With requests of one class only, that class is not kept waiting for a
    // turn of the other.
    rig.Fake.BeginStatus = OS_EBUSY;
    for (i = 0; i < 2; i++) {
        request = Request(&rig, V4(10, 0, 0, 77), i + 20);
        payload = MakeClassPayload(&rig, 100, NET_PACKET_CLASS_CONTROL);
        CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    }
    rig.Fake.BeginStatus = OS_EOK;
    rig.Now += 100;
    Run(&rig);
    CHECK(rig.Fake.Sent == 7);
    FinishSent(&rig, 5, OS_EOK);
    FinishSent(&rig, 6, OS_EOK);
    CHECK(rig.Fake.CompletedCookie[5] == 20 && rig.Fake.CompletedCookie[6] == 21);
    FreeRig(&rig);
}

static void
TestCommitAndVoid(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetBindingRef_t    first;
    NetBindingRef_t    second;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputStats_t   stats;
    NetInterfaceAttach_t attach = { .InstanceId = 20, .Mtu = 1500 };

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    CHECK_OK(NetInterfaceTableGetBinding(rig.World.Interfaces, &eth, &first));

    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Bindings[0].Generation == first.Generation);

    // The driver is replaced while the frame waits in the bridge. The bridge
    // refuses it for the old binding, and the request builds a new frame for the
    // new binding. Its choice, destination and source are the same.
    CHECK_OK(NetInterfaceTableDetach(rig.World.Interfaces, &eth));
    CHECK_OK(NetInterfaceTableAttach(rig.World.Interfaces, &eth, &attach, &second));
    CHECK_OK(NetInterfaceTableSetAdapterState(rig.World.Interfaces, &second, NET_INTERFACE_ADAPTER_RUNNING));
    CHECK_OK(NetInterfaceTableSetCarrier(rig.World.Interfaces, &second, true));
    FinishSent(&rig, 0, OS_ENOENT);
    CHECK(rig.Fake.Completions == 0 && NetTestHasWork(&rig.Work, rig.Now));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.CommitsVoided == 1 && stats.LiveRequests == 1);
    Run(&rig);
    CHECK(rig.Fake.Sent == 2 && rig.Fake.Bindings[1].Generation == second.Generation);
    CHECK(rig.Fake.Bindings[1].Generation != first.Generation && rig.Fake.BuildCalls == 2);
    CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(10, 0, 0, 2)));

    // The adapter finished with the frame. That is final, also for an error.
    FinishSent(&rig, 1, OS_EBUFFER);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_EBUFFER && rig.Fake.Sent == 2);
    CHECK(NetOutputIsIdle(rig.Output));

    // The commit is only voided a limited number of times.
    request = Request(&rig, V4(10, 0, 0, 77), 2);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    FinishSent(&rig, 2, OS_ENOTCONNECTED);
    Run(&rig);
    FinishSent(&rig, 3, OS_ENOTCONNECTED);
    Run(&rig);
    CHECK(rig.Fake.Sent == 5 && rig.Fake.Completions == 1);
    FinishSent(&rig, 4, OS_ENOTCONNECTED);
    CHECK(rig.Fake.Completions == 2 && rig.Fake.CompletedCookie[1] == 2 && rig.Fake.CompletedStatus[1] == OS_ENOTCONNECTED);

    // A void commit that cannot choose again ends with the reason.
    request = Request(&rig, V4(10, 0, 0, 77), 3);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetInterfaceTableSetAdminState(rig.World.Interfaces, &eth, false));
    FinishSent(&rig, 5, OS_ENOTCONNECTED);
    Run(&rig);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedStatus[2] == OS_EHOSTUNREACHABLE && rig.Fake.Sent == 6);
    FreeRig(&rig);
}

static void
TestCharges(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     first;
    NetPacketRef_t     second;
    NetPacketRef_t     third;
    NetOutputStats_t   stats;

    NewRig(&rig, 3, 300, 2);
    OneInterface(&rig, &eth);

    // The account limit counts the requests of one account, not of all.
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    request.Account = 7;
    first = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &first, rig.Now, NULL));
    request.Cookie = 2;
    second = MakePayload(&rig, 50);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &second, rig.Now, NULL));
    request.Cookie = 3;
    third = MakePayload(&rig, 10);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &third, rig.Now, NULL));
    CHECK(NetPacketRefIsValid(&third));
    request.Account = 8;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &third, rig.Now, NULL));

    // The records are used up, and the bytes of a request are charged.
    request.Account = 9;
    first = MakePayload(&rig, 10);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &first, rig.Now, NULL));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 3 && stats.LiveBytes == 160 && stats.Refused >= 2);

    // Ending a request gives its charges back exactly once.
    FinishSent(&rig, 0, OS_EOK);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 2 && stats.LiveBytes == 60);
    NetOutputOnTransmitted(rig.Output, rig.Fake.Cookies[0], OS_EOK, rig.Now);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 2 && stats.LiveBytes == 60 && stats.StaleResults == 1);
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &first));
    first = MakePayload(&rig, 250);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &first, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &first));
    first = MakePayload(&rig, 240);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &first, rig.Now, NULL));
    FinishSent(&rig, 1, OS_EOK);
    FinishSent(&rig, 2, OS_EOK);
    FinishSent(&rig, 3, OS_EOK);
    CHECK(NetOutputIsIdle(rig.Output));
    FreeRig(&rig);
}

typedef struct Resubmit {
    Rig_t* Rig;
    uint32_t Count;
} Resubmit_t;

static void
ResubmitCompletion(void* context, uint64_t cookie, oserr_t status)
{
    Resubmit_t*        resubmit = context;
    NetOutputRequest_t request = Request(resubmit->Rig, V4(10, 0, 0, 77), cookie + 1);
    NetPacketRef_t     payload = MakePayload(resubmit->Rig, 10);

    // The charges are back before the completion runs, so the one record is free.
    CHECK_STATUS(OS_EOK, status);
    request.Completion = FakeCompletion;
    CHECK_OK(NetOutputSubmit(resubmit->Rig->Output, &request, &payload, resubmit->Rig->Now, NULL));
    resubmit->Count++;
}

static void
TestCompletionMaySubmit(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    Resubmit_t         resubmit;

    NewRig(&rig, 1, 4096, 0);
    OneInterface(&rig, &eth);
    resubmit.Rig = &rig;
    resubmit.Count = 0;
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    request.Completion = ResubmitCompletion;
    request.CompletionContext = &resubmit;
    payload = MakePayload(&rig, 10);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    FinishSent(&rig, 0, OS_EOK);
    CHECK(resubmit.Count == 1 && rig.Fake.Sent == 2);
    FinishSent(&rig, 1, OS_EOK);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedCookie[0] == 2 && NetOutputIsIdle(rig.Output));
    FreeRig(&rig);
}

static void
TestZonesThroughSubmit(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth0;
    NetInterfaceRef_t  eth1;
    NetInterface_t     entry1;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetAddress_t       prefix;
    NetRoute_t         route;

    NewRig(&rig, 4, 4096, 0);
    eth0 = AddInterface(rig.World.Interfaces, 1);
    eth1 = AddInterface(rig.World.Interfaces, 2);
    BringUp(rig.World.Interfaces, &eth0, 10, 1500);
    BringUp(rig.World.Interfaces, &eth1, 11, 1500);
    CHECK_OK(NetInterfaceTableGet(rig.World.Interfaces, &eth1, &entry1));
    AddAddress(rig.World.Addresses, &eth0, V6(0xFE, 0x80, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    AddAddress(rig.World.Addresses, &eth1, V6(0xFE, 0x80, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    {
        NetInterface_t entry0;
        CHECK_OK(NetInterfaceTableGet(rig.World.Interfaces, &eth0, &entry0));
        prefix = V6(0xFE, 0x80, 0, entry0.ZoneId);
        route = Route(prefix, 10, &eth0, 1);
        CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    }
    prefix = V6(0xFE, 0x80, 0, entry1.ZoneId);
    route = Route(prefix, 10, &eth1, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));

    // The zone picks the interface and the source of that interface, even though
    // both interfaces have the same link-local address.
    request = Request(&rig, V6(0xFE, 0x80, 9, entry1.ZoneId), 1);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Bindings[0].Interface.Slot == eth1.Slot);
    CHECK(rig.Fake.BuiltChoice.Source.ZoneId == entry1.ZoneId && rig.Fake.ResolveTarget.ZoneId == entry1.ZoneId);
    FinishSent(&rig, 0, OS_EOK);

    // Naming the interface instead of the zone gives the same.
    request = Request(&rig, V6(0xFE, 0x80, 9, 0), 2);
    request.Target.HasInterface = true;
    request.Target.Interface = eth1;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Bindings[1].Interface.Slot == eth1.Slot);
    FinishSent(&rig, 1, OS_EOK);

    // Without either, there is no way to know which link is meant.
    request = Request(&rig, V6(0xFE, 0x80, 9, 0), 3);
    payload = MakePayload(&rig, 100);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));

    // The interface of an accepted request stays pinned. When it goes away the
    // request does not move to another link, it ends.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V6(0xFE, 0x80, 9, entry1.ZoneId), 4);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    route = Route(prefix, 10, &eth1, 1);
    CHECK_OK(NetRouteTableRemove(rig.World.Routes, &route));
    Run(&rig);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedCookie[2] == 4 && rig.Fake.CompletedStatus[2] == OS_ENETUNREACH);
    FreeRig(&rig);
}

static void
TestCancellation(void)
{
    const oserr_t results[3] = { OS_EOK, OS_ENOENT, OS_ENOTCONNECTED };
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputRef_t     ref = NET_OUTPUT_REF_INVALID;
    NetOutputRef_t     stale;
    NetOutputStats_t   stats;
    uint32_t           i;

    NewRig(&rig, 1, 4096, 0);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
    CHECK(NetOutputRefIsValid(&ref));
    stale = ref;
    CHECK_OK(NetOutputCancel(rig.Output, &ref));
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_ECANCELLED);
    CHECK_STATUS(OS_ENOENT, NetOutputCancel(rig.Output, &stale));
    CHECK(NetOutputIsIdle(rig.Output));

    rig.Fake.ResolveStatus = OS_EOK;
    rig.Fake.BeginStatus = OS_EBUSY;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
    CHECK(ref.Slot == stale.Slot && ref.Generation != stale.Generation);
    CHECK_STATUS(OS_ENOENT, NetOutputCancel(rig.Output, &stale));
    CHECK_OK(NetOutputCancel(rig.Output, &ref));
    CHECK(rig.Fake.Completions == 2 && rig.Fake.CompletedStatus[1] == OS_ECANCELLED);

    // Cancellation after commitment waits for the bridge. Each actual result
    // reaches the caller, including a success that may have sent bytes.
    rig.Fake.BeginStatus = OS_EOK;
    for (i = 0; i < 3; i++) {
        payload = MakePayload(&rig, 100);
        CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
        CHECK_STATUS(OS_EINPROGRESS, NetOutputCancel(rig.Output, &ref));
        CHECK_STATUS(OS_EINPROGRESS, NetOutputCancel(rig.Output, &ref));
        CHECK(!NetOutputIsIdle(rig.Output) && rig.Fake.Completions == i + 2);
        FinishSent(&rig, i, results[i]);
        CHECK(rig.Fake.CompletedStatus[i + 2] == results[i]);
        CHECK_STATUS(OS_ENOENT, NetOutputCancel(rig.Output, &ref));
        CHECK(NetOutputIsIdle(rig.Output) && !NetTestHasWork(&rig.Work, rig.Now));
    }
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && stats.CommitsVoided == 0);
    FreeRig(&rig);
}

static void
TestOutputControlReserve(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputStats_t   stats;
    uint32_t           i;

    NewRigWithReserve(&rig, 4, 300, 0, 2, 100);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    for (i = 0; i < 2; i++) {
        payload = MakePayload(&rig, 50);
        CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    }
    payload = MakePayload(&rig, 1);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));

    // Control admission, packet construction and transmission still succeed
    // after data has used its request slots.
    rig.Fake.ResolveStatus = OS_EOK;
    payload = MakeClassPayload(&rig, 25, NET_PACKET_CLASS_CONTROL);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.BlockPools[0] == NET_PACKET_CLASS_CONTROL);
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    payload = MakeClassPayload(&rig, 25, NET_PACKET_CLASS_CONTROL);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    payload = MakeClassPayload(&rig, 1, NET_PACKET_CLASS_CONTROL);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 4 && stats.LiveBytes == 150);
    CHECK(stats.ControlLiveRequests == 2 && stats.ControlLiveBytes == 50);
    NetOutputQuiesce(rig.Output);
    FinishSent(&rig, 0, OS_EOK);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0);
    CHECK(stats.ControlLiveRequests == 0 && stats.ControlLiveBytes == 0);
    FreeRig(&rig);

    // Byte reserves apply even when there are unused request slots.
    NewRigWithReserve(&rig, 6, 300, 0, 3, 100);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    payload = MakePayload(&rig, 200);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    payload = MakePayload(&rig, 1);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    payload = MakeClassPayload(&rig, 100, NET_PACKET_CLASS_CONTROL);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    payload = MakeClassPayload(&rig, 1, NET_PACKET_CLASS_CONTROL);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    NetOutputQuiesce(rig.Output);
    FreeRig(&rig);

    // Data and control use separate per-account counts as well.
    NewRigWithReserve(&rig, 4, 300, 1, 2, 100);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    request.Account = 42;
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    payload = MakeClassPayload(&rig, 50, NET_PACKET_CLASS_CONTROL);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    NetOutputQuiesce(rig.Output);
    FreeRig(&rig);
}

// Each address family has its own resolver, builder and path MTU function.
// A function is set once, and a family without a builder sends nothing.
static void
TestFamilyFunctions(void)
{
    Rig_t              rig;
    NetOutput_t*       bare = NULL;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputConfig_t  config = {
        .MaxRequests = 4, .MaxBytes = 300, .MaxReselections = 2,
        .WaitNanoseconds = 1000, .RetryNanoseconds = 100,
        .BeginFrame = FakeBeginFrame, .CommitFrame = FakeCommitFrame, .AbortFrame = FakeAbortFrame
    };

    // The rig has set every function for both families.
    NewRig(&rig, 4, 300, 0);
    CHECK_STATUS(OS_EEXISTS, NetOutputSetResolver(rig.Output, NET_FAMILY_IPV4, FakeResolve, &rig.Fake));
    CHECK_STATUS(OS_EEXISTS, NetOutputSetBuilder(rig.Output, NET_FAMILY_IPV6, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EEXISTS, NetOutputSetPathMtu(rig.Output, NET_FAMILY_IPV4, FakePathMtu, &rig.Fake));

    CHECK_STATUS(OS_EEXISTS, NetOutputSetResolver(rig.Output, NET_FAMILY_IPV6, FakeResolve, &rig.Fake));
    CHECK_STATUS(OS_EEXISTS, NetOutputSetBuilder(rig.Output, NET_FAMILY_IPV4, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EEXISTS, NetOutputSetPathMtu(rig.Output, NET_FAMILY_IPV6, FakePathMtu, &rig.Fake));

    // Each of the three setters refuses a family that cannot have functions,
    // a missing function and a missing engine.
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetResolver(rig.Output, NET_FAMILY_NONE, FakeResolve, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetBuilder(rig.Output, (enum NetAddressFamily)9, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetPathMtu(rig.Output, NET_FAMILY_NONE, FakePathMtu, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetResolver(rig.Output, NET_FAMILY_IPV4, NULL, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetBuilder(rig.Output, NET_FAMILY_IPV4, NULL, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetPathMtu(rig.Output, NET_FAMILY_IPV4, NULL, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetResolver(NULL, NET_FAMILY_IPV4, FakeResolve, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetBuilder(NULL, NET_FAMILY_IPV4, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetPathMtu(NULL, NET_FAMILY_IPV4, FakePathMtu, &rig.Fake));

    // An engine that only has an IPv6 builder cannot send IPv4.
    config.FrameContext = &rig.Fake;
    CHECK_OK(NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses, rig.Fake.Packets,
                             &config, &bare));
    CHECK_OK(NetOutputSetBuilder(bare, NET_FAMILY_IPV6, FakeBuild, &rig.Fake));

    // A refused setter changes nothing, so each function can still be set
    // once for the other family.
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetResolver(bare, NET_FAMILY_IPV4, NULL, &rig.Fake));
    CHECK_OK(NetOutputSetResolver(bare, NET_FAMILY_IPV4, FakeResolve, &rig.Fake));
    CHECK_OK(NetOutputSetPathMtu(bare, NET_FAMILY_IPV4, FakePathMtu, &rig.Fake));
    CHECK_STATUS(OS_EEXISTS, NetOutputSetResolver(bare, NET_FAMILY_IPV4, FakeResolve, &rig.Fake));
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 10);
    CHECK_STATUS(OS_ENOTSUPPORTED, NetOutputSubmit(bare, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.BuildCalls == 0);
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    CHECK_OK(NetOutputDestroy(bare));
    FreeRig(&rig);
}

static void
TestControlReserveConfig(void)
{
    Rig_t              rig;
    NetOutput_t*       invalid = NULL;
    NetOutputConfig_t  config = {
        .MaxRequests = 4, .MaxBytes = 300,
        .WaitNanoseconds = 1000, .RetryNanoseconds = 100,
        .BeginFrame = FakeBeginFrame, .CommitFrame = FakeCommitFrame, .AbortFrame = FakeAbortFrame
    };

    NewRig(&rig, 4, 300, 0);
    config.ControlRequests = 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses,
                                               rig.Fake.Packets, &config, &invalid));
    config.ControlRequests = 0;
    config.ControlBytes = 10;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses,
                                               rig.Fake.Packets, &config, &invalid));
    config.ControlRequests = config.MaxRequests;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses,
                                               rig.Fake.Packets, &config, &invalid));
    config.ControlRequests = 1;
    config.ControlBytes = config.MaxBytes;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses,
                                               rig.Fake.Packets, &config, &invalid));
    CHECK(invalid == NULL);
    FreeRig(&rig);
}

static void
TestPathMtuQuery(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth0;
    NetInterfaceRef_t  eth1;
    NetRoute_t         route;
    NetOutputRequest_t request;
    NetOutputChoice_t  choice;
    NetPacketRef_t     payload;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth0);
    eth1 = AddInterface(rig.World.Interfaces, 2);
    BringUp(rig.World.Interfaces, &eth1, 11, 1500);
    AddAddress(rig.World.Addresses, &eth1, V4(192, 168, 0, 2), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V4(0, 0, 0, 0), 0, &eth1, 2);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    rig.Fake.PathMtuByInterface[eth0.Slot] = 1000;
    rig.Fake.PathMtuByInterface[eth1.Slot] = 1200;
    request = Request(&rig, V4(8, 8, 8, 8), 1);

    CHECK_OK(NetOutputQueryChoice(rig.Output, &request.Target, rig.Now, &choice));
    CHECK(choice.Path.Interface.Slot == eth0.Slot && choice.EffectiveMtu == 1000);
    CHECK(IsSame(rig.Fake.PathMtuChoice.Source, V4(10, 0, 0, 2)));
    CHECK(rig.Fake.ResolveCalls == 0 && rig.Fake.BuildCalls == 0 && rig.Fake.BeginCalls == 0);
    payload = MakePayload(&rig, 1000);
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));

    request.Target.HasSource = true;
    request.Target.Source = V4(192, 168, 0, 2);
    CHECK_OK(NetOutputQueryChoice(rig.Output, &request.Target, rig.Now, &choice));
    CHECK(choice.Path.Interface.Slot == eth1.Slot && choice.EffectiveMtu == 1200 && choice.PathMtuGeneration == 7);
    CHECK(IsSame(rig.Fake.PathMtuChoice.Source, request.Target.Source));
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.BuiltChoice.Path.Interface.Slot == eth1.Slot && rig.Fake.BuiltChoice.EffectiveMtu == choice.EffectiveMtu);
    FinishSent(&rig, 0, OS_EOK);
    FreeRig(&rig);
}

// Plays UDP: writes its 8 byte header in front of the payload. Checksums
// records the checksum of each call. With Offload set it leaves the checksum
// to the adapter, as a transport does when it asks for the offload.
typedef struct UdpWriter {
    uint32_t Calls;
    uint16_t Checksums[4];
    bool     Offload;
} UdpWriter_t;

static oserr_t
WriteUdp(void* context, uint64_t now, NetPacketContext_t* packets, const NetOutputFrameInput_t* input,
         NetFrame_t* frame)
{
    UdpWriter_t*  writer = context;
    NetChecksum_t checksum;
    uint8_t       header[8] = { 0x12, 0x34, 0x56, 0x78, 0, 0, 0, 0 };
    uint32_t      start = NetFrameGetLength(frame);
    uint32_t      length;
    uint16_t      value;

    CHECK(writer->Calls < 4);
    CHECK_OK(NetPacketGetLength(packets, &input->Payload, &length));
    CHECK(input->SegmentLength == length + sizeof(header));
    header[4] = (uint8_t)((length + sizeof(header)) >> 8);
    header[5] = (uint8_t)(length + sizeof(header));

    // The checksum is computed over a header with a zero checksum field.
    NetChecksumInit(&checksum);
    CHECK_OK(NetChecksumAddPseudoIpv4(&checksum, input->Choice->Source.Bytes, input->Destination->Bytes,
                                      input->Protocol, length + sizeof(header)));
    if (writer->Offload) {
        // The field gets the folded pseudo-header sum, not inverted, and the
        // adapter sums the segment.
        value = (uint16_t)~NetChecksumFinish(&checksum);
    } else {
        NetChecksumAddBytes(&checksum, header, sizeof(header));
        CHECK_OK(NetChecksumAddPacket(packets, &input->Payload, 0, length, &checksum));
        value = NetChecksumFinish(&checksum);
        if (value == 0) {
            value = UINT16_MAX;
        }
    }
    header[6] = (uint8_t)(value >> 8);
    header[7] = (uint8_t)value;

    // The payload follows from the packet of the request.
    CHECK_OK(NetFrameAppend(frame, header, sizeof(header)));
    if (writer->Offload) {
        CHECK_OK(NetFrameSetChecksum(frame, start, 6, true));
    }
    CHECK_OK(NetFrameAppendPacket(packets, frame, &input->Payload, 0, length));
    writer->Checksums[writer->Calls++] = value;
    return OS_EOK;
}

// A transport writes its header and the payload straight into the frame, for
// the source that each attempt chose.
static void
TestTransportSegment(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth0;
    NetInterfaceRef_t  eth1;
    NetRoute_t         route;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetPacketRef_t     original;
    NetChecksum_t      checksum;
    NetOutputStats_t   stats;
    UdpWriter_t        writer = { 0 };
    uint8_t            bytes[100];
    uint32_t           i;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth0);
    eth1 = AddInterface(rig.World.Interfaces, 2);
    BringUp(rig.World.Interfaces, &eth1, 11, 1500);
    AddAddress(rig.World.Addresses, &eth1, V4(192, 168, 0, 2), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V4(0, 0, 0, 0), 0, &eth1, 2);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    request = Request(&rig, V4(8, 8, 8, 8), 1);
    request.WriteSegment = WriteUdp;
    request.WriteSegmentContext = &writer;
    request.SegmentLength = sizeof(bytes) + 8;
    request.Ip.HopLimit = 37;
    request.Ip.TrafficClass = 0xB8;
    request.Ip.Fragmentation = NET_OUTPUT_FRAGMENT_FORBID;
    payload = MakePayload(&rig, sizeof(bytes));
    original = payload;

    // The first attempt writes the whole frame, and then the adapter turns
    // out to be gone. The frame never left, so the request chooses again.
    rig.Fake.CommitStatus = OS_ENOENT;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(writer.Calls == 1 && rig.Fake.Sent == 0 && !rig.Fake.FrameOpen);

    // Reselecting changes the UDP pseudo-header source. Each attempt writes
    // the segment again from the same immutable application bytes.
    CHECK_OK(NetInterfaceTableSetAdminState(rig.World.Interfaces, &eth0, false));
    rig.Fake.CommitStatus = OS_EOK;
    Run(&rig);
    CHECK(writer.Calls == 2 && writer.Checksums[0] != writer.Checksums[1]);
    CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(192, 168, 0, 2)));
    CHECK(rig.Fake.BuiltIp.HopLimit == 37 && rig.Fake.BuiltIp.TrafficClass == 0xB8);
    CHECK(rig.Fake.BuiltIp.Fragmentation == NET_OUTPUT_FRAGMENT_FORBID);

    // The builder was told the length of the segment before it was written,
    // and the frame is the 34 header bytes of the builder and that segment.
    CHECK(rig.Fake.BuiltSegmentLength == sizeof(bytes) + 8);
    CHECK(rig.Fake.Sent == 1 && rig.Fake.LastLength == 34 + sizeof(bytes) + 8);
    CHECK(rig.Fake.BuiltPayloadLength == sizeof(bytes) + 8 && rig.Fake.LastChecksum.Start == 0);
    NetChecksumInit(&checksum);
    CHECK_OK(NetChecksumAddPseudoIpv4(&checksum, rig.Fake.BuiltChoice.Source.Bytes, request.Target.Destination.Bytes,
                                    request.Protocol, rig.Fake.BuiltPayloadLength));
    NetChecksumAddBytes(&checksum, rig.Fake.BuiltPayload, rig.Fake.BuiltPayloadLength);
    CHECK(NetChecksumIsValid(&checksum));

    // The payload reached the slot, and the bytes after the frame are the
    // stale ones the slot had before.
    for (i = 0; i < sizeof(bytes); i++) {
        CHECK(rig.Fake.BuiltPayload[8 + i] == 0x5A);
    }
    CHECK(rig.Fake.Slot[rig.Fake.LastLength] == 0xCC);
    CHECK_OK(NetPacketCopyTo(rig.Fake.Packets, &original, 0, sizeof(bytes), bytes, sizeof(bytes)));
    for (i = 0; i < sizeof(bytes); i++) {
        CHECK(bytes[i] == 0x5A);
    }
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.FramesRefused == 1 && stats.FramesAborted == 0 && stats.Committed == 1);
    FinishSent(&rig, 0, OS_EOK);

    // The transport header counts for the MTU, and the request is refused
    // before a frame begins or a byte is written.
    rig.Fake.PathMtu = 125;
    rig.Fake.BeginCalls = 0;
    payload = MakePayload(&rig, sizeof(bytes));
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(NetPacketRefIsValid(&payload) && writer.Calls == 2 && rig.Fake.BeginCalls == 0);
    rig.Fake.PathMtu = 0;

    // A transport that leaves the checksum to the adapter names its field,
    // and the request reaches the bridge with the frame.
    writer.Offload = true;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Sent == 2 && writer.Calls == 3);
    CHECK(rig.Fake.LastChecksum.Start == 34 && rig.Fake.LastChecksum.Offset == 6 && rig.Fake.LastChecksum.Udp);
    CHECK(rig.Fake.BuiltPayload[6] == (uint8_t)(writer.Checksums[2] >> 8));
    CHECK(rig.Fake.BuiltPayload[7] == (uint8_t)writer.Checksums[2]);
    FinishSent(&rig, 1, OS_EOK);
    FreeRig(&rig);
}

// The ways a WriteSegment function can go wrong. The value at context picks
// one: 0 fails after it wrote a part, 1 appends less than the request named,
// 2 appends more, and 3 appends nothing.
static oserr_t
BadWriteSegment(void* context, uint64_t now, NetPacketContext_t* packets, const NetOutputFrameInput_t* input,
                NetFrame_t* frame)
{
    uint32_t mode = *(uint32_t*)context;
    uint8_t  bytes[40] = { 0 };

    if (mode == 0) {
        CHECK_OK(NetFrameAppend(frame, bytes, 4));
        return OS_EOOM;
    }
    if (mode == 1) {
        CHECK_OK(NetFrameAppend(frame, bytes, input->SegmentLength - 1));
    }
    if (mode == 2) {
        CHECK_OK(NetFrameAppend(frame, bytes, input->SegmentLength + 1));
    }
    return OS_EOK;
}

// A segment that cannot be written, or that has another length than the IP
// header was told, ends the request. The frame is aborted, so the adapter slot
// goes back, and the payload stays with the caller.
static void
TestSegmentFailures(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputRef_t     ref;
    NetPacketStats_t   before;
    NetPacketStats_t   after;
    NetOutputStats_t   stats;
    uint32_t           mode;
    uint8_t            byte;

    NewRigWithReserve(&rig, 4, 1024, 0, 2, 256);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    request.WriteSegment = BadWriteSegment;
    request.WriteSegmentContext = &mode;
    request.SegmentLength = 28;
    // A failure of WriteSegment is reported with its own error. A segment of
    // the wrong length is a bad argument.
    for (mode = 0; mode < 4; mode++) {
        oserr_t expected = mode == 0 ? OS_EOOM : OS_EINVALPARAMS;

        payload = MakeClassPayload(&rig, 20, NET_PACKET_CLASS_CONTROL);
        NetPacketGetStats(rig.Fake.Packets, &before);
        ref = (NetOutputRef_t) { 1, 99 };
        CHECK_STATUS(expected, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
        CHECK(!NetOutputRefIsValid(&ref) && NetPacketRefIsValid(&payload));
        CHECK(rig.Fake.Aborts == mode + 1 && !rig.Fake.FrameOpen && rig.Fake.Sent == 0);
        CHECK_OK(NetPacketCopyTo(rig.Fake.Packets, &payload, 0, 1, &byte, 1));
        CHECK(byte == 0x5A);
        NetPacketGetStats(rig.Fake.Packets, &after);
        CHECK(after.PacketsInUse == before.PacketsInUse);
        CHECK(after.InternalBlocksInUse == before.InternalBlocksInUse);
        NetOutputGetStats(rig.Output, &stats);
        CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && stats.FramesAborted == mode + 1);
        CHECK(stats.ControlLiveRequests == 0 && stats.ControlLiveBytes == 0);
        CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    }

    // A WriteSegment function appends at least a header, so a request that
    // names no length for it is refused before anything begins.
    rig.Fake.BeginCalls = 0;
    request.SegmentLength = 0;
    payload = MakePayload(&rig, 20);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.BeginCalls == 0 && rig.Fake.BuildCalls == 4);

    // Without a WriteSegment function the payload is the segment. A frame
    // that is too small for it, because the adapter slot is, is aborted too.
    request.WriteSegment = NULL;
    rig.Fake.FrameLimit = 34 + 19;
    CHECK_STATUS(OS_EBUFFER, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Aborts == 5 && !rig.Fake.FrameOpen && rig.Fake.Sent == 0);
    rig.Fake.FrameLimit = 34 + 20;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Sent == 1 && rig.Fake.LastLength == 54 && rig.Fake.BuiltPayload[19] == 0x5A);
    FinishSent(&rig, 0, OS_EOK);
    FreeRig(&rig);
}

// A builder that fails, and a commit that the bridge refuses for good, end
// the request with their own error. Neither leaves a frame open, and the
// payload stays with the caller.
static void
TestBuildFailures(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetPacketStats_t   before;
    NetPacketStats_t   after;
    NetOutputStats_t   stats;
    uint8_t            byte;

    NewRig(&rig, 4, 1024, 0);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 20);
    NetPacketGetStats(rig.Fake.Packets, &before);

    // The builder fails. The frame was begun for it, and is aborted.
    rig.Fake.BuildStatus = OS_EOOM;
    CHECK_STATUS(OS_EOOM, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.BuildStatus = OS_EOK;
    CHECK(rig.Fake.BuildCalls == 1 && rig.Fake.BeginCalls == 1 && rig.Fake.Aborts == 1);
    CHECK(rig.Fake.CommitCalls == 0 && !rig.Fake.FrameOpen);

    // The commit fails with an error that does not say the frame never left.
    // The commit itself ended the frame, so the engine aborts nothing.
    rig.Fake.CommitStatus = OS_EUNKNOWN;
    CHECK_STATUS(OS_EUNKNOWN, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.CommitStatus = OS_EOK;
    CHECK(rig.Fake.CommitCalls == 1 && rig.Fake.Aborts == 1 && !rig.Fake.FrameOpen);

    // The payload is still there and can be read, and no packet was made.
    CHECK(NetPacketRefIsValid(&payload));
    CHECK_OK(NetPacketCopyTo(rig.Fake.Packets, &payload, 0, 1, &byte, 1));
    CHECK(byte == 0x5A);
    NetPacketGetStats(rig.Fake.Packets, &after);
    CHECK(after.PacketsInUse == before.PacketsInUse);
    CHECK(after.InternalBlocksInUse == before.InternalBlocksInUse);

    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && stats.Committed == 0 && stats.FramesAborted == 1);
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    FreeRig(&rig);
}

// The engine works with a live usage of its own. The four live fields of the
// statistics are a copy of it, so wiping the statistics while requests are
// alive changes nothing about the limits, the idle check or the destroy check.
static void
TestLiveUsageIsNotAStatistic(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputStats_t   stats;

    NewRigWithReserve(&rig, 4, 300, 0, 2, 100);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 150);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    payload = MakeClassPayload(&rig, 60, NET_PACKET_CLASS_CONTROL);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));

    // What a caller reads is filled in from the usage of the engine. The
    // statistics that the engine keeps hold no live counts.
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 2 && stats.LiveBytes == 210);
    CHECK(stats.ControlLiveRequests == 1 && stats.ControlLiveBytes == 60);
    CHECK(rig.Output->Stats.LiveRequests == 0 && rig.Output->Stats.LiveBytes == 0);
    CHECK(rig.Output->Stats.ControlLiveRequests == 0 && rig.Output->Stats.ControlLiveBytes == 0);

    // The statistics are wiped, as a reset of them would do.
    memset(&rig.Output->Stats, 0, sizeof(rig.Output->Stats));
    CHECK(!NetOutputIsIdle(rig.Output));
    CHECK_STATUS(OS_EBUSY, NetOutputDestroy(rig.Output));

    // The limits still count the two live requests: 150 of 200 data bytes and
    // 60 of 100 control bytes are in use.
    payload = MakePayload(&rig, 51);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    payload = MakeClassPayload(&rig, 41, NET_PACKET_CLASS_CONTROL);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    payload = MakePayload(&rig, 50);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));

    // Data has two of the four records, and both are taken now.
    payload = MakePayload(&rig, 0);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 3 && stats.LiveBytes == 260);
    CHECK(stats.ControlLiveRequests == 1 && stats.ControlLiveBytes == 60);

    // The engine is idle once the three requests have ended.
    FinishSent(&rig, 0, OS_EOK);
    FinishSent(&rig, 1, OS_EOK);
    CHECK(!NetOutputIsIdle(rig.Output));
    FinishSent(&rig, 2, OS_EOK);
    CHECK(NetOutputIsIdle(rig.Output));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0);
    CHECK(stats.ControlLiveRequests == 0 && stats.ControlLiveBytes == 0);
    FreeRig(&rig);
}

static void
TestBuiltFrameMtu(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    rig.Fake.PathMtu = 125;
    rig.Fake.BuildHeaderLength = 50;
    payload = MakePayload(&rig, 100);
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    // The frame was begun for the builder, and aborted once its header was
    // known to be too long.
    CHECK(NetPacketRefIsValid(&payload) && rig.Fake.Sent == 0 && rig.Fake.Aborts == 1 && !rig.Fake.FrameOpen);
    rig.Fake.BuildHeaderLength = 39;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Sent == 1);
    FinishSent(&rig, 0, OS_EOK);

    // The MTU applies to the frame without the link header that Build
    // reported. The same 143 byte frame is too long with a 14 byte link header
    // (129 bytes of IP) and fits with an 18 byte one (125 bytes of IP).
    rig.Fake.BuildHeaderLength = 43;
    payload = MakePayload(&rig, 100);
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(NetPacketRefIsValid(&payload) && rig.Fake.Sent == 1);
    rig.Fake.BuildLinkHeaderSize = 18;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.Sent == 2);
    FinishSent(&rig, 1, OS_EOK);
    rig.Fake.BuildLinkHeaderSize = 0;

    // A link header that is longer than the frame is refused.
    rig.Fake.BuildHeaderLength = 1;
    payload = MakePayload(&rig, 0);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    FreeRig(&rig);
}

static void
TestIpAttributes(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetRoute_t         route;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 100);
    request.Ip.FlowLabel = 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    request.Ip.FlowLabel = 0;
    request.Ip.Fragmentation = (enum NetOutputFragmentation)-1;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    request.Ip.Fragmentation = (enum NetOutputFragmentation)(NET_OUTPUT_FRAGMENT_ALLOW + 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));

    AddAddress(rig.World.Addresses, &eth, V6(0x20, 0x01, 2, 0), 64,
               NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V6(0, 0, 0, 0), 0, &eth, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    request.Target.Destination = V6(0x20, 0x01, 9, 0);
    request.Ip.Fragmentation = NET_OUTPUT_FRAGMENT_ALLOW;
    request.Ip.FlowLabel = 0x100000;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    request.Ip.FlowLabel = 0xABCDE;
    request.Ip.HopLimit = 0;
    request.Ip.TrafficClass = 0xB9;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(rig.Fake.BuiltIp.FlowLabel == 0xABCDE && rig.Fake.BuiltIp.HopLimit == 0);
    CHECK(rig.Fake.BuiltIp.TrafficClass == 0xB9 && rig.Fake.BuiltIp.Fragmentation == NET_OUTPUT_FRAGMENT_ALLOW);
    FinishSent(&rig, 0, OS_EOK);
    FreeRig(&rig);
}

static void
TestQuiesce(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);

    // One request is committed, and two wait.
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(10, 0, 0, 78), 2);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    rig.Fake.ResolveStatus = OS_EOK;
    rig.Fake.BeginStatus = OS_EBUSY;
    request = Request(&rig, V4(10, 0, 0, 79), 3);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));

    // The waiting ones are cancelled at once. The committed one is not idle
    // until the bridge reports, and then it does not choose again.
    NetOutputQuiesce(rig.Output);
    CHECK(rig.Fake.Completions == 2);
    CHECK(rig.Fake.CompletedStatus[0] == OS_ECANCELLED && rig.Fake.CompletedStatus[1] == OS_ECANCELLED);
    CHECK(!NetOutputIsIdle(rig.Output) && !NetTestHasWork(&rig.Work, rig.Now));
    payload = MakePayload(&rig, 10);
    request = Request(&rig, V4(10, 0, 0, 77), 4);
    CHECK_STATUS(OS_ENOTCONNECTED, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    CHECK_STATUS(OS_EBUSY, NetOutputDestroy(rig.Output));
    FinishSent(&rig, 0, OS_ENOENT);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedCookie[2] == 1 && rig.Fake.CompletedStatus[2] == OS_ENOENT);
    CHECK(NetOutputIsIdle(rig.Output));
    FreeRig(&rig);
}

// The last generation a request record can have. The cookie of a transmit has
// room for 31 bits of generation (see output.c).
#define LAST_REQUEST_GENERATION 0x7FFFFFFFU

// A record that has used its last generation is never used again. References
// and transmit results of its last request must not reach it, and it does not
// count as a request.
static void
TestRetiredRecord(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputRef_t     last = NET_OUTPUT_REF_INVALID;
    NetOutputRef_t     ref = NET_OUTPUT_REF_INVALID;
    NetOutputStats_t   stats;
    uint64_t           lastCookie;

    NewRig(&rig, 2, 4096, 0);
    OneInterface(&rig, &eth);

    // The first record is on its last generation. It still carries one request.
    rig.Output->Records[0].Generation = LAST_REQUEST_GENERATION;
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &last));
    CHECK(last.Slot == 0 && last.Generation == LAST_REQUEST_GENERATION);
    lastCookie = rig.Fake.Cookies[0];
    FinishSent(&rig, 0, OS_EOK);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_EOK);
    CHECK(rig.Output->Records[0].State == NET_OUTPUT_RECORD_RETIRED);
    CHECK(NetOutputIsIdle(rig.Output));

    // The record kept its generation, so only its state keeps the old
    // reference and the old cookie away from it.
    CHECK_STATUS(OS_ENOENT, NetOutputCancel(rig.Output, &last));
    NetOutputOnTransmitted(rig.Output, lastCookie, OS_EOK, rig.Now);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.StaleResults == 1 && stats.Completed == 1 && stats.LiveRequests == 0);

    // The next request takes the other record, and nothing takes the retired one.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(10, 0, 0, 78), 2);
    request.Account = 9;
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
    CHECK(ref.Slot == 1);
    request = Request(&rig, V4(10, 0, 0, 79), 3);
    request.Account = 9;
    payload = MakePayload(&rig, 100);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    CHECK(!NetTestHasWork(&rig.Work, rig.Now));

    // Quiesce ends the one waiting request and leaves the retired record alone.
    NetOutputQuiesce(rig.Output);
    CHECK(rig.Fake.Completions == 2 && rig.Fake.CompletedCookie[1] == 2);
    CHECK(rig.Fake.CompletedStatus[1] == OS_ECANCELLED);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && stats.Completed == 2);
    CHECK(rig.Output->Records[0].State == NET_OUTPUT_RECORD_RETIRED);
    FreeRig(&rig);
}

// Collects what the engine logs. The log macros of the host tests print to
// stderr when NET_TEST_VERBOSE is set, so stderr goes to a temporary file while
// a capture is open. A check that fails in that time still aborts the test, but
// its message ends up in that file. Keep checks outside of a capture.
typedef struct LogCapture {
    FILE* File;
    int   SavedStderr;
    bool  WasVerbose;
} LogCapture_t;

static void
BeginLogCapture(
    LogCapture_t* capture)
{
    capture->WasVerbose = getenv("NET_TEST_VERBOSE") != NULL;
    capture->File = tmpfile();
    CHECK(capture->File != NULL);
    CHECK(setenv("NET_TEST_VERBOSE", "1", 1) == 0);
    fflush(stderr);
    capture->SavedStderr = dup(STDERR_FILENO);
    CHECK(capture->SavedStderr >= 0);
    CHECK(dup2(fileno(capture->File), STDERR_FILENO) >= 0);
}

// Closes a capture and copies what was logged to text, as a string.
static void
EndLogCapture(
    LogCapture_t* capture,
    char*         text,
    size_t        size)
{
    size_t length;

    fflush(stderr);
    CHECK(dup2(capture->SavedStderr, STDERR_FILENO) >= 0);
    close(capture->SavedStderr);
    if (!capture->WasVerbose) {
        CHECK(unsetenv("NET_TEST_VERBOSE") == 0);
    }
    rewind(capture->File);
    length = fread(text, 1, size - 1, capture->File);
    text[length] = '\0';
    fclose(capture->File);
}

// A request that gives up waiting and a commit that is voided each leave one
// warning with the slot and the status. A request that is sent and finishes
// leaves nothing.
static void
TestWarnings(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    NetOutputRef_t     ref = NET_OUTPUT_REF_INVALID;
    LogCapture_t       capture;
    char               log[512];
    char               expected[256];

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);

    // The normal path: accepted, sent and finished.
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    payload = MakePayload(&rig, 100);
    BeginLogCapture(&capture);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
    FinishSent(&rig, 0, OS_EOK);
    EndLogCapture(&capture, log, sizeof(log));
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_EOK);
    CHECK(log[0] == '\0');

    // A neighbor that never answers.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    request = Request(&rig, V4(10, 0, 0, 78), 2);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
    rig.Now += 1000;
    BeginLogCapture(&capture);
    Run(&rig);
    EndLogCapture(&capture, log, sizeof(log));
    CHECK(rig.Fake.Completions == 2 && rig.Fake.CompletedStatus[1] == OS_EHOSTUNREACHABLE);
    snprintf(expected, sizeof(expected), "[WARN] NET-OUTPUT: request slot %u timed out waiting for a neighbor: %u\n",
             ref.Slot, (unsigned)OS_EHOSTUNREACHABLE);
    CHECK(strcmp(log, expected) == 0);

    // A bridge that never has room.
    rig.Fake.ResolveStatus = OS_EOK;
    rig.Fake.BeginStatus = OS_EBUSY;
    request = Request(&rig, V4(10, 0, 0, 79), 3);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
    rig.Now += 1000;
    BeginLogCapture(&capture);
    Run(&rig);
    EndLogCapture(&capture, log, sizeof(log));
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedStatus[2] == OS_ETIMEOUT);
    snprintf(expected, sizeof(expected),
             "[WARN] NET-OUTPUT: request slot %u timed out waiting for room in the bridge: %u\n",
             ref.Slot, (unsigned)OS_ETIMEOUT);
    CHECK(strcmp(log, expected) == 0);

    // A committed frame that never left. The request stays and chooses again,
    // which is quiet when it works.
    rig.Fake.BeginStatus = OS_EOK;
    request = Request(&rig, V4(10, 0, 0, 80), 4);
    payload = MakePayload(&rig, 100);
    CHECK_OK(NetOutputSubmit(rig.Output, &request, &payload, rig.Now, &ref));
    BeginLogCapture(&capture);
    FinishSent(&rig, 1, OS_ENOENT);
    EndLogCapture(&capture, log, sizeof(log));
    CHECK(rig.Fake.Completions == 3 && NetTestHasWork(&rig.Work, rig.Now));
    snprintf(expected, sizeof(expected),
             "[WARN] NET-OUTPUT: the frame of request slot %u never left, commit voided (reselection 1 of 2): %u\n",
             ref.Slot, (unsigned)OS_ENOENT);
    CHECK(strcmp(log, expected) == 0);
    BeginLogCapture(&capture);
    Run(&rig);
    FinishSent(&rig, 2, OS_EOK);
    EndLogCapture(&capture, log, sizeof(log));
    CHECK(rig.Fake.Completions == 4 && rig.Fake.CompletedStatus[3] == OS_EOK);
    CHECK(log[0] == '\0' && NetOutputIsIdle(rig.Output));
    FreeRig(&rig);
}

// A request whose payload stays in the memory of its sender (a Stash
// function). The writer appends a header of 8 bytes and then the payload: from
// Memory while the engine has no packet, and from the packet afterwards.
// Memory is cleared once submit returns, so a read of it after that fails.
typedef struct MemoryWriter {
    const uint8_t*      Memory;
    uint32_t            Length;
    uint32_t            FromMemory;
    uint32_t            FromPacket;
    uint32_t            StashCalls;
    oserr_t             StashStatus;
    // What the stash hands back instead of a sealed data packet.
    enum NetPacketClass StashClass;
    bool                StashUnsealed;
    bool                StashLeavesPacket;
} MemoryWriter_t;

#define MEMORY_HEADER_LENGTH 8

static oserr_t
WriteFromMemory(void* context, uint64_t now, NetPacketContext_t* packets, const NetOutputFrameInput_t* input,
                NetFrame_t* frame)
{
    MemoryWriter_t* writer = context;
    uint8_t         header[MEMORY_HEADER_LENGTH] = { 0xAB };

    CHECK(input->SegmentLength == writer->Length + MEMORY_HEADER_LENGTH);
    CHECK_OK(NetFrameAppend(frame, header, sizeof(header)));
    if (NetPacketRefIsValid(&input->Payload)) {
        writer->FromPacket++;
        return NetFrameAppendPacket(packets, frame, &input->Payload, 0, writer->Length);
    }
    CHECK(writer->Memory != NULL);
    writer->FromMemory++;
    return NetFrameAppend(frame, writer->Memory, writer->Length);
}

static oserr_t
StashMemory(void* context, NetPacketContext_t* packets, NetPacketRef_t* payloadOut)
{
    MemoryWriter_t* writer = context;

    CHECK(writer->Memory != NULL && !NetPacketRefIsValid(payloadOut));
    writer->StashCalls++;
    if (writer->StashStatus != OS_EOK) {
        if (writer->StashLeavesPacket) {
            // A failing stash that left a packet behind. The engine frees it.
            CHECK_OK(NetPacketCreate(packets, 0, payloadOut));
        }
        return writer->StashStatus;
    }
    CHECK_OK(NetPacketCreateWithClass(packets, writer->StashClass, 0, payloadOut));
    CHECK_OK(NetPacketAppendCopy(packets, payloadOut, writer->Memory, writer->Length));
    if (!writer->StashUnsealed) {
        CHECK_OK(NetPacketSeal(packets, payloadOut));
    }
    return OS_EOK;
}

static NetOutputRequest_t
MemoryRequest(
    Rig_t*          rig,
    MemoryWriter_t* writer,
    uint64_t        cookie)
{
    NetOutputRequest_t request = Request(rig, V4(10, 0, 0, 77), cookie);

    request.WriteSegment = WriteFromMemory;
    request.WriteSegmentContext = writer;
    request.SegmentLength = writer->Length + MEMORY_HEADER_LENGTH;
    request.Stash = StashMemory;
    return request;
}

// Submits a request from memory and then clears the memory, as a sender does
// once submit has returned.
static oserr_t
SubmitFromMemory(
    Rig_t*          rig,
    MemoryWriter_t* writer,
    const uint8_t*  memory,
    uint64_t        cookie,
    NetOutputRef_t* refOut)
{
    NetOutputRequest_t request = MemoryRequest(rig, writer, cookie);
    oserr_t            oserr;

    writer->Memory = memory;
    oserr = NetOutputSubmit(rig->Output, &request, NULL, rig->Now, refOut);
    writer->Memory = NULL;
    return oserr;
}

// Tells if the last committed frame carries the header and the bytes of
// memory after it.
static bool
SentFromMemory(
    Rig_t*         rig,
    const uint8_t* memory,
    uint32_t       length)
{
    return rig->Fake.BuiltPayloadLength == length + MEMORY_HEADER_LENGTH &&
           rig->Fake.BuiltPayload[0] == 0xAB &&
           memcmp(&rig->Fake.BuiltPayload[MEMORY_HEADER_LENGTH], memory, length) == 0;
}

static void
FillMemory(
    uint8_t* memory,
    uint32_t length,
    uint8_t  seed)
{
    uint32_t i;
    for (i = 0; i < length; i++) {
        memory[i] = (uint8_t)(seed + i);
    }
}

// The fast path: the first attempt commits the frame straight from the memory
// of the sender, and no packet is ever made.
static void
TestMemoryFastPath(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    MemoryWriter_t    writer = { .Length = 300 };
    NetOutputStats_t  stats;
    NetPacketStats_t  packets;
    LogCapture_t      capture;
    char              log[512];
    uint8_t           memory[300];

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    FillMemory(memory, sizeof(memory), 1);

    // The whole path leaves no log, also when the request ends without a
    // payload packet to release.
    BeginLogCapture(&capture);
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 7, NULL));
    CHECK(rig.Fake.Sent == 1 && writer.FromMemory == 1 && writer.StashCalls == 0);
    CHECK(SentFromMemory(&rig, memory, sizeof(memory)));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 1 && stats.LiveBytes == sizeof(memory) + MEMORY_HEADER_LENGTH);
    CHECK(stats.Stashed == 0 && stats.Accepted == 1);
    NetPacketGetStats(rig.Fake.Packets, &packets);
    CHECK(packets.PacketsInUse == 0);

    FinishSent(&rig, 0, OS_EOK);
    EndLogCapture(&capture, log, sizeof(log));
    CHECK(log[0] == '\0');
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedCookie[0] == 7 && rig.Fake.CompletedStatus[0] == OS_EOK);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && stats.UnsentWithoutPayload == 0);
    FreeRig(&rig);
}

// A request that has to wait is stashed once, before submit returns, and
// every later attempt builds its frame from the packet.
static void
TestMemoryStashWhenWaiting(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    MemoryWriter_t    writer = { .Length = 200 };
    NetOutputStats_t  stats;
    NetPacketStats_t  packets;
    uint8_t           memory[200];

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    FillMemory(memory, sizeof(memory), 9);

    // A neighbor wait. No frame was begun, so the memory was never read.
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 1, NULL));
    CHECK(writer.StashCalls == 1 && writer.FromMemory == 0 && rig.Fake.Sent == 0);
    NetPacketGetStats(rig.Fake.Packets, &packets);
    CHECK(packets.PacketsInUse == 1);
    rig.Fake.ResolveStatus = OS_EOK;
    NetOutputNeighborChanged(rig.Output, NULL);
    Run(&rig);
    CHECK(rig.Fake.Sent == 1 && writer.FromPacket == 1 && writer.StashCalls == 1);
    CHECK(SentFromMemory(&rig, memory, sizeof(memory)));
    FinishSent(&rig, 0, OS_EOK);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_EOK);

    // A full bridge.
    rig.Fake.BeginStatus = OS_EBUSY;
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 2, NULL));
    CHECK(writer.StashCalls == 2 && writer.FromMemory == 0);
    rig.Fake.BeginStatus = OS_EOK;
    rig.Now += 100;
    Run(&rig);
    CHECK(rig.Fake.Sent == 2 && writer.FromPacket == 2 && SentFromMemory(&rig, memory, sizeof(memory)));

    // The bridge refuses the first frame at the commit, after it was written
    // from memory, so the request chooses again from a packet.
    FinishSent(&rig, 1, OS_EOK);
    rig.Fake.CommitStatus = OS_ENOENT;
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 3, NULL));
    CHECK(writer.FromMemory == 1 && writer.StashCalls == 3 && rig.Fake.Sent == 2);
    rig.Fake.CommitStatus = OS_EOK;
    Run(&rig);
    CHECK(rig.Fake.Sent == 3 && writer.FromPacket == 3 && SentFromMemory(&rig, memory, sizeof(memory)));

    // A stashed request whose commit is voided chooses again from its packet.
    FinishSent(&rig, 2, OS_ENOTCONNECTED);
    Run(&rig);
    CHECK(rig.Fake.Sent == 4 && writer.FromPacket == 4 && SentFromMemory(&rig, memory, sizeof(memory)));
    FinishSent(&rig, 3, OS_EOK);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedStatus[2] == OS_EOK);

    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.Stashed == 3 && stats.CommitsVoided == 1 && stats.UnsentWithoutPayload == 0);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0);
    FreeRig(&rig);
}

// A request that was committed straight from memory has nothing to build its
// frame from again. A result that says the frame never left ends it.
static void
TestMemoryCommitVoided(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    MemoryWriter_t    writer = { .Length = 50 };
    NetOutputStats_t  stats;
    uint8_t           memory[50];

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    FillMemory(memory, sizeof(memory), 3);

    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 1, NULL));
    FinishSent(&rig, 0, OS_ENOTCONNECTED);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_ENOTCONNECTED);
    CHECK(!NetTestHasWork(&rig.Work, rig.Now) && rig.Fake.BeginCalls == 1);
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 2, NULL));
    FinishSent(&rig, 1, OS_ENOENT);
    CHECK(rig.Fake.Completions == 2 && rig.Fake.CompletedStatus[1] == OS_ENOENT);

    // Any other result is final, as for every request, and is not counted.
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 3, NULL));
    FinishSent(&rig, 2, OS_EBUFFER);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedStatus[2] == OS_EBUFFER);

    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.UnsentWithoutPayload == 2 && stats.CommitsVoided == 0 && stats.Stashed == 0);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && writer.StashCalls == 0);
    FreeRig(&rig);
}

// A stash that fails drops the request before submit returns: no completion,
// nothing charged, nothing kept.
static void
TestMemoryStashFailures(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    MemoryWriter_t    writer = { .Length = 40 };
    NetOutputRef_t    ref = { 1, 1 };
    NetOutputStats_t  stats;
    uint8_t           memory[40];

    NewRig(&rig, 1, 4096, 0);
    OneInterface(&rig, &eth);
    FillMemory(memory, sizeof(memory), 5);
    rig.Fake.ResolveStatus = OS_EINPROGRESS;

    writer.StashStatus = OS_EBUSY;
    CHECK_STATUS(OS_EBUSY, SubmitFromMemory(&rig, &writer, memory, 1, &ref));
    CHECK(!NetOutputRefIsValid(&ref));
    writer.StashLeavesPacket = true;
    CHECK_STATUS(OS_EBUSY, SubmitFromMemory(&rig, &writer, memory, 1, NULL));
    writer.StashLeavesPacket = false;
    writer.StashStatus = OS_EOK;
    writer.StashClass = NET_PACKET_CLASS_CONTROL;
    CHECK_STATUS(OS_EINVALPARAMS, SubmitFromMemory(&rig, &writer, memory, 1, NULL));
    writer.StashClass = NET_PACKET_CLASS_DATA;
    writer.StashUnsealed = true;
    CHECK_STATUS(OS_EINVALPARAMS, SubmitFromMemory(&rig, &writer, memory, 1, NULL));
    writer.StashUnsealed = false;
    CHECK(writer.StashCalls == 4 && rig.Fake.Completions == 0);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 0 && stats.LiveBytes == 0 && stats.Refused == 4 && stats.Accepted == 0);
    CHECK(stats.Stashed == 0);

    // The only record is free again.
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 2, NULL));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveRequests == 1 && stats.Stashed == 1);
    NetOutputQuiesce(rig.Output);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_ECANCELLED);
    FreeRig(&rig);
}

// A request from memory names no payload packet and needs WriteSegment. Every
// other request needs a payload packet.
static void
TestMemoryRequestChecks(void)
{
    Rig_t              rig;
    NetInterfaceRef_t  eth;
    MemoryWriter_t     writer = { .Length = 40 };
    NetOutputRequest_t request;
    NetPacketRef_t     payload;
    uint8_t            memory[40] = { 0 };

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    writer.Memory = memory;

    request = MemoryRequest(&rig, &writer, 1);
    payload = MakePayload(&rig, 40);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK(NetPacketRefIsValid(&payload));
    request.WriteSegment = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, NULL, rig.Now, NULL));
    request = Request(&rig, V4(10, 0, 0, 77), 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSubmit(rig.Output, &request, NULL, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    CHECK(rig.Fake.BeginCalls == 0 && writer.StashCalls == 0 && NetOutputIsIdle(rig.Output));

    // A segment larger than the MTU is refused before anything is read.
    writer.Length = 1500;
    request = MemoryRequest(&rig, &writer, 2);
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSubmit(rig.Output, &request, NULL, rig.Now, NULL));
    CHECK(writer.FromMemory == 0 && writer.StashCalls == 0);
    FreeRig(&rig);
}

// Cancel and quiesce treat a request from memory like any other: a committed
// one waits for its result, and a stashed one gives its packet back.
static void
TestMemoryCancelAndQuiesce(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    MemoryWriter_t    writer = { .Length = 60 };
    NetOutputRef_t    ref;
    NetPacketStats_t  packets;
    uint8_t           memory[60];

    NewRig(&rig, 4, 4096, 0);
    OneInterface(&rig, &eth);
    FillMemory(memory, sizeof(memory), 7);

    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 1, &ref));
    CHECK_STATUS(OS_EINPROGRESS, NetOutputCancel(rig.Output, &ref));
    FinishSent(&rig, 0, OS_ENOENT);
    CHECK(rig.Fake.Completions == 1 && rig.Fake.CompletedStatus[0] == OS_ENOENT);

    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 2, &ref));
    CHECK_OK(NetOutputCancel(rig.Output, &ref));
    CHECK(rig.Fake.Completions == 2 && rig.Fake.CompletedStatus[1] == OS_ECANCELLED);
    NetPacketGetStats(rig.Fake.Packets, &packets);
    CHECK(packets.PacketsInUse == 0);

    // One committed straight from memory and one stashed while it waits.
    rig.Fake.ResolveStatus = OS_EOK;
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 3, NULL));
    rig.Fake.ResolveStatus = OS_EINPROGRESS;
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 4, NULL));
    NetOutputQuiesce(rig.Output);
    CHECK(rig.Fake.Completions == 3 && rig.Fake.CompletedCookie[2] == 4);
    CHECK(rig.Fake.CompletedStatus[2] == OS_ECANCELLED && !NetOutputIsIdle(rig.Output));
    FinishSent(&rig, 1, OS_EOK);
    CHECK(rig.Fake.Completions == 4 && rig.Fake.CompletedCookie[3] == 3 && NetOutputIsIdle(rig.Output));
    FreeRig(&rig);
}

// A request from memory is a data request, charged its segment length against
// the byte limit and counted on its account like any other request.
static void
TestMemoryLimits(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    MemoryWriter_t    writer = { .Length = 92 };
    NetOutputStats_t  stats;
    NetPacketRef_t    payload;
    NetOutputRequest_t request;
    uint8_t           memory[92] = { 0 };

    // Room for one segment of 100 bytes, and one request per account.
    NewRigWithReserve(&rig, 4, 150, 1, 1, 10);
    OneInterface(&rig, &eth);
    CHECK_OK(SubmitFromMemory(&rig, &writer, memory, 1, NULL));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveBytes == 100 && stats.ControlLiveBytes == 0 && stats.ControlLiveRequests == 0);
    CHECK(rig.Fake.BlockPools[0] == NET_PACKET_CLASS_DATA);
    CHECK_STATUS(OS_EBUSY, SubmitFromMemory(&rig, &writer, memory, 2, NULL));

    // The account limit, with room for the bytes.
    FinishSent(&rig, 0, OS_EOK);
    writer.Length = 10;
    request = MemoryRequest(&rig, &writer, 3);
    request.Account = 9;
    writer.Memory = memory;
    CHECK_OK(NetOutputSubmit(rig.Output, &request, NULL, rig.Now, NULL));
    request.Cookie = 4;
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, NULL, rig.Now, NULL));
    request = Request(&rig, V4(10, 0, 0, 77), 5);
    request.Account = 9;
    payload = MakePayload(&rig, 10);
    CHECK_STATUS(OS_EBUSY, NetOutputSubmit(rig.Output, &request, &payload, rig.Now, NULL));
    CHECK_OK(NetPacketRelease(rig.Fake.Packets, &payload));
    FinishSent(&rig, 1, OS_EOK);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.LiveBytes == 0 && stats.Refused == 3 && rig.Fake.Completions == 2);
    FreeRig(&rig);
}

int
main(void)
{
    TestScopes();
    TestAddressTable();
    TestSourceSelection();
    TestResolveTarget();
    TestJointSelection();
    TestLimitedBroadcastSelection();
    TestRequiredUnspecifiedSource();
    TestBroadcastDelivery();
    TestSendAndComplete();
    TestRequiredUnspecifiedSourceWaits();
    TestRefusedRequestsKeepThePayload();
    TestLoopbackStaysOnHost();
    TestNeighborWait();
    TestReselectionAfterChanges();
    TestCapacityWait();
    TestTransmitRefusalChoosesAgain();
    TestControlAndDataTakeTurns();
    TestCommitAndVoid();
    TestCharges();
    TestCompletionMaySubmit();
    TestZonesThroughSubmit();
    TestCancellation();
    TestOutputControlReserve();
    TestFamilyFunctions();
    TestControlReserveConfig();
    TestPathMtuQuery();
    TestTransportSegment();
    TestSegmentFailures();
    TestBuildFailures();
    TestLiveUsageIsNotAStatistic();
    TestBuiltFrameMtu();
    TestIpAttributes();
    TestQuiesce();
    TestRetiredRecord();
    TestMemoryFastPath();
    TestMemoryStashWhenWaiting();
    TestMemoryCommitVoided();
    TestMemoryStashFailures();
    TestMemoryRequestChecks();
    TestMemoryCancelAndQuiesce();
    TestMemoryLimits();
    TestWarnings();
    printf("output_test: ok\n");
    return 0;
}
