/**
 * Host tests for the port table of a transport protocol (transport/ports.h).
 */

#include "net_test.h"
#include "protocols/transport/ports.h"
#include "base/util/slot.h"

// A random source that returns a chosen value and counts its calls, so the
// start of an ephemeral port search is known.
typedef struct TestRandom {
    uint32_t Value;
    uint32_t Calls;
} TestRandom_t;

static uint32_t
FixedRandom(
    void* context)
{
    TestRandom_t* random = context;

    random->Calls++;
    return random->Value;
}

// The socket key of a lookup that found nothing.
#define NO_ENTRY UINT64_MAX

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
Any4(void)
{
    return V4(0, 0, 0, 0);
}

// An IPv6 address with only its first two and its last byte set, which is
// enough for fe80::/10, 2001:db8::/32 and the unspecified address.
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

static NetAddress_t
Any6(void)
{
    return V6(0, 0, 0, 0);
}

static NetAddress_t
LinkLocal(
    uint8_t  last,
    uint32_t zone)
{
    return V6(0xFE, 0x80, last, zone);
}

static NetAddress_t
Global6(
    uint8_t last)
{
    return V6(0x20, 0x01, last, 0);
}

// A tuple without a remote side.
static NetPortTuple_t
Local(
    NetAddress_t local,
    uint16_t     port)
{
    NetPortTuple_t tuple = { .LocalAddress = local, .LocalPort = port };
    return tuple;
}

// A tuple with both sides.
static NetPortTuple_t
Pair(
    NetAddress_t local,
    uint16_t     localPort,
    NetAddress_t remote,
    uint16_t     remotePort)
{
    NetPortTuple_t tuple = {
        .LocalAddress = local,
        .LocalPort = localPort,
        .RemoteAddress = remote,
        .RemotePort = remotePort
    };
    return tuple;
}

static NetPortConfig_t
Config(
    uint32_t      capacity,
    uint16_t      first,
    uint16_t      last,
    TestRandom_t* random)
{
    NetPortConfig_t config = {
        .Name = "test",
        .Capacity = capacity,
        .EphemeralFirst = first,
        .EphemeralLast = last,
        .Random = FixedRandom,
        .RandomContext = random
    };
    return config;
}

static NetPortTable_t*
Create(
    uint32_t      capacity,
    uint16_t      first,
    uint16_t      last,
    TestRandom_t* random)
{
    NetPortConfig_t config = Config(capacity, first, last, random);
    NetPortTable_t* table = NULL;

    CHECK_OK(NetPortTableCreate(&config, &table));
    CHECK(table != NULL);
    return table;
}

static oserr_t
TryAdd(
    NetPortTable_t*  table,
    enum NetPortKind kind,
    NetPortTuple_t   tuple)
{
    NetPortEntry_t entry;

    return NetPortTableAdd(table, kind, &tuple, 99, &entry);
}

static NetPortEntry_t
Add(
    NetPortTable_t*  table,
    enum NetPortKind kind,
    NetPortTuple_t   tuple,
    uint64_t         socketKey)
{
    NetPortEntry_t entry;

    CHECK_OK(NetPortTableAdd(table, kind, &tuple, socketKey, &entry));
    CHECK(entry.Kind == kind);
    return entry;
}

// A BOUND entry: an unconnected UDP socket or a TCP listener.
static NetPortEntry_t
Bind(
    NetPortTable_t* table,
    NetAddress_t    local,
    uint16_t        port,
    uint64_t        socketKey)
{
    return Add(table, NET_PORT_BOUND, Local(local, port), socketKey);
}

static oserr_t
TryBind(
    NetPortTable_t* table,
    NetAddress_t    local,
    uint16_t        port)
{
    return TryAdd(table, NET_PORT_BOUND, Local(local, port));
}

// A CONNECTED entry from an active open.
static NetPortEntry_t
Open(
    NetPortTable_t* table,
    NetPortTuple_t  tuple,
    uint64_t        socketKey)
{
    return Add(table, NET_PORT_CONNECTED, tuple, socketKey);
}

// An ACCEPTED entry that a listener made.
static NetPortEntry_t
Accept(
    NetPortTable_t* table,
    NetPortTuple_t  tuple,
    uint64_t        socketKey)
{
    return Add(table, NET_PORT_ACCEPTED, tuple, socketKey);
}

// Returns the socket key of the entry a segment from remote to local finds,
// or NO_ENTRY.
static uint64_t
Lookup(
    NetPortTable_t* table,
    NetAddress_t    local,
    uint16_t        localPort,
    NetAddress_t    remote,
    uint16_t        remotePort)
{
    NetPortTuple_t received = Pair(local, localPort, remote, remotePort);
    NetPortEntry_t entry;
    oserr_t        oserr;

    oserr = NetPortTableLookup(table, &received, &entry);
    if (oserr == OS_ENOENT) {
        return NO_ENTRY;
    }
    CHECK_OK(oserr);
    return entry.SocketKey;
}

static oserr_t
TryLookup(
    NetPortTable_t* table,
    NetPortTuple_t  received)
{
    NetPortEntry_t entry;

    return NetPortTableLookup(table, &received, &entry);
}

static NetPortStats_t
Stats(
    NetPortTable_t* table)
{
    NetPortStats_t stats;

    CHECK_OK(NetPortTableGetStats(table, &stats));
    return stats;
}

