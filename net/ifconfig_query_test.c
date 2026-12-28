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
 * Host tests of NetIfconfigNextInterface (ifconfig/ifconfig.h), which lists the
 * interfaces for the network configuration service, and of the DNS servers in
 * the log line of a new lease. They run ifconfig on the whole stack.
 *
 * The adapter model and the DHCP server are a small version of those in
 * dhcp_test.c, without the checks of the frames that the client sends.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "runtime/protocols.h"
#include "ifconfig/ifconfig.h"
#include <unistd.h>

#define SECOND  1000000000ULL
#define DEVICES 2
#define PORT    0

#define MAX_FRAME  1700
#define RX_BUFFERS 4
#define TX_RECORDS 16
#define MAX_LOG    65536

#define IP_START    14
#define UDP_START   34
#define BOOTP_START 42

#define OFFER 2
#define ACK   5

// The transaction ID of every exchange, which the client takes from Random.
#define XID 1000

typedef struct Fixture {
    NetProtocolModules_t Modules;
    NetCore_t*           Core;
    NetIfconfig_t*       Ifconfig;
    uint64_t             Now;
    uint64_t             Instances[DEVICES + 1];
    uint64_t             LastInstance;
    uint8_t              Rx[RX_BUFFERS][MAX_FRAME];
    bool                 InFlight[RX_BUFFERS];
    uint8_t              TxBuffer[MAX_FRAME];
    // The frames that were sent and whose result Drain has not reported yet.
    struct { uuid_t Device; uint32_t Port; uint64_t Instance; uint64_t Cookie; } Sent[TX_RECORDS];
    uint32_t             SentCount;
} Fixture_t;

/**
 * Setups that fail. The runner links the call of ifconfig.c to this function.
 */

struct NetIfconfigDhcp;
oserr_t __real_NetIfconfigDhcpStartInterface(struct NetIfconfigDhcp* dhcp, const NetInterface_t* entry);
oserr_t __wrap_NetIfconfigDhcpStartInterface(struct NetIfconfigDhcp* dhcp, const NetInterface_t* entry);

static bool g_failSetup;

oserr_t
__wrap_NetIfconfigDhcpStartInterface(struct NetIfconfigDhcp* dhcp, const NetInterface_t* entry)
{
    return g_failSetup ? OS_EUNKNOWN : __real_NetIfconfigDhcpStartInterface(dhcp, entry);
}

/**
 * Adapter model. Every sent frame is finished by the next Drain and forgotten.
 */

static uint64_t
Clock(void* context)
{
    return ((Fixture_t*)context)->Now;
}

static uint32_t
TestRandom(void* context)
{
    return XID;
}

static oserr_t
RxRelease(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterRxPacket_t* packet)
{
    ((Fixture_t*)context)->InFlight[packet->Private.Storage.Copy.Slot] = false;
    return OS_EOK;
}

static oserr_t
TxAcquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    packet->Data = ((Fixture_t*)context)->TxBuffer;
    packet->Capacity = MAX_FRAME;
    return OS_EOK;
}

static oserr_t
TxSubmit(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet,
         uint32_t length, uint64_t cookie)
{
    Fixture_t* fixture = context;

    CHECK(fixture->SentCount < TX_RECORDS);
    fixture->Sent[fixture->SentCount].Device = device;
    fixture->Sent[fixture->SentCount].Port = port;
    fixture->Sent[fixture->SentCount].Instance = instance;
    fixture->Sent[fixture->SentCount].Cookie = cookie;
    fixture->SentCount++;
    memset(packet, 0, sizeof(*packet));
    return OS_EOK;
}

static oserr_t
UnexpectedCancel(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    CHECK(false);
    return OS_EUNKNOWN;
}

static void
LinkFrameCompleted(void* context, uint64_t cookie, oserr_t status)
{
}

