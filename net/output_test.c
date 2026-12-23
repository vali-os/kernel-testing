/**
 * Host tests for the address table, source selection and the IP output engine.
 */

#include "net_test.h"
#include "routing/output/output.h"
#include "routing/output/output-private.h"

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

typedef struct Fake {
    // The path MTU of every interface, or that of one interface slot. Zero
    // means that none is known.
    uint32_t                    PathMtu;
    uint32_t                    PathMtuByInterface[4];
    NetOutputChoice_t           PathMtuChoice;

    // What the builder does and what it was told in its last call. Zero for one
    // of the two lengths means the length of an Ethernet and an IPv4 header.
    uint32_t                    BuildHeaderLength;
    uint32_t                    BuildLinkHeaderSize;
    uint32_t                    BuildCalls;
    NetOutputChoice_t           BuiltChoice;
    NetAddress_t                BuiltDestination;
    NetOutputIpAttributes_t     BuiltIp;
    uint32_t                    BuiltSegmentLength;

    // The frame functions play the bridge. BeginStatus makes the begin fail.
    oserr_t                     BeginStatus;
    uint32_t                    BeginCalls;
    uint32_t                    Commits;
    uint32_t                    Aborts;
    bool                        FrameOpen;
    NetBindingRef_t             Binding;
    enum NetPacketClass         Class;
    enum NetFrameSender         Sender;
    uint8_t                     Slot[2048];
    uint32_t                    Length;
    NetOutputPacketCompletion_t Completion;

    // How many bytes WriteSegment appends more or less than the packet named.
    int32_t                     WriteDifference;
    uint32_t                    Writes;
} Fake_t;