// Compares field by field, since the padding of a copy is not defined.
static bool
TuplesEqual(
    NetPortTuple_t a,
    NetPortTuple_t b)
{
    return NetAddressEquals(&a.LocalAddress, &b.LocalAddress) && a.LocalPort == b.LocalPort &&
           NetAddressEquals(&a.RemoteAddress, &b.RemoteAddress) && a.RemotePort == b.RemotePort;
}

static bool
EntriesEqual(
    NetPortEntry_t a,
    NetPortEntry_t b)
{
    return a.Self.Slot == b.Self.Slot && a.Self.Generation == b.Self.Generation &&
           a.Kind == b.Kind && TuplesEqual(a.Tuple, b.Tuple) && a.SocketKey == b.SocketKey;
}

// Returns the entry as the table has it now.
static NetPortEntry_t
Current(
    NetPortTable_t*       table,
    const NetPortEntry_t* entry)
{
    NetPortEntry_t current;

    CHECK_OK(NetPortTableGet(table, &entry->Self, &current));
    return current;
}

static oserr_t
Connect(
    NetPortTable_t*       table,
    const NetPortEntry_t* entry,
    NetAddress_t          local,
    NetAddress_t          remote,
    uint16_t              remotePort)
{
    return NetPortTableConnect(table, &entry->Self, &local, &remote, remotePort);
}

static void
TestCreate(void)
{
    TestRandom_t    random = { 0 };
    NetPortConfig_t config;
    NetPortTable_t* table = NULL;

    CHECK(NET_PORT_EPHEMERAL_FIRST == 49152 && NET_PORT_EPHEMERAL_LAST == 65535);

    config = Config(4, 5000, 5003, &random);
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableCreate(NULL, &table));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableCreate(&config, NULL));

    config.Name = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableCreate(&config, &table));
    config = Config(4, 5000, 5003, &random);
    config.Random = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableCreate(&config, &table));
    config = Config(0, 5000, 5003, &random);
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableCreate(&config, &table));
    config = Config(NET_SLOT_NONE, 5000, 5003, &random);
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableCreate(&config, &table));
    config = Config(4, 0, 5003, &random);
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableCreate(&config, &table));
    config = Config(4, 5004, 5003, &random);
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableCreate(&config, &table));
    CHECK(table == NULL);

    // A range of one port is allowed, and so is a capacity that is not a
    // power of two.
    config = Config(3, 5003, 5003, &random);
    CHECK_OK(NetPortTableCreate(&config, &table));
    CHECK(Bind(table, Any4(), 0, 1).Tuple.LocalPort == 5003);
    CHECK(Stats(table).Entries == 1);
    NetPortTableDestroy(table);

    // Destroying nothing is allowed.
    NetPortTableDestroy(NULL);
}

static void
TestAddAndGet(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(4, 5000, 5003, &random);
    NetPortTuple_t  tuple = Local(V4(10, 0, 0, 1), 80);
    NetPortTuple_t  expected = tuple;
    NetPortEntry_t  entry;
    NetPortEntry_t  copy;
    NetPortRef_t    invalid;

    // A BOUND entry keeps no remote bytes, whatever the caller left there.
    tuple.RemoteAddress.Bytes[0] = 7;
    tuple.RemoteAddress.ZoneId = 3;
    entry = Add(table, NET_PORT_BOUND, tuple, 0x1122334455667788ULL);
    CHECK(entry.Self.Generation != 0);
    CHECK(entry.SocketKey == 0x1122334455667788ULL);
    CHECK(TuplesEqual(entry.Tuple, expected));
    CHECK(random.Calls == 0);

    CHECK_OK(NetPortTableGet(table, &entry.Self, &copy));
    CHECK(EntriesEqual(copy, entry));
    CHECK(NetPortRefIsValid(&entry.Self));
    invalid = NET_PORT_REF_INVALID;
    CHECK(!NetPortRefIsValid(&invalid) && invalid.Slot == 0);
    CHECK_STATUS(OS_ENOENT, NetPortTableGet(table, &invalid, &copy));

    // The other kinds keep their remote side, and Get returns the kind.
    tuple = Pair(V4(10, 0, 0, 1), 81, V4(1, 2, 3, 4), 1000);
    entry = Open(table, tuple, 2);
    CHECK(TuplesEqual(entry.Tuple, tuple));
    CHECK(Current(table, &entry).Kind == NET_PORT_CONNECTED);
    CHECK(TuplesEqual(Current(table, &entry).Tuple, tuple));

    // A scoped address with its zone can be stored on both sides.
    tuple = Pair(LinkLocal(1, 2), 82, LinkLocal(2, 2), 1000);
    entry = Accept(table, tuple, 3);
    CHECK(TuplesEqual(entry.Tuple, tuple));
    CHECK(Current(table, &entry).Kind == NET_PORT_ACCEPTED);

    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableGet(NULL, &entry.Self, &copy));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableGet(table, NULL, &copy));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableGet(table, &entry.Self, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableGetStats(NULL, &(NetPortStats_t) { 0 }));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableGetStats(table, NULL));
    CHECK(Stats(table).Entries == 3);

    NetPortTableDestroy(table);
}