static void
Drain(Fixture_t* fixture)
{
    uint32_t passes;

    // The results can only come after the submits have returned, so between two passes.
    do {
        passes = 0;
        while (NetCoreRunPass(fixture->Core)) {
            CHECK(++passes < 200);
        }
        while (fixture->SentCount != 0) {
            fixture->SentCount--;
            NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), fixture->Sent[fixture->SentCount].Device,
                                 fixture->Sent[fixture->SentCount].Port, fixture->Sent[fixture->SentCount].Instance,
                                 fixture->Sent[fixture->SentCount].Cookie, OS_EOK);
            passes++;
        }
    } while (passes != 0);
}

static void
Advance(Fixture_t* fixture, uint64_t nanoseconds)
{
    fixture->Now += nanoseconds;
    Drain(fixture);
}

static Fixture_t*
Start(void)
{
    Fixture_t*      fixture = calloc(1, sizeof(Fixture_t));
    NetCoreConfig_t config = {
        .Bridge = {
            .RxRecords = RX_BUFFERS, .TxRecords = TX_RECORDS, .TxPerInterface = 6, .TxControlReserve = 4,
            .MaxPorts = DEVICES, .RetryNanoseconds = 1000,
            .Backend = { .Context = fixture, .RxRelease = RxRelease, .TxAcquire = TxAcquire,
                         .TxSubmit = TxSubmit, .TxCancel = UnexpectedCancel }
        },
        .MaxInterfaces = DEVICES, .MaxRoutes = 16, .MaxAddresses = 8, .MaxTimers = 32, .MaxCommands = 2,
        .SourceQuota = 8, .MaxItemsPerPass = 64, .MaxPassNanoseconds = SECOND,
        .Now = Clock, .ClockContext = fixture,
        .Random = TestRandom, .RandomContext = fixture,
        .LinkFrameResult = LinkFrameCompleted, .LinkFrameResultContext = fixture
    };

    CHECK(fixture != NULL);
    fixture->Now = 1000 * SECOND;
    NetPacketConfigDefault(&config.Packets);
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
    CHECK_OK(NetProtocolsAdd(fixture->Core, &fixture->Modules));
    CHECK_OK(NetIfconfigCreate(fixture->Modules.Control, fixture->Modules.Udp, &fixture->Ifconfig));
    return fixture;
}

static void
Stop(Fixture_t* fixture)
{
    Drain(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    NetIfconfigDestroy(fixture->Ifconfig);
    free(fixture);
}

static void
SetLink(Fixture_t* fixture, uuid_t device, bool up)
{
    struct ctt_netadapter_link link = {
        .status = up ? CTT_NETADAPTER_LINK_STATUS_UP : CTT_NETADAPTER_LINK_STATUS_DOWN
    };

    NetTestOnLink(NetCoreGetBridge(fixture->Core), device, PORT, fixture->Instances[device], &link);
    Drain(fixture);
}

static void
Attach(Fixture_t* fixture, uuid_t device)
{
    NetAdapterStatus_t status = {
        .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, (uint8_t)device }
    };

    fixture->Instances[device] = ++fixture->LastInstance;
    NetTestOnState(NetCoreGetBridge(fixture->Core), device, PORT, fixture->Instances[device], &status);
    Drain(fixture);
}

// Closes the adapter. The interface stays without one.
static void
Detach(Fixture_t* fixture, uuid_t device)
{
    NetTestOnState(NetCoreGetBridge(fixture->Core), device, PORT, fixture->Instances[device],
                   &(NetAdapterStatus_t) { .State = NET_ADAPTER_CLOSED, .Mtu = 1500 });
    Drain(fixture);
}

// Removes the device, and its interface with it.
static void
Remove(Fixture_t* fixture, uuid_t device)
{
    Detach(fixture, device);
    NetTestOnRemoved(NetCoreGetBridge(fixture->Core), device, PORT, fixture->Instances[device]);
    Drain(fixture);
}

/**
 * DHCP server.
 */

static void
WriteBe16(uint8_t* bytes, uint32_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)value;
}