static oserr_t
FakePathMtu(void* context, uint64_t now, const NetAddress_t* destination, const NetOutputChoice_t* choice,
            NetPathMtu_t* out)
{
    Fake_t*  fake = context;
    uint32_t mtu = fake->PathMtuByInterface[choice->Path.Interface.Slot];

    fake->PathMtuChoice = *choice;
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

// Plays the builder of an address family: appends a header of zero bytes in
// place of the link and IP headers.
static oserr_t
FakeBuild(void* context, uint64_t now, const NetOutputFrameInput_t* input, NetFrame_t* frame,
          uint32_t* linkHeaderSizeOut)
{
    Fake_t*  fake = context;
    uint8_t  header[74] = { 0 };
    uint32_t headerLength = fake->BuildHeaderLength != 0 ? fake->BuildHeaderLength : 34;

    CHECK(fake->FrameOpen && NetFrameGetLength(frame) == 0 && headerLength <= sizeof(header));
    fake->BuildCalls++;
    fake->BuiltChoice = *input->Choice;
    fake->BuiltDestination = *input->Destination;
    fake->BuiltIp = input->Ip;
    fake->BuiltSegmentLength = input->SegmentLength;
    CHECK_OK(NetFrameAppend(frame, header, headerLength));
    *linkHeaderSizeOut = fake->BuildLinkHeaderSize != 0 ? fake->BuildLinkHeaderSize : 14;
    return OS_EOK;
}

static oserr_t
FakeBeginFrame(void* context, const NetBindingRef_t* binding, enum NetPacketClass packetClass,
               enum NetFrameSender sender, NetFrame_t* frameOut)
{
    Fake_t* fake = context;

    memset(frameOut, 0, sizeof(*frameOut));
    fake->BeginCalls++;
    if (fake->BeginStatus != OS_EOK) {
        return fake->BeginStatus;
    }

    // One frame can be open at a time, as in the bridge.
    CHECK(!fake->FrameOpen);
    fake->FrameOpen = true;
    fake->Binding = *binding;
    fake->Class = packetClass;
    fake->Sender = sender;
    CHECK_OK(NetFrameInit(frameOut, fake->Slot, 1514, 1));
    return OS_EOK;
}

static oserr_t
FakeCommitPacket(void* context, NetFrame_t* frame, const NetOutputPacketCompletion_t* completion)
{
    Fake_t* fake = context;

    CHECK(fake->FrameOpen && NetFrameIsOpen(frame));
    fake->Length = NetFrameGetLength(frame);
    fake->Completion = *completion;
    fake->FrameOpen = false;
    fake->Commits++;
    memset(frame, 0, sizeof(*frame));
    return OS_EOK;
}

static oserr_t
FakeAbortFrame(void* context, NetFrame_t* frame)
{
    Fake_t* fake = context;

    CHECK(fake->FrameOpen && NetFrameIsOpen(frame));
    fake->FrameOpen = false;
    fake->Aborts++;
    memset(frame, 0, sizeof(*frame));
    return OS_EOK;
}

static oserr_t
FakeWriteSegment(void* context, uint64_t now, NetPacketContext_t* packets, const NetOutputFrameInput_t* input,
                 NetFrame_t* frame)
{
    static const uint8_t bytes[1600] = { 0 };
    Fake_t*              fake = context;
    uint32_t             length = (uint32_t)((int32_t)input->SegmentLength + fake->WriteDifference);

    CHECK(length <= sizeof(bytes));
    fake->Writes++;
    return NetFrameAppend(frame, bytes, length);
}

// The engine hands the completion to the bridge and never runs it here.
static void
FakeCompletion(void* context, uint64_t cookie, oserr_t status)
{
    CHECK(false);
}

typedef struct Rig {
    World_t             World;
    Fake_t              Fake;
    NetPacketContext_t* Packets;
    NetOutput_t*        Output;
} Rig_t;

static NetOutputConfig_t
Config(
    Rig_t* rig)
{
    return (NetOutputConfig_t) {
        .BeginFrame = FakeBeginFrame, .CommitPacket = FakeCommitPacket, .AbortFrame = FakeAbortFrame,
        .FrameContext = &rig->Fake
    };
}

// Creates an engine with the builder and the path MTU function of both address
// families, and without a neighbor cache. The sends that need a cache are in
// output_send_test.c.
static void
NewRig(
    Rig_t* rig)
{
    NetPacketConfig_t packets;
    NetOutputConfig_t config = Config(rig);
    uint32_t          family;

    memset(rig, 0, sizeof(*rig));
    rig->World = NewWorld();
    NetPacketConfigDefault(&packets);
    CHECK_OK(NetPacketContextCreate(&packets, &rig->Packets));
    CHECK_OK(NetOutputCreate(rig->World.Interfaces, rig->World.Routes, rig->World.Addresses, rig->Packets, &config,
                             &rig->Output));
    for (family = NET_FAMILY_IPV4; family <= NET_FAMILY_IPV6; family++) {
        CHECK_OK(NetOutputSetPathMtu(rig->Output, (enum NetAddressFamily)family, FakePathMtu, &rig->Fake));
        CHECK_OK(NetOutputSetBuilder(rig->Output, (enum NetAddressFamily)family, FakeBuild, &rig->Fake));
    }
}

static void
FreeRig(
    Rig_t* rig)
{
    CHECK(!rig->Fake.FrameOpen);
    NetOutputDestroy(rig->Output);
    CHECK_OK(NetPacketContextDestroy(rig->Packets));
    DestroyWorld(&rig->World);
}

static NetOutputPacket_t
Packet(
    Rig_t*       rig,
    NetAddress_t destination,
    uint32_t     length)
{
    return (NetOutputPacket_t) {
        .Target = { .Destination = destination }, .Protocol = 17,
        .WriteSegment = FakeWriteSegment, .WriteSegmentContext = &rig->Fake, .SegmentLength = length,
        .Sender = NET_FRAME_SENDER_UDP,
        .Completion = { .Function = FakeCompletion, .Context = &rig->Fake, .Cookie = 5 }
    };
}

static oserr_t
Send(
    Rig_t*       rig,
    NetAddress_t destination,
    uint32_t     length)
{
    NetOutputPacket_t packet = Packet(rig, destination, length);
    return NetOutputSend(rig->Output, &packet, 1000);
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

// A frame goes to the binding of the choice, for the sender that the packet
// names, and the bridge gets the completion as it is. Without a neighbor cache
// the frame is built without a link address.
static void
TestSendToBridge(void)
{
    static const enum NetFrameSender senders[3] = {
        NET_FRAME_SENDER_ICMP, NET_FRAME_SENDER_UDP, NET_FRAME_SENDER_TCP
    };
    Rig_t             rig;
    NetInterfaceRef_t eth;
    NetOutputPacket_t packet;
    NetOutputStats_t  stats;
    uint32_t          i;

    NewRig(&rig);
    OneInterface(&rig, &eth);
    for (i = 0; i < 3; i++) {
        packet = Packet(&rig, V4(10, 0, 0, 77), 100 + i);
        packet.Sender = senders[i];
        packet.Completion.Cookie = i;
        CHECK_OK(NetOutputSend(rig.Output, &packet, 1000));
        CHECK(rig.Fake.Commits == i + 1 && rig.Fake.Sender == senders[i] && rig.Fake.Class == NET_PACKET_CLASS_DATA);
        CHECK(NetInterfaceRefEquals(&rig.Fake.Binding.Interface, &eth) && rig.Fake.Length == 34 + 100 + i);
        CHECK(rig.Fake.Completion.Function == FakeCompletion && rig.Fake.Completion.Context == &rig.Fake);
        CHECK(rig.Fake.Completion.Cookie == i);
    }
    CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(10, 0, 0, 2)) && !rig.Fake.BuiltChoice.HasNeighbor);
    CHECK(rig.Fake.BuiltSegmentLength == 102 && IsSame(rig.Fake.BuiltDestination, V4(10, 0, 0, 77)));
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.PacketsSent == 3 && stats.PacketsRefused == 0 && stats.FramesAborted == 0);
    FreeRig(&rig);
}