static void
TestAddValidation(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(4, 5000, 5003, &random);
    NetPortTuple_t  tuple = Local(V4(10, 0, 0, 1), 80);
    NetPortTuple_t  pair = Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 53);
    NetPortEntry_t  entry;
    NetPortStats_t  stats;

    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableAdd(NULL, NET_PORT_BOUND, &tuple, 1, &entry));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableAdd(table, NET_PORT_BOUND, NULL, 1, &entry));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableAdd(table, NET_PORT_BOUND, &tuple, 1, NULL));

    // The kind must be known and match the tuple. BOUND has no remote side,
    // and the other kinds have one.
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_NONE, tuple));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_NONE, pair));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, (enum NetPortKind)99, pair));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_BOUND, pair));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED, tuple));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_ACCEPTED, tuple));
    tuple.RemotePort = 53;
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_BOUND, tuple));
    pair.RemotePort = 0;
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_BOUND, pair));
    pair.RemotePort = 53;

    // An accepted connection uses the port of its listener.
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_ACCEPTED,
                                         Pair(V4(10, 0, 0, 1), 0, V4(1, 2, 3, 4), 53)));

    // The local address must be a valid address of a known family.
    tuple = Local(V4(10, 0, 0, 1), 80);
    tuple.LocalAddress.Family = NET_FAMILY_NONE;
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_BOUND, tuple));
    tuple = Local(V4(10, 0, 0, 1), 80);
    tuple.LocalAddress.Bytes[4] = 1;
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_BOUND, tuple));
    tuple = Local(V4(10, 0, 0, 1), 80);
    tuple.LocalAddress.ZoneId = 1;
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_BOUND, tuple));
    // A link-local address needs its zone.
    CHECK_STATUS(OS_EINVALPARAMS, TryBind(table, LinkLocal(1, 0), 80));

    // An entry with a remote side has a specific local address and a complete
    // remote side of the same family. Both kinds follow the same rules.
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED, Pair(Any4(), 80, V4(1, 2, 3, 4), 53)));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_ACCEPTED, Pair(Any4(), 80, V4(1, 2, 3, 4), 53)));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED, Pair(Any6(), 80, Global6(2), 53)));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED, Pair(V4(10, 0, 0, 1), 80, Any4(), 53)));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_ACCEPTED, Pair(V4(10, 0, 0, 1), 80, Any4(), 53)));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED, Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 0)));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED, Pair(V4(10, 0, 0, 1), 80, Global6(2), 53)));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED, Pair(Global6(1), 80, V4(1, 2, 3, 4), 53)));
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED,
                                         Pair(LinkLocal(1, 2), 80, LinkLocal(2, 0), 53)));
    pair.RemoteAddress.Bytes[4] = 1;
    CHECK_STATUS(OS_EINVALPARAMS, TryAdd(table, NET_PORT_CONNECTED, pair));

    // Nothing was added or counted.
    stats = Stats(table);
    CHECK(stats.Entries == 0 && stats.Conflicts == 0 && stats.Full == 0 && stats.Exhausted == 0);
    CHECK(random.Calls == 0);
    NetPortTableDestroy(table);
}

// Two BOUND entries on the same port conflict when their addresses are equal
// or one of them is the wildcard of the same family.
static void
TestBoundConflicts(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(16, 5000, 5003, &random);
    NetPortEntry_t  first;
    NetPortEntry_t  wildcard;

    first = Bind(table, V4(10, 0, 0, 1), 80, 1);
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, V4(10, 0, 0, 1), 80));
    CHECK(Stats(table).Conflicts == 1);
    // Another address or another port is free.
    Bind(table, V4(10, 0, 0, 2), 80, 2);
    Bind(table, V4(10, 0, 0, 1), 81, 3);
    // A wildcard after a specific address conflicts.
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, Any4(), 80));
    CHECK(Stats(table).Conflicts == 2);

    // A wildcard before a specific address conflicts too, and so does a
    // second wildcard.
    wildcard = Bind(table, Any4(), 90, 4);
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, V4(10, 0, 0, 1), 90));
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, Any4(), 90));
    CHECK(Stats(table).Conflicts == 4);

    // The wildcard of IPv6 does not cover IPv4, in both orders.
    Bind(table, Any6(), 90, 5);
    Bind(table, Any6(), 80, 6);
    Bind(table, Global6(1), 91, 7);
    Bind(table, Any4(), 91, 8);
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, Global6(1), 90));
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, Any6(), 91));

    // A removed entry frees its port at once.
    CHECK_OK(NetPortTableRemove(table, &first.Self));
    CHECK_OK(NetPortTableRemove(table, &wildcard.Self));
    Bind(table, V4(10, 0, 0, 1), 80, 9);
    Bind(table, V4(10, 0, 0, 1), 90, 10);
    CHECK(Stats(table).Conflicts == 6);
    NetPortTableDestroy(table);
}

// The same link-local address on two interfaces is two addresses, and the
// IPv6 wildcard covers both.
static void
TestZoneConflicts(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(8, 5000, 5003, &random);

    Bind(table, LinkLocal(1, 1), 80, 1);
    Bind(table, LinkLocal(1, 2), 80, 2);
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, LinkLocal(1, 1), 80));
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, Any6(), 80));

    Bind(table, Any6(), 81, 3);
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, LinkLocal(1, 3), 81));
    NetPortTableDestroy(table);
}