static void
WriteIpChecksum(uint8_t* ip)
{
    uint32_t sum = 0;
    uint32_t i;

    for (i = 0; i < 20; i += 2) {
        sum += (uint32_t)(ip[i] << 8) | ip[i + 1];
    }
    sum = (sum & 0xFFFF) + (sum >> 16);
    sum = (sum & 0xFFFF) + (sum >> 16);
    WriteBe16(&ip[10], ~sum);
}

// Sends an OFFER or an ACK of 10.0.2.15/24 with router 10.0.2.1, a lease of 100
// seconds and the DNS servers 10.0.2.3, 10.0.2.4 and so on. It is a broadcast
// without a UDP checksum.
static void
SendReply(Fixture_t* fixture, uuid_t device, uint8_t type, uint8_t dnsServers)
{
    static const uint8_t options[] = {
        53, 1, 0, 54, 4, 10, 0, 2, 2, 1, 4, 255, 255, 255, 0, 3, 4, 10, 0, 2, 1, 51, 4, 0, 0, 0, 100
    };
    NetAdapterRxPacket_t packet = { .Private.Backing = NET_ADAPTER_PACKET_COPY };
    uint32_t             position = BOOTP_START + 240;
    uint32_t             id = 0;
    uint8_t*             frame;
    uint8_t              i;

    while (id < RX_BUFFERS && fixture->InFlight[id]) {
        id++;
    }
    CHECK(id < RX_BUFFERS);
    frame = fixture->Rx[id];
    memset(frame, 0, MAX_FRAME);
    memset(&frame[0], 0xFF, 6);
    memcpy(&frame[6], (uint8_t[6]) { 2, 0, 0, 0, 0, 0x20 }, 6);
    WriteBe16(&frame[12], 0x0800);

    memcpy(&frame[BOOTP_START], (uint8_t[4]) { 2, 1, 6, 0 }, 4);
    WriteBe16(&frame[BOOTP_START + 6], XID);
    memcpy(&frame[BOOTP_START + 16], (uint8_t[4]) { 10, 0, 2, 15 }, 4);
    memcpy(&frame[BOOTP_START + 28], (uint8_t[6]) { 2, 0, 0, 0, 0, (uint8_t)device }, 6);
    memcpy(&frame[BOOTP_START + 236], (uint8_t[4]) { 99, 130, 83, 99 }, 4);
    memcpy(&frame[position], options, sizeof(options));
    frame[position + 2] = type;
    position += sizeof(options);
    if (dnsServers != 0) {
        frame[position++] = 6;
        frame[position++] = (uint8_t)(4 * dnsServers);
        for (i = 0; i < dnsServers; i++) {
            memcpy(&frame[position], (uint8_t[4]) { 10, 0, 2, (uint8_t)(3 + i) }, 4);
            position += 4;
        }
    }
    frame[position++] = 255;

    WriteBe16(&frame[UDP_START], 67);
    WriteBe16(&frame[UDP_START + 2], 68);
    WriteBe16(&frame[UDP_START + 4], position - UDP_START);
    frame[IP_START] = 0x45;
    WriteBe16(&frame[IP_START + 2], position - IP_START);
    frame[IP_START + 8] = 64;
    frame[IP_START + 9] = 17;
    memcpy(&frame[IP_START + 12], (uint8_t[4]) { 10, 0, 2, 2 }, 4);
    memset(&frame[IP_START + 16], 0xFF, 4);
    WriteIpChecksum(&frame[IP_START]);

    packet.Data = frame;
    packet.Length = position;
    packet.Private.Storage.Copy.Slot = id;
    fixture->InFlight[id] = true;
    CHECK(NetTestOfferRx(NetCoreGetBridge(fixture->Core), device, PORT, fixture->Instances[device], &packet));
    Drain(fixture);
}

// Brings the link up and runs the client until it has its lease.
static void
RunToBound(Fixture_t* fixture, uuid_t device, uint8_t dnsServers)
{
    SetLink(fixture, device, true);
    Advance(fixture, 10 * SECOND);
    SendReply(fixture, device, OFFER, dnsServers);
    SendReply(fixture, device, ACK, dnsServers);
}

/**
 * Tests.
 */

typedef struct Found {
    NetInterface_t         Interface;
    NetIfconfigInterface_t Config;
} Found_t;