// What cannot be sent is refused before a frame begins, and every status of the
// begin goes to the sender as it is. The engine does not try again.
static void
TestRefusals(void)
{
    static const oserr_t beginStatuses[4] = { OS_EBUSY, OS_ENOENT, OS_ENOTCONNECTED, OS_EUNKNOWN };
    NetInterfaceConfig_t config = { .Kind = NET_INTERFACE_KIND_LOOPBACK, .Mtu = 65536 };
    Rig_t                rig;
    NetInterfaceRef_t    eth;
    NetInterfaceRef_t    loopback;
    NetOutputPacket_t    packet;
    NetOutputStats_t     stats;
    NetRoute_t           route;
    uint32_t             i;

    NewRig(&rig);
    OneInterface(&rig, &eth);

    // No route, a scoped address without a zone and an unassigned source.
    CHECK_STATUS(OS_ENETUNREACH, Send(&rig, V6(0x20, 0x01, 1, 0), 100));
    CHECK_STATUS(OS_EINVALPARAMS, Send(&rig, V6(0xFE, 0x80, 1, 0), 100));
    packet = Packet(&rig, V4(10, 0, 0, 9), 100);
    packet.Target.HasSource = true;
    packet.Target.Source = V4(10, 0, 0, 3);
    CHECK_STATUS(OS_ENOENT, NetOutputSend(rig.Output, &packet, 1000));

    // Too big for the interface, and for the path MTU, which is a separate limit.
    CHECK_STATUS(OS_EMSGSIZE, Send(&rig, V4(10, 0, 0, 9), 1481));
    rig.Fake.PathMtu = 1200;
    CHECK_STATUS(OS_EMSGSIZE, Send(&rig, V4(10, 0, 0, 9), 1181));
    CHECK_STATUS(OS_EMSGSIZE, Send(&rig, V4(10, 0, 0, 9), UINT32_MAX));

    // An interface without an adapter, such as the loopback interface. The
    // address is not in 127.0.0.0/8, which selection refuses earlier.
    CHECK_OK(NetInterfaceTableAdd(rig.World.Interfaces, &config, &loopback));
    CHECK_OK(NetInterfaceTableSetAdminState(rig.World.Interfaces, &loopback, true));
    AddAddress(rig.World.Addresses, &loopback, V4(172, 31, 0, 1), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE,
               NET_TIME_NONE);
    route = Route(V4(172, 31, 0, 0), 24, &loopback, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    CHECK_STATUS(OS_ENOTSUPPORTED, Send(&rig, V4(172, 31, 0, 1), 10));
    CHECK(rig.Fake.BeginCalls == 0);

    for (i = 0; i < 4; i++) {
        rig.Fake.BeginStatus = beginStatuses[i];
        CHECK_STATUS(beginStatuses[i], Send(&rig, V4(10, 0, 0, 9), 100));
        CHECK(rig.Fake.BeginCalls == i + 1);
    }
    CHECK(rig.Fake.BuildCalls == 0 && rig.Fake.Writes == 0 && rig.Fake.Aborts == 0 && rig.Fake.Commits == 0);
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.PacketsRefused == 11 && stats.PacketsSent == 0);

    // The largest packet that fits the path MTU.
    rig.Fake.BeginStatus = OS_EOK;
    CHECK_OK(Send(&rig, V4(10, 0, 0, 9), 1180));
    CHECK(rig.Fake.BuiltChoice.EffectiveMtu == 1200 && rig.Fake.BuiltChoice.PathMtuGeneration == 7);
    FreeRig(&rig);
}