// Ports that land in the same bucket stay apart. A table of 8 entries has 8
// buckets, so ports 1000, 1008 and 1016 share one.
static void
TestSharedBucket(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(8, 5000, 5003, &random);
    NetPortEntry_t  first;
    NetPortEntry_t  second;

    first = Bind(table, Any4(), 1000, 1);
    second = Bind(table, Any4(), 1008, 2);
    Bind(table, Any4(), 1016, 3);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1000, V4(1, 2, 3, 4), 9) == 1);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1008, V4(1, 2, 3, 4), 9) == 2);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1016, V4(1, 2, 3, 4), 9) == 3);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1024, V4(1, 2, 3, 4), 9) == NO_ENTRY);

    // Taking an entry out of the middle and the head of a bucket leaves the
    // others in place.
    CHECK_OK(NetPortTableRemove(table, &second.Self));
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1008, V4(1, 2, 3, 4), 9) == NO_ENTRY);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1016, V4(1, 2, 3, 4), 9) == 3);
    CHECK_OK(NetPortTableRemove(table, &first.Self));
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1000, V4(1, 2, 3, 4), 9) == NO_ENTRY);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1016, V4(1, 2, 3, 4), 9) == 3);
    Bind(table, Any4(), 1008, 4);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 1008, V4(1, 2, 3, 4), 9) == 4);
    NetPortTableDestroy(table);
}

// ACCEPTED entries share the local address and port of their listener. Only
// the whole 4-tuple sets them apart from other entries with a remote side.
static void
TestAcceptedConflicts(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(32, 5000, 5003, &random);

    // Connections next to a wildcard listener.
    Bind(table, Any4(), 80, 1);
    Accept(table, Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1000), 2);
    CHECK_STATUS(OS_EADDRINUSE, TryAdd(table, NET_PORT_ACCEPTED, Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1000)));
    CHECK(Stats(table).Conflicts == 1);
    // Each part of the 4-tuple makes a connection different on its own.
    Accept(table, Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1001), 3);
    Accept(table, Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 5), 1000), 4);
    Accept(table, Pair(V4(10, 0, 0, 2), 80, V4(1, 2, 3, 4), 1000), 5);
    Accept(table, Pair(V4(10, 0, 0, 1), 81, V4(1, 2, 3, 4), 1000), 6);

    // Connections next to a specific listener, and a listener that binds after
    // a connection it shares the port with.
    Bind(table, V4(10, 0, 0, 1), 443, 7);
    Accept(table, Pair(V4(10, 0, 0, 1), 443, V4(1, 2, 3, 4), 1000), 8);
    Accept(table, Pair(V4(10, 0, 0, 2), 444, V4(1, 2, 3, 4), 1000), 9);
    Bind(table, Any4(), 444, 10);

    // Connections over link-local addresses are told apart by their zones.
    Accept(table, Pair(LinkLocal(1, 1), 22, LinkLocal(2, 1), 1000), 11);
    Accept(table, Pair(LinkLocal(1, 2), 22, LinkLocal(2, 2), 1000), 12);
    CHECK_STATUS(OS_EADDRINUSE, TryAdd(table, NET_PORT_ACCEPTED, Pair(LinkLocal(1, 2), 22, LinkLocal(2, 2), 1000)));
    CHECK(Stats(table).Conflicts == 2);
    NetPortTableDestroy(table);
}

// A CONNECTED entry holds its local address and port like a bind does, and
// shares its 4-tuple with no other connection.
static void
TestConnectedConflicts(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(32, 5000, 5003, &random);

    // An active open on a port that a bind holds, in both orders.
    Bind(table, Any4(), 7000, 1);
    CHECK_STATUS(OS_EADDRINUSE, TryAdd(table, NET_PORT_CONNECTED, Pair(V4(10, 0, 0, 1), 7000, V4(1, 2, 3, 4), 53)));
    Bind(table, V4(10, 0, 0, 1), 7001, 2);
    CHECK_STATUS(OS_EADDRINUSE, TryAdd(table, NET_PORT_CONNECTED, Pair(V4(10, 0, 0, 1), 7001, V4(1, 2, 3, 4), 53)));
    Open(table, Pair(V4(10, 0, 0, 2), 7001, V4(1, 2, 3, 4), 53), 3);
    Open(table, Pair(V4(10, 0, 0, 1), 7002, V4(1, 2, 3, 4), 53), 4);
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, Any4(), 7002));
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, V4(10, 0, 0, 1), 7002));
    Bind(table, V4(10, 0, 0, 2), 7002, 5);
    CHECK(Stats(table).Conflicts == 4);

    // Two connections from one address and port conflict, even to different
    // peers.
    CHECK_STATUS(OS_EADDRINUSE, TryAdd(table, NET_PORT_CONNECTED, Pair(V4(10, 0, 0, 1), 7002, V4(1, 2, 3, 5), 53)));

    // A CONNECTED and an ACCEPTED entry only conflict on the same 4-tuple, in
    // both orders.
    Bind(table, Any4(), 8000, 6);
    Accept(table, Pair(V4(10, 0, 0, 1), 8000, V4(1, 2, 3, 4), 53), 7);
    CHECK_STATUS(OS_EADDRINUSE, TryAdd(table, NET_PORT_ACCEPTED, Pair(V4(10, 0, 0, 1), 7002, V4(1, 2, 3, 4), 53)));
    Accept(table, Pair(V4(10, 0, 0, 1), 7002, V4(1, 2, 3, 4), 54), 8);
    Accept(table, Pair(V4(10, 0, 0, 3), 7003, V4(1, 2, 3, 4), 53), 9);
    CHECK_STATUS(OS_EADDRINUSE, TryAdd(table, NET_PORT_CONNECTED, Pair(V4(10, 0, 0, 3), 7003, V4(1, 2, 3, 4), 53)));
    Open(table, Pair(V4(10, 0, 0, 3), 7003, V4(1, 2, 3, 4), 54), 10);
    CHECK(Stats(table).Conflicts == 7);

    // The IPv6 wildcard does not hold an IPv4 port.
    Bind(table, Any6(), 9000, 11);
    Open(table, Pair(V4(10, 0, 0, 1), 9000, V4(1, 2, 3, 4), 53), 12);
    NetPortTableDestroy(table);
}