static Found_t
Next(Fixture_t* fixture, uint32_t afterZone)
{
    Found_t found;

    // Old values must not show through in what the call fills in.
    memset(&found, 0xA5, sizeof(found));
    CHECK_OK(NetIfconfigNextInterface(fixture->Ifconfig, afterZone, &found.Interface, &found.Config));
    CHECK(found.Interface.ZoneId > afterZone);
    return found;
}

static void
CheckEnd(Fixture_t* fixture, uint32_t afterZone)
{
    Found_t found;

    CHECK_STATUS(OS_ENOENT,
                 NetIfconfigNextInterface(fixture->Ifconfig, afterZone, &found.Interface, &found.Config));
}

static bool
IsAddress(const NetAddress_t* address, uint8_t last)
{
    return address->Family == NET_FAMILY_IPV4 && memcmp(address->Bytes, (uint8_t[4]) { 10, 0, 2, last }, 4) == 0;
}

static void
TestNoInterface(void)
{
    Fixture_t* fixture = Start();
    Found_t    found;

    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigNextInterface(NULL, 0, &found.Interface, &found.Config));
    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigNextInterface(fixture->Ifconfig, 0, NULL, &found.Config));
    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigNextInterface(fixture->Ifconfig, 0, &found.Interface, NULL));
    CheckEnd(fixture, 0);
    Stop(fixture);
}

// Follows one interface from its first link to the end of its lease.
static void
TestLeaseLifetime(void)
{
    Fixture_t* fixture = Start();
    Found_t    found;

    // No link and no lease.
    Attach(fixture, 1);
    found = Next(fixture, 0);
    CHECK(found.Interface.Config.Device == 1 && found.Interface.Config.Mtu == 1500);
    CHECK(found.Interface.Config.Mac[5] == 1 && found.Interface.AdminUp && !found.Interface.Binding.CarrierUp);
    CHECK(found.Config.Mode == NET_IFCONFIG_MODE_DHCP && found.Config.Dhcp.State == NET_DHCP_STATE_INIT);
    CHECK(found.Config.Dhcp.Lease.Address.Family == NET_FAMILY_NONE);
    CheckEnd(fixture, found.Interface.ZoneId);

    // A lease with three DNS servers.
    RunToBound(fixture, 1, 3);
    found = Next(fixture, 0);
    CHECK(found.Interface.Binding.CarrierUp && found.Config.Dhcp.State == NET_DHCP_STATE_BOUND);
    CHECK(IsAddress(&found.Config.Dhcp.Lease.Address, 15) && found.Config.Dhcp.Lease.PrefixLength == 24);
    CHECK(IsAddress(&found.Config.Dhcp.Lease.Router, 1) && found.Config.Dhcp.Lease.DnsServerCount == 3);
    CHECK(IsAddress(&found.Config.Dhcp.Lease.DnsServers[0], 3) && IsAddress(&found.Config.Dhcp.Lease.DnsServers[2], 5));
    CHECK(found.Config.Dhcp.Lease.ExpiresAt == fixture->Now + 100 * SECOND);

    // The lease outlives the link and the adapter, and ends at its time.
    SetLink(fixture, 1, false);
    found = Next(fixture, 0);
    CHECK(!found.Interface.Binding.CarrierUp && IsAddress(&found.Config.Dhcp.Lease.Address, 15));
    Detach(fixture, 1);
    found = Next(fixture, 0);
    CHECK(found.Interface.Binding.InstanceId == 0 && IsAddress(&found.Config.Dhcp.Lease.Address, 15));
    Advance(fixture, 101 * SECOND);
    found = Next(fixture, 0);
    CHECK(found.Config.Dhcp.Lease.Address.Family == NET_FAMILY_NONE && found.Config.Dhcp.Lease.DnsServerCount == 0);
    Stop(fixture);
}