// A loopback address never leaves the host, although the default route matches
// it. The target is refused as one without a route, before a frame begins. The
// same goes for a source that the caller chose, even when an interface has it as
// an address.
static void
TestLoopbackStaysOnHost(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    NetOutputPacket_t packet;
    NetOutputTarget_t target;
    NetOutputChoice_t choice;
    NetRoute_t        route;
    NetAddress_t      loopbacks[] = { V4(127, 0, 0, 1), V4(127, 0, 0, 0), V4(127, 255, 255, 254), V6(0, 0, 1, 0) };
    NetAddress_t      others[] = { V4(126, 255, 255, 255), V4(128, 0, 0, 1), V6(0x20, 0x01, 2, 0) };
    uint32_t          i;

    NewRig(&rig);
    OneInterface(&rig, &eth);
    // OneInterface adds the IPv4 default route. This is the one of IPv6.
    AddAddress(rig.World.Addresses, &eth, V6(0x20, 0x01, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V6(0, 0, 0, 0), 0, &eth, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));

    for (i = 0; i < sizeof(loopbacks) / sizeof(loopbacks[0]); i++) {
        target = (NetOutputTarget_t) { .Destination = loopbacks[i] };
        CHECK_STATUS(OS_ENETUNREACH, NetOutputQueryChoice(rig.Output, &target, 1000, &choice));
        CHECK_STATUS(OS_ENETUNREACH, Send(&rig, loopbacks[i], 10));
    }
    AddAddress(rig.World.Addresses, &eth, V4(127, 0, 0, 1), 8, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    CHECK_STATUS(OS_ENETUNREACH, Send(&rig, V4(127, 0, 0, 1), 10));
    packet = Packet(&rig, V4(8, 8, 8, 8), 10);
    packet.Target.HasSource = true;
    packet.Target.Source = V4(127, 0, 0, 1);
    CHECK_STATUS(OS_ENETUNREACH, NetOutputSend(rig.Output, &packet, 1000));
    CHECK(rig.Fake.BeginCalls == 0);

    // Every other destination takes the default route, also the addresses just
    // below and above the loopback network.
    for (i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        target = (NetOutputTarget_t) { .Destination = others[i] };
        CHECK_OK(NetOutputQueryChoice(rig.Output, &target, 1000, &choice));
        CHECK_OK(Send(&rig, others[i], 10));
    }
    CHECK(rig.Fake.Commits == 3);
    FreeRig(&rig);
}

static void
TestZonesThroughSend(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth[2];
    NetInterface_t    entries[2];
    NetOutputPacket_t packet;
    NetRoute_t        routes[2];
    uint32_t          i;

    NewRig(&rig);
    for (i = 0; i < 2; i++) {
        eth[i] = AddInterface(rig.World.Interfaces, i + 1);
        BringUp(rig.World.Interfaces, &eth[i], 10 + i, 1500);
        CHECK_OK(NetInterfaceTableGet(rig.World.Interfaces, &eth[i], &entries[i]));
        AddAddress(rig.World.Addresses, &eth[i], V6(0xFE, 0x80, 1, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE,
                   NET_TIME_NONE);
        routes[i] = Route(V6(0xFE, 0x80, 0, entries[i].ZoneId), 10, &eth[i], 1);
        CHECK_OK(NetRouteTableAdd(rig.World.Routes, &routes[i]));
    }

    // The zone picks the interface and the source of that interface, even though
    // both interfaces have the same link-local address.
    CHECK_OK(Send(&rig, V6(0xFE, 0x80, 9, entries[1].ZoneId), 100));
    CHECK(rig.Fake.Binding.Interface.Slot == eth[1].Slot);
    CHECK(rig.Fake.BuiltChoice.Source.ZoneId == entries[1].ZoneId);
    CHECK_OK(Send(&rig, V6(0xFE, 0x80, 9, entries[0].ZoneId), 100));
    CHECK(rig.Fake.Binding.Interface.Slot == eth[0].Slot);

    // Naming the interface instead of the zone gives the same, and the builder
    // gets the destination with its zone. The packet of the caller is unchanged.
    packet = Packet(&rig, V6(0xFE, 0x80, 9, 0), 100);
    packet.Target.HasInterface = true;
    packet.Target.Interface = eth[1];
    CHECK_OK(NetOutputSend(rig.Output, &packet, 1000));
    CHECK(rig.Fake.Binding.Interface.Slot == eth[1].Slot);
    CHECK(rig.Fake.BuiltDestination.ZoneId == entries[1].ZoneId && packet.Target.Destination.ZoneId == 0);

    // Without either, there is no way to know which link is meant.
    CHECK_STATUS(OS_EINVALPARAMS, Send(&rig, V6(0xFE, 0x80, 9, 0), 100));

    // The packet does not move to the other link when its own has no route.
    CHECK_OK(NetRouteTableRemove(rig.World.Routes, &routes[1]));
    CHECK_STATUS(OS_ENETUNREACH, Send(&rig, V6(0xFE, 0x80, 9, entries[1].ZoneId), 100));
    CHECK(rig.Fake.Commits == 3);
    FreeRig(&rig);
}

// Every send chooses again from the tables as they are, so the packet after a
// change takes the other interface with its source, and the binding of a new
// driver.
static void
TestEverySendChooses(void)
{
    Rig_t                rig;
    NetInterfaceRef_t    eth0;
    NetInterfaceRef_t    eth1;
    NetInterfaceAttach_t attach = { .InstanceId = 20, .Mtu = 1500 };
    NetBindingRef_t      first;
    NetBindingRef_t      second;
    NetRoute_t           route;

    NewRig(&rig);
    OneInterface(&rig, &eth0);
    eth1 = AddInterface(rig.World.Interfaces, 2);
    BringUp(rig.World.Interfaces, &eth1, 11, 1500);
    AddAddress(rig.World.Addresses, &eth1, V4(192, 168, 0, 2), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V4(0, 0, 0, 0), 0, &eth1, 2);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));

    CHECK_OK(Send(&rig, V4(8, 8, 8, 8), 100));
    first = rig.Fake.Binding;
    CHECK(first.Interface.Slot == eth0.Slot && IsSame(rig.Fake.BuiltChoice.Source, V4(10, 0, 0, 2)));

    CHECK_OK(NetInterfaceTableDetach(rig.World.Interfaces, &eth0));
    CHECK_OK(Send(&rig, V4(8, 8, 8, 8), 100));
    CHECK(rig.Fake.Binding.Interface.Slot == eth1.Slot);
    CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(192, 168, 0, 2)));

    CHECK_OK(NetInterfaceTableAttach(rig.World.Interfaces, &eth0, &attach, &second));
    CHECK_OK(NetInterfaceTableSetAdapterState(rig.World.Interfaces, &second, NET_INTERFACE_ADAPTER_RUNNING));
    CHECK_OK(NetInterfaceTableSetCarrier(rig.World.Interfaces, &second, true));
    CHECK_OK(Send(&rig, V4(8, 8, 8, 8), 100));
    CHECK(rig.Fake.Binding.Interface.Slot == eth0.Slot && rig.Fake.Binding.Generation == second.Generation);
    CHECK(second.Generation != first.Generation);
    FreeRig(&rig);
}