static void
TestConnect(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(8, 5000, 5003, &random);
    NetPortEntry_t  wildcard;
    NetPortEntry_t  specific;
    NetPortEntry_t  current;
    NetPortTuple_t  expected;

    // A wildcard entry takes the source address that the transport picked,
    // and becomes CONNECTED.
    wildcard = Bind(table, Any4(), 5353, 1);
    CHECK_OK(Connect(table, &wildcard, V4(10, 0, 0, 1), V4(1, 2, 3, 4), 53));
    current = Current(table, &wildcard);
    expected = Pair(V4(10, 0, 0, 1), 5353, V4(1, 2, 3, 4), 53);
    CHECK(current.Kind == NET_PORT_CONNECTED && TuplesEqual(current.Tuple, expected));
    CHECK(current.SocketKey == 1);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 5353, V4(1, 2, 3, 4), 53) == 1);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 5353, V4(1, 2, 3, 9), 53) == NO_ENTRY);

    // The connected entry still holds its port on the address it narrowed to,
    // while other addresses of the family are free again.
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, Any4(), 5353));
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, V4(10, 0, 0, 1), 5353));
    Bind(table, V4(10, 0, 0, 2), 5353, 2);

    // Connecting again to the same peer is no conflict with itself, and a new
    // peer is fine. The local address stays.
    CHECK_OK(Connect(table, &wildcard, V4(10, 0, 0, 1), V4(1, 2, 3, 4), 53));
    CHECK_OK(Connect(table, &wildcard, V4(10, 0, 0, 1), V4(1, 2, 3, 5), 54));
    current = Current(table, &wildcard);
    expected = Pair(V4(10, 0, 0, 1), 5353, V4(1, 2, 3, 5), 54);
    CHECK(current.Kind == NET_PORT_CONNECTED && TuplesEqual(current.Tuple, expected));
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &wildcard, V4(10, 0, 0, 2), V4(1, 2, 3, 5), 54));

    // A specific entry keeps its address, and must be given that address.
    specific = Bind(table, V4(10, 0, 0, 5), 6000, 3);
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &specific, V4(10, 0, 0, 6), V4(1, 2, 3, 4), 53));
    CHECK(Current(table, &specific).Kind == NET_PORT_BOUND);
    CHECK_OK(Connect(table, &specific, V4(10, 0, 0, 5), V4(1, 2, 3, 4), 53));
    current = Current(table, &specific);
    expected = Pair(V4(10, 0, 0, 5), 6000, V4(1, 2, 3, 4), 53);
    CHECK(current.Kind == NET_PORT_CONNECTED && TuplesEqual(current.Tuple, expected));
    NetPortTableDestroy(table);
}

// Connect refuses a 4-tuple that another entry has, and leaves the entry as
// it was.
static void
TestConnectConflict(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(8, 5000, 5003, &random);
    NetPortEntry_t  listener;
    NetPortEntry_t  before;

    listener = Bind(table, Any4(), 7000, 1);
    Accept(table, Pair(V4(10, 0, 0, 1), 7000, V4(1, 2, 3, 4), 53), 2);
    before = listener;

    CHECK_STATUS(OS_EADDRINUSE, Connect(table, &listener, V4(10, 0, 0, 1), V4(1, 2, 3, 4), 53));
    CHECK(EntriesEqual(Current(table, &listener), before));
    CHECK(Stats(table).Conflicts == 1);

    CHECK_OK(Connect(table, &listener, V4(10, 0, 0, 1), V4(1, 2, 3, 4), 54));
    CHECK(Lookup(table, V4(10, 0, 0, 1), 7000, V4(1, 2, 3, 4), 53) == 2);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 7000, V4(1, 2, 3, 4), 54) == 1);
    NetPortTableDestroy(table);
}