// The walk follows the zones and not the slots. A device that is removed and
// comes back takes the free slot 0, but a zone that is higher than the others.
static void
TestWalkFollowsZones(void)
{
    Fixture_t* fixture = Start();
    Found_t    first;
    Found_t    second;

    Attach(fixture, 1);
    Attach(fixture, 2);
    first = Next(fixture, 0);
    second = Next(fixture, first.Interface.ZoneId);
    CHECK(first.Interface.Config.Device == 1 && second.Interface.Config.Device == 2);
    CheckEnd(fixture, second.Interface.ZoneId);

    Remove(fixture, 1);
    CHECK(Next(fixture, 0).Interface.Config.Device == 2);
    CheckEnd(fixture, second.Interface.ZoneId);

    Attach(fixture, 1);
    first = Next(fixture, 0);
    second = Next(fixture, first.Interface.ZoneId);
    CHECK(first.Interface.Config.Device == 2 && second.Interface.Config.Device == 1);
    CHECK(second.Interface.Self.Slot < first.Interface.Self.Slot);
    CheckEnd(fixture, second.Interface.ZoneId);
    Stop(fixture);
}

// An interface whose setup failed is listed without a configuration. It leaves
// the list when it is removed, and its slot can be used again.
static void
TestFailedSetupIsListed(void)
{
    Fixture_t* fixture = Start();
    Found_t    found;

    g_failSetup = true;
    Attach(fixture, 1);
    g_failSetup = false;
    Attach(fixture, 2);
    found = Next(fixture, 0);
    CHECK(found.Interface.Config.Device == 1 && found.Config.Mode == NET_IFCONFIG_MODE_NONE);
    CHECK(found.Config.Dhcp.State == NET_DHCP_STATE_NONE);
    found = Next(fixture, found.Interface.ZoneId);
    CHECK(found.Interface.Config.Device == 2 && found.Config.Mode == NET_IFCONFIG_MODE_DHCP);

    Remove(fixture, 1);
    CHECK(Next(fixture, 0).Interface.Config.Device == 2);
    Attach(fixture, 1);
    found = Next(fixture, found.Interface.ZoneId);
    CHECK(found.Interface.Config.Device == 1 && found.Config.Mode == NET_IFCONFIG_MODE_DHCP);
    Stop(fixture);
}

// Runs a client to its lease and checks the end of the log line about it. The
// log goes to a file meanwhile, since the log macros write to stderr.
static void
CheckLeaseLine(uint8_t dnsServers, const char* expected)
{
    Fixture_t* fixture = Start();
    char*      text = malloc(MAX_LOG);
    FILE*      file = tmpfile();
    int        saved = dup(STDERR_FILENO);
    size_t     length;

    CHECK(text != NULL && file != NULL && saved >= 0);
    CHECK(setenv("NET_TEST_VERBOSE", "1", 1) == 0 && dup2(fileno(file), STDERR_FILENO) >= 0);
    Attach(fixture, 1);
    RunToBound(fixture, 1, dnsServers);
    CHECK(dup2(saved, STDERR_FILENO) >= 0 && unsetenv("NET_TEST_VERBOSE") == 0);
    close(saved);
    rewind(file);
    length = fread(text, 1, MAX_LOG - 1, file);
    text[length] = 0;
    fclose(file);

    CHECK(strstr(text, expected) != NULL);
    free(text);
    Stop(fixture);
}

static void
TestLeaseLineNamesDnsServers(void)
{
    CheckLeaseLine(0, "got the address 10.0.2.15/24, router 10.0.2.1, lease 100 seconds\n");
    CheckLeaseLine(1, "got the address 10.0.2.15/24, router 10.0.2.1, lease 100 seconds, dns 10.0.2.3\n");
    CheckLeaseLine(3, "got the address 10.0.2.15/24, router 10.0.2.1, lease 100 seconds, "
                      "dns 10.0.2.3 10.0.2.4 10.0.2.5\n");
}

int
main(void)
{
    TestNoInterface();
    TestLeaseLifetime();
    TestWalkFollowsZones();
    TestFailedSetupIsListed();
    TestLeaseLineNamesDnsServers();
    printf("ifconfig_query_test: ok\n");
    return 0;
}