// A limited broadcast that requires 0.0.0.0 leaves from it, also when the
// interface has an address. One that falls back to it takes the address.
static void
TestSendFromUnspecifiedSource(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    NetOutputPacket_t packet;
    NetRoute_t        route;

    NewRig(&rig);
    OneInterface(&rig, &eth);
    route = Route(V4(255, 255, 255, 255), 32, &eth, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    packet = Packet(&rig, V4(255, 255, 255, 255), 100);
    packet.Target.HasInterface = true;
    packet.Target.Interface = eth;
    packet.Target.Broadcast = NET_OUTPUT_BROADCAST_ALLOWED;
    packet.Target.UnspecifiedSource = NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED;
    CHECK_OK(NetOutputSend(rig.Output, &packet, 1000));
    CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(0, 0, 0, 0)));
    // A broadcast has its link address without a neighbor cache.
    CHECK(rig.Fake.BuiltChoice.HasNeighbor && rig.Fake.BuiltChoice.Neighbor.LinkAddress[0] == 0xFF);
    packet.Target.UnspecifiedSource = NET_OUTPUT_UNSPECIFIED_SOURCE_FALLBACK;
    CHECK_OK(NetOutputSend(rig.Output, &packet, 1000));
    CHECK(IsSame(rig.Fake.BuiltChoice.Source, V4(10, 0, 0, 2)));
    FreeRig(&rig);
}