static void
TestConnectValidation(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(8, 5000, 5003, &random);
    NetAddress_t    local = V4(10, 0, 0, 1);
    NetAddress_t    remote = V4(1, 2, 3, 4);
    NetAddress_t    malformed;
    NetPortEntry_t  entry4;
    NetPortEntry_t  entry6;
    NetPortEntry_t  accepted;
    NetPortEntry_t  removed;

    entry4 = Bind(table, Any4(), 80, 1);
    entry6 = Bind(table, Any6(), 80, 2);

    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableConnect(NULL, &entry4.Self, &local, &remote, 53));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableConnect(table, NULL, &local, &remote, 53));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableConnect(table, &entry4.Self, NULL, &remote, 53));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableConnect(table, &entry4.Self, &local, NULL, 53));

    // A stale reference names no entry.
    removed = Bind(table, Any4(), 81, 3);
    CHECK_OK(NetPortTableRemove(table, &removed.Self));
    CHECK_STATUS(OS_ENOENT, Connect(table, &removed, local, remote, 53));

    // An accepted connection cannot be connected, also to a new peer that
    // nothing else uses.
    accepted = Accept(table, Pair(V4(10, 0, 0, 1), 82, V4(1, 2, 3, 4), 53), 4);
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &accepted, local, V4(1, 2, 3, 9), 99));
    CHECK(EntriesEqual(Current(table, &accepted), accepted));

    // The local address must be complete, specified and of the family of the
    // entry.
    malformed = local;
    malformed.Bytes[4] = 1;
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry4, malformed, remote, 53));
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry4, Any4(), remote, 53));
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry4, Global6(1), Global6(2), 53));
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry6, LinkLocal(1, 0), Global6(2), 53));

    // The remote side must be complete, specified, of the same family and
    // have a port.
    malformed = remote;
    malformed.Bytes[4] = 1;
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry4, local, malformed, 53));
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry4, local, Any4(), 53));
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry4, local, Global6(2), 53));
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry4, local, remote, 0));
    CHECK_STATUS(OS_EINVALPARAMS, Connect(table, &entry6, LinkLocal(1, 1), LinkLocal(2, 0), 53));

    CHECK(EntriesEqual(Current(table, &entry4), entry4));
    CHECK(EntriesEqual(Current(table, &entry6), entry6));
    CHECK(Stats(table).Conflicts == 0);

    // Scoped addresses with their zones are accepted.
    CHECK_OK(Connect(table, &entry6, LinkLocal(1, 1), LinkLocal(2, 1), 53));
    NetPortTableDestroy(table);
}

// The most specific entry wins: the 4-tuple, then the destination address,
// then the wildcard.
static void
TestLookupOrder(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(16, 5000, 5003, &random);

    // A listener before its connection, and a connection before its listener,
    // so the order in the bucket does not decide.
    Bind(table, V4(10, 0, 0, 1), 80, 1);
    Accept(table, Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1000), 2);
    Accept(table, Pair(V4(10, 0, 0, 1), 443, V4(1, 2, 3, 4), 1000), 3);
    Bind(table, Any4(), 443, 4);

    CHECK(Lookup(table, V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1000) == 2);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1001) == 1);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 80, V4(1, 2, 3, 5), 1000) == 1);
    CHECK(Lookup(table, V4(10, 0, 0, 2), 80, V4(1, 2, 3, 4), 1000) == NO_ENTRY);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 443, V4(1, 2, 3, 4), 1000) == 3);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 443, V4(1, 2, 3, 4), 1001) == 4);
    CHECK(Lookup(table, V4(10, 0, 0, 7), 443, V4(1, 2, 3, 4), 1000) == 4);

    // A source port of zero or an unspecified source matches no connection,
    // only the listener.
    CHECK(Lookup(table, V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 0) == 1);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 443, Any4(), 1000) == 4);
    // The wildcard also takes the broadcast address.
    CHECK(Lookup(table, V4(255, 255, 255, 255), 443, V4(1, 2, 3, 4), 1000) == 4);
    // Nothing has port zero.
    CHECK(Lookup(table, V4(10, 0, 0, 1), 0, V4(1, 2, 3, 4), 1000) == NO_ENTRY);
    NetPortTableDestroy(table);
}

// A connection of either kind is only found by its own 4-tuple, and never
// stands in for a listener.
static void
TestLookupConnectionOnly(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(8, 5000, 5003, &random);

    Accept(table, Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1000), 1);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1000) == 1);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1001) == NO_ENTRY);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 80, V4(1, 2, 3, 5), 1000) == NO_ENTRY);
    CHECK(Lookup(table, V4(10, 0, 0, 2), 80, V4(1, 2, 3, 4), 1000) == NO_ENTRY);

    Open(table, Pair(V4(10, 0, 0, 1), 81, V4(1, 2, 3, 4), 1000), 2);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 81, V4(1, 2, 3, 4), 1000) == 2);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 81, V4(1, 2, 3, 4), 1001) == NO_ENTRY);
    NetPortTableDestroy(table);
}