// Each function is set once for each family. A bad call changes nothing.
static void
TestFamilyFunctions(void)
{
    Rig_t             rig;
    NetOutput_t*      bare = NULL;
    NetInterfaceRef_t eth;
    NetOutputPacket_t packet;
    NetOutputConfig_t config;

    NewRig(&rig);
    OneInterface(&rig, &eth);
    CHECK_STATUS(OS_EEXISTS, NetOutputSetBuilder(rig.Output, NET_FAMILY_IPV4, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EEXISTS, NetOutputSetBuilder(rig.Output, NET_FAMILY_IPV6, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EEXISTS, NetOutputSetPathMtu(rig.Output, NET_FAMILY_IPV4, FakePathMtu, &rig.Fake));
    CHECK_STATUS(OS_EEXISTS, NetOutputSetPathMtu(rig.Output, NET_FAMILY_IPV6, FakePathMtu, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetBuilder(rig.Output, (enum NetAddressFamily)9, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetPathMtu(rig.Output, NET_FAMILY_NONE, FakePathMtu, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetBuilder(rig.Output, NET_FAMILY_IPV4, NULL, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetPathMtu(rig.Output, NET_FAMILY_IPV4, NULL, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetBuilder(NULL, NET_FAMILY_IPV4, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetPathMtu(NULL, NET_FAMILY_IPV4, FakePathMtu, &rig.Fake));

    // An engine needs every frame function.
    config = Config(&rig);
    config.BeginFrame = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses,
                                                  rig.Packets, &config, &bare));
    config = Config(&rig);
    config.CommitPacket = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses,
                                                  rig.Packets, &config, &bare));
    config = Config(&rig);
    config.AbortFrame = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses,
                                                  rig.Packets, &config, &bare));
    CHECK(bare == NULL);

    // An engine that only has an IPv6 builder cannot send IPv4. A refused setter
    // leaves the function free to be set.
    config = Config(&rig);
    CHECK_OK(NetOutputCreate(rig.World.Interfaces, rig.World.Routes, rig.World.Addresses, rig.Packets, &config,
                             &bare));
    CHECK_OK(NetOutputSetBuilder(bare, NET_FAMILY_IPV6, FakeBuild, &rig.Fake));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetBuilder(bare, NET_FAMILY_IPV4, NULL, &rig.Fake));
    packet = Packet(&rig, V4(10, 0, 0, 77), 10);
    CHECK_STATUS(OS_ENOTSUPPORTED, NetOutputSend(bare, &packet, 1000));
    CHECK(rig.Fake.BeginCalls == 0);
    CHECK_OK(NetOutputSetBuilder(bare, NET_FAMILY_IPV4, FakeBuild, &rig.Fake));
    CHECK_OK(NetOutputSend(bare, &packet, 1000));
    NetOutputDestroy(bare);
    NetOutputDestroy(NULL);
    FreeRig(&rig);
}

// The query and the send use the same path MTU, which depends on the interface
// and the source that were chosen.
static void
TestPathMtuQuery(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth0;
    NetInterfaceRef_t eth1;
    NetRoute_t        route;
    NetOutputPacket_t packet;
    NetOutputChoice_t choice;

    NewRig(&rig);
    OneInterface(&rig, &eth0);
    eth1 = AddInterface(rig.World.Interfaces, 2);
    BringUp(rig.World.Interfaces, &eth1, 11, 1500);
    AddAddress(rig.World.Addresses, &eth1, V4(192, 168, 0, 2), 24, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V4(0, 0, 0, 0), 0, &eth1, 2);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    rig.Fake.PathMtuByInterface[eth0.Slot] = 1000;
    rig.Fake.PathMtuByInterface[eth1.Slot] = 1200;
    packet = Packet(&rig, V4(8, 8, 8, 8), 1000);

    CHECK_OK(NetOutputQueryChoice(rig.Output, &packet.Target, 1000, &choice));
    CHECK(choice.Path.Interface.Slot == eth0.Slot && choice.EffectiveMtu == 1000);
    CHECK(IsSame(rig.Fake.PathMtuChoice.Source, V4(10, 0, 0, 2)));
    CHECK(rig.Fake.BuildCalls == 0 && rig.Fake.BeginCalls == 0);
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSend(rig.Output, &packet, 1000));

    packet.Target.HasSource = true;
    packet.Target.Source = V4(192, 168, 0, 2);
    CHECK_OK(NetOutputQueryChoice(rig.Output, &packet.Target, 1000, &choice));
    CHECK(choice.Path.Interface.Slot == eth1.Slot && choice.EffectiveMtu == 1200 && choice.PathMtuGeneration == 7);
    CHECK(IsSame(rig.Fake.PathMtuChoice.Source, packet.Target.Source));
    CHECK_OK(NetOutputSend(rig.Output, &packet, 1000));
    CHECK(rig.Fake.BuiltChoice.Path.Interface.Slot == eth1.Slot);
    CHECK(rig.Fake.BuiltChoice.EffectiveMtu == choice.EffectiveMtu);
    FreeRig(&rig);
}

// The MTU applies to what the builder wrote without the link header that it
// reported.
static void
TestBuiltFrameMtu(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;

    NewRig(&rig);
    OneInterface(&rig, &eth);
    rig.Fake.PathMtu = 125;
    rig.Fake.BuildHeaderLength = 50;
    CHECK_STATUS(OS_EMSGSIZE, Send(&rig, V4(10, 0, 0, 77), 100));
    // The frame was begun for the builder. It is given up once the header is
    // known to be too long, and before the segment is written.
    CHECK(rig.Fake.Commits == 0 && rig.Fake.Aborts == 1 && rig.Fake.Writes == 0);
    rig.Fake.BuildHeaderLength = 39;
    CHECK_OK(Send(&rig, V4(10, 0, 0, 77), 100));

    // The same 143 bytes are too long with a link header of 14 bytes (129 bytes
    // of IP) and fit with one of 18 bytes (125 bytes of IP).
    rig.Fake.BuildHeaderLength = 43;
    CHECK_STATUS(OS_EMSGSIZE, Send(&rig, V4(10, 0, 0, 77), 100));
    rig.Fake.BuildLinkHeaderSize = 18;
    CHECK_OK(Send(&rig, V4(10, 0, 0, 77), 100));
    CHECK(rig.Fake.Commits == 2 && rig.Fake.Aborts == 2);
    FreeRig(&rig);
}