static void
TestLookupFamiliesAndZones(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(16, 5000, 5003, &random);

    // The IPv6 wildcard does not take IPv4 segments, and the other way round.
    Bind(table, Any6(), 53, 1);
    Bind(table, Any4(), 54, 2);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 53, V4(1, 2, 3, 4), 9) == NO_ENTRY);
    CHECK(Lookup(table, Global6(1), 53, Global6(2), 9) == 1);
    CHECK(Lookup(table, Global6(1), 54, Global6(2), 9) == NO_ENTRY);

    // A link-local connection is found on its own zone only. The same
    // addresses on another zone reach the wildcard listener.
    Bind(table, Any6(), 22, 3);
    Accept(table, Pair(LinkLocal(1, 1), 22, LinkLocal(2, 1), 1000), 4);
    CHECK(Lookup(table, LinkLocal(1, 1), 22, LinkLocal(2, 1), 1000) == 4);
    CHECK(Lookup(table, LinkLocal(1, 2), 22, LinkLocal(2, 2), 1000) == 3);
    CHECK(Lookup(table, LinkLocal(1, 1), 22, LinkLocal(2, 2), 1000) == 3);

    // A specific link-local entry is found on its own zone only.
    Bind(table, LinkLocal(1, 1), 443, 5);
    CHECK(Lookup(table, LinkLocal(1, 1), 443, LinkLocal(2, 1), 1000) == 5);
    CHECK(Lookup(table, LinkLocal(1, 2), 443, LinkLocal(2, 2), 1000) == NO_ENTRY);
    NetPortTableDestroy(table);
}

static void
TestLookupValidation(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(4, 5000, 5003, &random);
    NetPortTuple_t  received = Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1000);
    NetPortEntry_t  entry;

    Bind(table, Any4(), 80, 1);
    Bind(table, Any6(), 80, 2);
    CHECK_OK(NetPortTableLookup(table, &received, &entry));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableLookup(NULL, &received, &entry));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableLookup(table, NULL, &entry));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableLookup(table, &received, NULL));

    // The destination is a complete, specified address.
    received.LocalAddress.Bytes[4] = 1;
    CHECK_STATUS(OS_EINVALPARAMS, TryLookup(table, received));
    CHECK_STATUS(OS_EINVALPARAMS, TryLookup(table, Pair(Any4(), 80, V4(1, 2, 3, 4), 1000)));
    CHECK_STATUS(OS_EINVALPARAMS, TryLookup(table, Pair(LinkLocal(1, 0), 80, LinkLocal(2, 1), 1000)));

    // The source is complete and of the same family.
    received = Pair(V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 1000);
    received.RemoteAddress.Bytes[4] = 1;
    CHECK_STATUS(OS_EINVALPARAMS, TryLookup(table, received));
    CHECK_STATUS(OS_EINVALPARAMS, TryLookup(table, Local(V4(10, 0, 0, 1), 80)));
    CHECK_STATUS(OS_EINVALPARAMS, TryLookup(table, Pair(V4(10, 0, 0, 1), 80, Global6(2), 1000)));
    CHECK_STATUS(OS_EINVALPARAMS, TryLookup(table, Pair(LinkLocal(1, 1), 80, LinkLocal(2, 0), 1000)));
    NetPortTableDestroy(table);
}

static void
TestEphemeralPorts(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(16, 5000, 5003, &random);
    NetPortEntry_t  entry;
    NetPortStats_t  stats;

    // The search starts at the random port of the range.
    random.Value = 2;
    entry = Bind(table, Any4(), 0, 1);
    CHECK(entry.Tuple.LocalPort == 5002 && random.Calls == 1);
    CHECK(Lookup(table, V4(10, 0, 0, 1), 5002, V4(1, 2, 3, 4), 9) == 1);

    // A taken port is skipped, and the search wraps around at the end of the
    // range. 7 is 3 in a range of four ports.
    Bind(table, Any4(), 5003, 2);
    random.Value = 7;
    entry = Bind(table, Any4(), 0, 3);
    CHECK(entry.Tuple.LocalPort == 5000 && random.Calls == 2);

    // An explicit port does not use the random source.
    Bind(table, V4(10, 0, 0, 1), 6000, 4);
    CHECK(random.Calls == 2);

    // The last free port is found from any start.
    random.Value = 0;
    entry = Bind(table, Any4(), 0, 5);
    CHECK(entry.Tuple.LocalPort == 5001);

    // The range is full for IPv4. The failure is counted apart from the
    // conflicts of explicit ports.
    random.Value = 1;
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, Any4(), 0));
    CHECK_STATUS(OS_EADDRINUSE, TryBind(table, V4(10, 0, 0, 1), 0));
    stats = Stats(table);
    CHECK(stats.Exhausted == 2 && stats.Conflicts == 0 && stats.Entries == 5);

    // IPv6 follows the same conflict rules, so its ports are still free.
    entry = Bind(table, Any6(), 0, 6);
    CHECK(entry.Tuple.LocalPort == 5001);
    NetPortTableDestroy(table);
}

// An ephemeral port follows the conflict rules of the kind that asks for it.
static void
TestEphemeralConflictRules(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(16, 6000, 6002, &random);
    NetPortEntry_t  entry;

    // A specific address skips the port of a wildcard.
    Bind(table, Any4(), 6000, 1);
    entry = Bind(table, V4(10, 0, 0, 1), 0, 2);
    CHECK(entry.Tuple.LocalPort == 6001);

    // An active open skips the ports that a bind or another connection holds
    // on its address, whatever the peer is.
    entry = Open(table, Pair(V4(10, 0, 0, 1), 0, V4(1, 2, 3, 4), 53), 3);
    CHECK(entry.Tuple.LocalPort == 6002);
    CHECK_STATUS(OS_EADDRINUSE, TryAdd(table, NET_PORT_CONNECTED, Pair(V4(10, 0, 0, 1), 0, V4(1, 2, 3, 5), 53)));
    CHECK(Stats(table).Exhausted == 1);

    // Another address still finds the ports that 10.0.0.1 holds.
    entry = Open(table, Pair(V4(10, 0, 0, 2), 0, V4(1, 2, 3, 4), 53), 4);
    CHECK(entry.Tuple.LocalPort == 6001);
    NetPortTableDestroy(table);
}

// The default range reaches the last port number without wrapping the port.
static void
TestEphemeralDefaultRange(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(4, NET_PORT_EPHEMERAL_FIRST, NET_PORT_EPHEMERAL_LAST, &random);

    // The range has 16384 ports, and UINT32_MAX is 16383 in it.
    random.Value = UINT32_MAX;
    CHECK(Bind(table, Any4(), 0, 1).Tuple.LocalPort == 65535);
    random.Value = 16384;
    CHECK(Bind(table, Any4(), 0, 2).Tuple.LocalPort == 49152);
    // 65535 is taken, so the search wraps to the start of the range.
    random.Value = 16383;
    CHECK(Bind(table, Any4(), 0, 3).Tuple.LocalPort == 49153);
    NetPortTableDestroy(table);
}

static void
TestCapacity(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(2, 5000, 5003, &random);
    NetPortEntry_t  first;
    NetPortStats_t  stats;

    first = Bind(table, Any4(), 80, 1);
    Bind(table, Any4(), 81, 2);

    // A full table refuses before anything else is checked, so a conflict and
    // an ephemeral port both get OS_EBUSY, and the random source is not asked.
    CHECK_STATUS(OS_EBUSY, TryBind(table, Any4(), 82));
    CHECK_STATUS(OS_EBUSY, TryBind(table, Any4(), 80));
    CHECK_STATUS(OS_EBUSY, TryBind(table, Any4(), 0));
    stats = Stats(table);
    CHECK(stats.Full == 3 && stats.Conflicts == 0 && stats.Exhausted == 0 && stats.Entries == 2);
    CHECK(random.Calls == 0);

    CHECK_OK(NetPortTableRemove(table, &first.Self));
    CHECK(Stats(table).Entries == 1);
    Bind(table, Any4(), 82, 3);
    CHECK(Stats(table).Entries == 2);
    NetPortTableDestroy(table);
}

// A removed entry makes its references stale, also when its slot is used
// again.
static void
TestStaleReferences(void)
{
    TestRandom_t    random = { 0 };
    NetPortTable_t* table = Create(2, 5000, 5003, &random);
    NetPortEntry_t  old;
    NetPortEntry_t  reused;
    NetPortEntry_t  entry;
    NetPortRef_t    ref;

    old = Bind(table, Any4(), 80, 1);
    CHECK_OK(NetPortTableRemove(table, &old.Self));
    CHECK_STATUS(OS_ENOENT, NetPortTableRemove(table, &old.Self));
    CHECK_STATUS(OS_ENOENT, NetPortTableGet(table, &old.Self, &entry));
    CHECK(Lookup(table, V4(10, 0, 0, 1), 80, V4(1, 2, 3, 4), 9) == NO_ENTRY);

    reused = Bind(table, Any4(), 90, 2);
    CHECK(reused.Self.Slot == old.Self.Slot && reused.Self.Generation != old.Self.Generation);
    CHECK_STATUS(OS_ENOENT, NetPortTableGet(table, &old.Self, &entry));
    CHECK_STATUS(OS_ENOENT, NetPortTableRemove(table, &old.Self));
    CHECK_STATUS(OS_ENOENT, Connect(table, &old, V4(10, 0, 0, 1), V4(1, 2, 3, 4), 53));
    CHECK_OK(NetPortTableGet(table, &reused.Self, &entry));
    CHECK(entry.SocketKey == 2 && entry.Tuple.LocalPort == 90);

    // A zeroed reference and a slot outside the table name nothing.
    ref = (NetPortRef_t) { 0, 0 };
    CHECK_STATUS(OS_ENOENT, NetPortTableGet(table, &ref, &entry));
    ref = (NetPortRef_t) { 2, NET_SLOT_FIRST_GENERATION };
    CHECK_STATUS(OS_ENOENT, NetPortTableRemove(table, &ref));

    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableRemove(NULL, &reused.Self));
    CHECK_STATUS(OS_EINVALPARAMS, NetPortTableRemove(table, NULL));
    CHECK(Stats(table).Entries == 1);
    NetPortTableDestroy(table);
}

int
main(void)
{
    TestCreate();
    TestAddAndGet();
    TestAddValidation();
    TestBoundConflicts();
    TestZoneConflicts();
    TestSharedBucket();
    TestAcceptedConflicts();
    TestConnectedConflicts();
    TestConnect();
    TestConnectConflict();
    TestConnectValidation();
    TestLookupOrder();
    TestLookupConnectionOnly();
    TestLookupFamiliesAndZones();
    TestLookupValidation();
    TestEphemeralPorts();
    TestEphemeralConflictRules();
    TestEphemeralDefaultRange();
    TestCapacity();
    TestStaleReferences();
    printf("transport_ports_test: ok\n");
    return 0;
}