static void
TestIpAttributes(void)
{
    Rig_t             rig;
    NetInterfaceRef_t eth;
    NetOutputPacket_t packet;
    NetRoute_t        route;

    NewRig(&rig);
    OneInterface(&rig, &eth);
    packet = Packet(&rig, V4(10, 0, 0, 77), 100);
    packet.Ip.FlowLabel = 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSend(rig.Output, &packet, 1000));
    packet.Ip.FlowLabel = 0;
    packet.Ip.Fragmentation = (enum NetOutputFragmentation)(NET_OUTPUT_FRAGMENT_ALLOW + 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSend(rig.Output, &packet, 1000));

    AddAddress(rig.World.Addresses, &eth, V6(0x20, 0x01, 2, 0), 64, NET_ADDRESS_PREFERRED, NET_TIME_NONE, NET_TIME_NONE);
    route = Route(V6(0, 0, 0, 0), 0, &eth, 1);
    CHECK_OK(NetRouteTableAdd(rig.World.Routes, &route));
    packet.Target.Destination = V6(0x20, 0x01, 9, 0);
    packet.Ip.Fragmentation = NET_OUTPUT_FRAGMENT_ALLOW;
    packet.Ip.FlowLabel = 0x100000;
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSend(rig.Output, &packet, 1000));
    packet.Ip.FlowLabel = 0xABCDE;
    packet.Ip.HopLimit = 0;
    packet.Ip.TrafficClass = 0xB9;
    CHECK_OK(NetOutputSend(rig.Output, &packet, 1000));
    CHECK(rig.Fake.BuiltIp.FlowLabel == 0xABCDE && rig.Fake.BuiltIp.HopLimit == 0);
    CHECK(rig.Fake.BuiltIp.TrafficClass == 0xB9 && rig.Fake.BuiltIp.Fragmentation == NET_OUTPUT_FRAGMENT_ALLOW);

    // The IPv6 header of 40 bytes counts against the MTU.
    rig.Fake.BuildHeaderLength = 54;
    packet.SegmentLength = 1460;
    CHECK_OK(NetOutputSend(rig.Output, &packet, 1000));
    packet.SegmentLength = 1461;
    rig.Fake.BeginCalls = 0;
    CHECK_STATUS(OS_EMSGSIZE, NetOutputSend(rig.Output, &packet, 1000));
    CHECK(rig.Fake.BeginCalls == 0);
    FreeRig(&rig);
}

// A segment of another length than the packet named is not sent, as the IP
// header holds that length.
static void
TestSegmentLength(void)
{
    static const int32_t differences[3] = { -1, 1, -28 };
    Rig_t                rig;
    NetInterfaceRef_t    eth;
    NetOutputStats_t     stats;
    uint32_t             i;

    NewRig(&rig);
    OneInterface(&rig, &eth);
    for (i = 0; i < 3; i++) {
        rig.Fake.WriteDifference = differences[i];
        CHECK_STATUS(OS_EINVALPARAMS, Send(&rig, V4(10, 0, 0, 77), 28));
        CHECK(rig.Fake.Aborts == i + 1 && !rig.Fake.FrameOpen && rig.Fake.Commits == 0);
    }
    NetOutputGetStats(rig.Output, &stats);
    CHECK(stats.FramesAborted == 3 && stats.PacketsRefused == 3);
    rig.Fake.WriteDifference = 0;
    CHECK_OK(Send(&rig, V4(10, 0, 0, 77), 28));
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
    TestSendToBridge();
    TestRefusals();
    TestLoopbackStaysOnHost();
    TestZonesThroughSend();
    TestEverySendChooses();
    TestSendFromUnspecifiedSource();
    TestFamilyFunctions();
    TestPathMtuQuery();
    TestBuiltFrameMtu();
    TestIpAttributes();
    TestSegmentLength();
    printf("output_test: ok\n");
    return 0;
}
