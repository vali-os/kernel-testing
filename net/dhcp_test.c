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
 * End-to-end host tests for interface configuration and DHCP on top of the
 * packet stack (ifconfig/ifconfig.h). Pure DHCP state-machine, option parsing
 * and lease validation cases live in dhcp_client_test.c.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core_access.h"
#include "runtime/protocols.h"
#include "ifconfig/ifconfig.h"
#include <unistd.h>

#define SECOND      1000000000ULL
#define MILLISECOND 1000000ULL

#define DEVICES     2
#define PORT        0

#define MAX_FRAME   1700
#define RX_BUFFERS  16
#define SENT_FRAMES 64

#define ETHERNET_SIZE 14
#define IPV4_SIZE     20
#define UDP_SIZE      8
#define UDP_START     (ETHERNET_SIZE + IPV4_SIZE)
#define BOOTP_START   (UDP_START + UDP_SIZE)

#define BOOTP_OP      0
#define BOOTP_HTYPE   1
#define BOOTP_HLEN    2
#define BOOTP_HOPS    3
#define BOOTP_XID     4
#define BOOTP_FLAGS   10
#define BOOTP_CIADDR  12
#define BOOTP_YIADDR  16
#define BOOTP_CHADDR  28
#define BOOTP_COOKIE  236
#define BOOTP_OPTIONS 240
#define BOOTP_SIZE    300

#define DISCOVER 1
#define OFFER    2
#define REQUEST  3
#define ACK      5
#define NAK      6

#define UDP_HOP_LIMIT 64

static const uint8_t g_broadcastLink[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t g_serverLink[6] = { 2, 0, 0, 0, 0, 0x20 };
static const uint8_t g_routerLink[6] = { 2, 0, 0, 0, 0, 0x21 };
static const uint8_t g_broadcast[4] = { 255, 255, 255, 255 };
static const uint8_t g_unspecified[4] = { 0, 0, 0, 0 };
static const uint8_t g_server[4] = { 10, 0, 2, 2 };
static const uint8_t g_router[4] = { 10, 0, 2, 1 };
static const uint8_t g_offered[4] = { 10, 0, 2, 15 };
static const uint8_t g_mask[4] = { 255, 255, 255, 0 };
static const uint8_t g_cookie[4] = { 99, 130, 83, 99 };

typedef struct SentFrame {
    uuid_t                 Device;
    uint64_t               Instance;
    uint8_t                Bytes[MAX_FRAME];
    uint32_t               Length;
    uint64_t               Cookie;
    NetAdapterTxChecksum_t Checksum;
} SentFrame_t;

typedef struct Fixture {
    NetProtocolModules_t Modules;
    NetCore_t*           Core;
    NetIfconfig_t*       Ifconfig;
    uint64_t             Now;
    uint32_t             Random;
    NetInterfaceRef_t    Interfaces[DEVICES];
    uint64_t             Instances[DEVICES];

    uint8_t              Rx[RX_BUFFERS][MAX_FRAME];
    bool                 InFlight[RX_BUFFERS];
    uuid_t               RxDevice[RX_BUFFERS];

    uint8_t              TxBuffer[MAX_FRAME];
    SentFrame_t          Sent[SENT_FRAMES];
    uint32_t             SentCount;
    uint32_t             Finished;
} Fixture_t;

/**
 * Adapter model.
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

static oserr_t
RxRelease(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterRxPacket_t* packet)
{
    Fixture_t* fixture = context;
    uint32_t   id = packet->Private.Storage.Copy.Slot;

    CHECK(port == PORT && instance == fixture->Instances[device - 1]);
    CHECK(id < RX_BUFFERS && fixture->InFlight[id] && fixture->RxDevice[id] == device);
    fixture->InFlight[id] = false;
    return OS_EOK;
}

static oserr_t
TxAcquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fixture_t* fixture = context;

    CHECK(device >= 1 && device <= DEVICES && port == PORT && instance == fixture->Instances[device - 1]);
    memset(fixture->TxBuffer, 0xCC, sizeof(fixture->TxBuffer));
    packet->Data = fixture->TxBuffer;
    packet->Capacity = sizeof(fixture->TxBuffer);
    return OS_EOK;
}

static oserr_t
TxSubmit(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet,
         uint32_t length, uint64_t cookie)
{
    Fixture_t*   fixture = context;
    SentFrame_t* sent;

    CHECK(packet->Data == fixture->TxBuffer && length <= MAX_FRAME);
    CHECK(fixture->SentCount < SENT_FRAMES);
    sent = &fixture->Sent[fixture->SentCount++];
    sent->Device = device;
    sent->Instance = instance;
    memcpy(sent->Bytes, fixture->TxBuffer, length);
    sent->Length = length;
    sent->Cookie = cookie;
    sent->Checksum = packet->Checksum;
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
    CHECK(cookie == 0 && status == OS_EOK);
}

static void
Drain(Fixture_t* fixture)
{
    uint32_t passes;

    do {
        passes = 0;
        while (NetCoreRunPass(fixture->Core)) {
            CHECK(++passes < 200);
        }
        while (fixture->Finished < fixture->SentCount) {
            NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), fixture->Sent[fixture->Finished].Device, PORT,
                                 fixture->Sent[fixture->Finished].Instance, fixture->Sent[fixture->Finished].Cookie,
                                 OS_EOK);
            fixture->Finished++;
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

static void
ClearSent(Fixture_t* fixture)
{
    Drain(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;
}

static void
Offer(Fixture_t* fixture, uuid_t device, const uint8_t* frame, uint32_t length)
{
    NetAdapterRxPacket_t packet;
    uint32_t             id;

    for (id = 0; id < RX_BUFFERS && fixture->InFlight[id]; id++) {
    }
    CHECK(id < RX_BUFFERS && length <= MAX_FRAME);
    memcpy(fixture->Rx[id], frame, length);

    memset(&packet, 0, sizeof(packet));
    packet.Data = fixture->Rx[id];
    packet.Length = length;
    packet.Private.Backing = NET_ADAPTER_PACKET_COPY;
    packet.Private.Storage.Copy.Slot = id;
    fixture->InFlight[id] = true;
    fixture->RxDevice[id] = device;
    CHECK(NetTestOfferRx(NetCoreGetBridge(fixture->Core), device, PORT, fixture->Instances[device - 1], &packet));
    Drain(fixture);
}

static uint32_t
BuffersInFlight(const Fixture_t* fixture)
{
    uint32_t count = 0;
    uint32_t id;

    for (id = 0; id < RX_BUFFERS; id++) {
        count += fixture->InFlight[id] ? 1 : 0;
    }
    return count;
}

static const uint8_t*
LinkOf(uuid_t device)
{
    static uint8_t links[DEVICES][6] = { { 2, 0, 0, 0, 0, 1 }, { 2, 0, 0, 0, 0, 2 } };

    CHECK(device >= 1 && device <= DEVICES);
    return links[device - 1];
}

static Fixture_t*
Start(void)
{
    Fixture_t*      fixture = calloc(1, sizeof(Fixture_t));
    NetCoreConfig_t config = {
        .Bridge = {
            .RxRecords = RX_BUFFERS, .TxRecords = 16, .TxPerInterface = 6, .TxControlReserve = 4,
            .MaxPorts = DEVICES, .RetryNanoseconds = 1000,
            .Backend = { .Context = fixture, .RxRelease = RxRelease, .TxAcquire = TxAcquire,
                         .TxSubmit = TxSubmit, .TxCancel = UnexpectedCancel }
        },
        .Output = {
            .MaxRequests = 16, .MaxBytes = 64 * 1024, .MaxPerAccount = 4, .MaxReselections = 2,
            .WaitNanoseconds = 10 * SECOND, .RetryNanoseconds = 1000
        },
        .MaxInterfaces = DEVICES, .MaxRoutes = 16, .MaxAddresses = 8, .MaxTimers = 32, .MaxCommands = 2,
        .SourceQuota = 8, .MaxItemsPerPass = 64, .MaxPassNanoseconds = SECOND,
        .Now = Clock, .ClockContext = fixture,
        .Random = TestRandom, .RandomContext = fixture,
        .LinkFrameResult = LinkFrameCompleted, .LinkFrameResultContext = fixture
    };

    CHECK(fixture != NULL);
    fixture->Now = 1000 * SECOND;
    fixture->Random = 1000;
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
    CHECK(BuffersInFlight(fixture) == 0);
    CHECK(NetOutputIsIdle(NetCoreGetOutput(fixture->Core)));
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

    NetTestOnLink(NetCoreGetBridge(fixture->Core), device, PORT, fixture->Instances[device - 1], &link);
    Drain(fixture);
}

static void
AttachAdapterWithMtu(Fixture_t* fixture, uuid_t device, bool link, uint32_t mtu)
{
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = mtu };

    memcpy(status.Mac, LinkOf(device), 6);
    fixture->Instances[device - 1] = device;
    NetTestOnState(NetCoreGetBridge(fixture->Core), device, PORT, device, &status);
    Drain(fixture);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), device, PORT,
                                   &fixture->Interfaces[device - 1]));
    if (link) {
        SetLink(fixture, device, true);
    }
}

static void
AttachAdapter(Fixture_t* fixture, uuid_t device, bool link)
{
    AttachAdapterWithMtu(fixture, device, link, 1500);
}

static NetDhcpInterfaceInfo_t
Info(Fixture_t* fixture, uuid_t device)
{
    NetIfconfigInterface_t info;

    CHECK_OK(NetIfconfigGetInterface(fixture->Ifconfig, &fixture->Interfaces[device - 1], &info));
    CHECK(info.Mode == NET_IFCONFIG_MODE_DHCP);
    return info.Dhcp;
}

static NetDhcpStats_t
Stats(Fixture_t* fixture)
{
    NetDhcpStats_t stats;

    NetIfconfigGetDhcpStats(fixture->Ifconfig, &stats);
    return stats;
}

/**
 * Wire helpers.
 */

static uint32_t
AddWords(uint32_t sum, const uint8_t* bytes, uint32_t length)
{
    uint32_t i;

    for (i = 0; i + 1 < length; i += 2) {
        sum += (uint32_t)(bytes[i] << 8) | bytes[i + 1];
    }
    if ((length & 1) != 0) {
        sum += (uint32_t)(bytes[length - 1] << 8);
    }
    while ((sum >> 16) != 0) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return sum;
}

static uint16_t
ReadBe16(const uint8_t* bytes)
{
    return (uint16_t)((bytes[0] << 8) | bytes[1]);
}

static void
WriteBe16(uint8_t* bytes, uint16_t value)
{
    bytes[0] = (uint8_t)(value >> 8);
    bytes[1] = (uint8_t)value;
}

static void
WriteBe32(uint8_t* bytes, uint32_t value)
{
    WriteBe16(bytes, (uint16_t)(value >> 16));
    WriteBe16(&bytes[2], (uint16_t)value);
}

static uint16_t
UdpChecksum(const uint8_t* source, const uint8_t* destination, const uint8_t* segment, uint32_t length)
{
    uint8_t  pseudo[12] = { 0 };
    uint8_t  copy[MAX_FRAME];
    uint16_t sum;

    memcpy(&pseudo[0], source, 4);
    memcpy(&pseudo[4], destination, 4);
    pseudo[9] = 17;
    WriteBe16(&pseudo[10], (uint16_t)length);
    memcpy(copy, segment, length);
    copy[6] = copy[7] = 0;
    sum = (uint16_t)~AddWords(AddWords(0, pseudo, sizeof(pseudo)), copy, length);
    return sum == 0 ? 0xFFFF : sum;
}

static NetAddress_t
V4(const uint8_t* bytes)
{
    NetAddress_t address;

    NetAddressFromIpv4(bytes, &address);
    return address;
}

typedef struct Reply {
    uint8_t        Type;
    uint32_t       Xid;
    uint8_t        YourAddress[4];
    uint8_t        LinkAddress[6];
    const uint8_t* Server;
    const uint8_t* Mask;
    const uint8_t* Router;
    uint32_t       Lease;
    const uint8_t* SourceAddress;
    const uint8_t* IpDestination;
    uint16_t       SourcePort;
    uint32_t       ExtraPad;
} Reply_t;

static Reply_t
MakeReply(uuid_t device, uint8_t type, uint32_t xid)
{
    Reply_t reply;

    memset(&reply, 0, sizeof(reply));
    reply.Type = type;
    reply.Xid = xid;
    memcpy(reply.YourAddress, g_offered, 4);
    reply.YourAddress[3] = (uint8_t)(reply.YourAddress[3] + device - 1);
    memcpy(reply.LinkAddress, LinkOf(device), 6);
    reply.Server = g_server;
    reply.Mask = g_mask;
    reply.Router = g_router;
    reply.Lease = 100;
    reply.SourceAddress = g_server;
    reply.IpDestination = g_broadcast;
    reply.SourcePort = 67;
    return reply;
}

static void
PutOption(uint8_t* bytes, uint32_t* position, uint8_t code, const uint8_t* value, uint8_t size)
{
    bytes[(*position)++] = code;
    bytes[(*position)++] = size;
    memcpy(&bytes[*position], value, size);
    *position += size;
}

static uint32_t
MakeReplyFrame(uint8_t* frame, uuid_t device, const Reply_t* reply)
{
    uint8_t* ip = &frame[ETHERNET_SIZE];
    uint8_t* udp = &frame[UDP_START];
    uint8_t* bootp = &frame[BOOTP_START];
    uint32_t position = BOOTP_OPTIONS;
    uint8_t  value[4];
    uint32_t length;

    memset(frame, 0, MAX_FRAME);
    memcpy(&frame[0], memcmp(reply->IpDestination, g_broadcast, 4) == 0 ? g_broadcastLink : LinkOf(device), 6);
    memcpy(&frame[6], g_serverLink, 6);
    WriteBe16(&frame[12], 0x0800);

    bootp[BOOTP_OP] = 2;
    bootp[BOOTP_HTYPE] = 1;
    bootp[BOOTP_HLEN] = 6;
    WriteBe32(&bootp[BOOTP_XID], reply->Xid);
    memcpy(&bootp[BOOTP_YIADDR], reply->YourAddress, 4);
    memcpy(&bootp[BOOTP_CHADDR], reply->LinkAddress, 6);
    memcpy(&bootp[BOOTP_COOKIE], g_cookie, 4);

    if (reply->Type != 0) {
        PutOption(bootp, &position, 53, &reply->Type, 1);
    }
    if (reply->Server != NULL) {
        PutOption(bootp, &position, 54, reply->Server, 4);
    }
    if (reply->Mask != NULL) {
        PutOption(bootp, &position, 1, reply->Mask, 4);
    }
    if (reply->Router != NULL) {
        PutOption(bootp, &position, 3, reply->Router, 4);
    }
    if (reply->Lease != 0) {
        WriteBe32(value, reply->Lease);
        PutOption(bootp, &position, 51, value, 4);
    }
    bootp[position++] = 255;
    position += reply->ExtraPad;

    length = UDP_SIZE + position;
    WriteBe16(&udp[0], reply->SourcePort);
    WriteBe16(&udp[2], 68);
    WriteBe16(&udp[4], (uint16_t)length);
    WriteBe16(&udp[6], UdpChecksum(reply->SourceAddress, reply->IpDestination, udp, length));

    ip[0] = 0x45;
    WriteBe16(&ip[2], (uint16_t)(IPV4_SIZE + length));
    ip[8] = 64;
    ip[9] = 17;
    memcpy(&ip[12], reply->SourceAddress, 4);
    memcpy(&ip[16], reply->IpDestination, 4);
    WriteBe16(&ip[10], (uint16_t)~AddWords(0, ip, IPV4_SIZE));
    return ETHERNET_SIZE + IPV4_SIZE + length;
}

static void
SendReply(Fixture_t* fixture, uuid_t device, const Reply_t* reply)
{
    uint8_t  frame[MAX_FRAME];
    uint32_t length = MakeReplyFrame(frame, device, reply);

    Offer(fixture, device, frame, length);
}

static void
AnswerArp(Fixture_t* fixture, uuid_t device, const uint8_t* address, const uint8_t* link)
{
    uint8_t                frame[60] = { 0 };
    uint8_t*               arp = &frame[ETHERNET_SIZE];
    NetDhcpInterfaceInfo_t info = Info(fixture, device);

    memcpy(&frame[0], LinkOf(device), 6);
    memcpy(&frame[6], link, 6);
    WriteBe16(&frame[12], 0x0806);
    WriteBe16(&arp[0], 1);
    WriteBe16(&arp[2], 0x0800);
    arp[4] = 6;
    arp[5] = 4;
    WriteBe16(&arp[6], 2);
    memcpy(&arp[8], link, 6);
    memcpy(&arp[14], address, 4);
    memcpy(&arp[18], LinkOf(device), 6);
    memcpy(&arp[24], info.Lease.Address.Bytes, 4);
    Offer(fixture, device, frame, sizeof(frame));
}

static void
AnswerServerArp(Fixture_t* fixture, uuid_t device)
{
    if (fixture->SentCount != 0 && ReadBe16(&fixture->Sent[fixture->SentCount - 1].Bytes[12]) == 0x0806) {
        AnswerArp(fixture, device, g_server, g_serverLink);
    }
}

static void
FillChecksum(SentFrame_t* sent)
{
    uint16_t sum;

    CHECK(sent->Checksum.Start == UDP_START && sent->Checksum.Offset == 6 && sent->Checksum.Udp);
    sum = (uint16_t)~AddWords(0, &sent->Bytes[UDP_START], sent->Length - UDP_START);
    WriteBe16(&sent->Bytes[UDP_START + 6], sum == 0 ? 0xFFFF : sum);
}

static const uint8_t*
CheckClientFrame(SentFrame_t* sent, uuid_t device, const uint8_t* linkDestination, const uint8_t* source,
                 const uint8_t* destination)
{
    const uint8_t* ip = &sent->Bytes[ETHERNET_SIZE];
    const uint8_t* udp = &sent->Bytes[UDP_START];

    CHECK(sent->Device == device);
    CHECK(sent->Length == BOOTP_START + BOOTP_SIZE);
    CHECK(memcmp(&sent->Bytes[0], linkDestination, 6) == 0 && memcmp(&sent->Bytes[6], LinkOf(device), 6) == 0);
    CHECK(ReadBe16(&sent->Bytes[12]) == 0x0800);
    CHECK(ip[0] == 0x45 && ReadBe16(&ip[2]) == IPV4_SIZE + UDP_SIZE + BOOTP_SIZE);
    CHECK(ip[8] == UDP_HOP_LIMIT && ip[9] == 17 && AddWords(0, ip, IPV4_SIZE) == 0xFFFF);
    CHECK(memcmp(&ip[12], source, 4) == 0 && memcmp(&ip[16], destination, 4) == 0);
    CHECK(ReadBe16(&udp[0]) == 68 && ReadBe16(&udp[2]) == 67 && ReadBe16(&udp[4]) == UDP_SIZE + BOOTP_SIZE);
    FillChecksum(sent);
    CHECK(ReadBe16(&udp[6]) == UdpChecksum(source, destination, udp, UDP_SIZE + BOOTP_SIZE));
    return &sent->Bytes[BOOTP_START];
}

static void
RunToDiscover(Fixture_t* fixture, uuid_t device)
{
    AttachAdapter(fixture, device, true);
    Advance(fixture, SECOND);
    CHECK(Info(fixture, device).State == NET_DHCP_STATE_SELECTING);
}

static void
RunToBound(Fixture_t* fixture, uuid_t device, Reply_t* reply)
{
    reply->Type = OFFER;
    SendReply(fixture, device, reply);
    CHECK(Info(fixture, device).State == NET_DHCP_STATE_REQUESTING);
    reply->Type = ACK;
    SendReply(fixture, device, reply);
    CHECK(Info(fixture, device).State == NET_DHCP_STATE_BOUND);
    ClearSent(fixture);
}

static bool
HasRoute(Fixture_t* fixture, uuid_t device, const uint8_t* destination, uint8_t prefix, const uint8_t* nextHop)
{
    NetRoute_t route;

    memset(&route, 0, sizeof(route));
    route.Destination = V4(destination);
    route.PrefixLength = prefix;
    route.Interface = fixture->Interfaces[device - 1];
    route.HasNextHop = nextHop != NULL;
    if (nextHop != NULL) {
        route.NextHop = V4(nextHop);
    }
    if (NetRouteTableAdd(NetCoreGetRoutes(fixture->Core), &route) == OS_EEXISTS) {
        return true;
    }
    CHECK_OK(NetRouteTableRemove(NetCoreGetRoutes(fixture->Core), &route));
    return false;
}

static bool
HasAddress(Fixture_t* fixture, const uint8_t* bytes, NetAddressEntry_t* entryOut)
{
    NetAddress_t address = V4(bytes);

    return NetAddressTableFindLocal(NetCoreGetAddresses(fixture->Core), &address, entryOut) == OS_EOK;
}

/**
 * End-to-end tests.
 */

static void
TestCreateChecks(void)
{
    Fixture_t*             fixture = Start();
    NetIfconfig_t*         second = NULL;
    NetIfconfigInterface_t info;
    NetInterfaceRef_t      missing = { 0 };

    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigCreate(NULL, fixture->Modules.Udp, &second));
    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigCreate(fixture->Modules.Control, NULL, &second));
    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigCreate(fixture->Modules.Control, fixture->Modules.Udp, NULL));
    // Control module already has hooks from fixture->Ifconfig.
    CHECK_STATUS(OS_EEXISTS, NetIfconfigCreate(fixture->Modules.Control, fixture->Modules.Udp, &second));
    CHECK(second == NULL);

    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigGetInterface(NULL, &missing, &info));
    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigGetInterface(fixture->Ifconfig, NULL, &info));
    CHECK_STATUS(OS_EINVALPARAMS, NetIfconfigGetInterface(fixture->Ifconfig, &missing, NULL));
    CHECK_STATUS(OS_ENOENT, NetIfconfigGetInterface(fixture->Ifconfig, &missing, &info));
    Stop(fixture);
}

// End-to-end: Ethernet adapter is brought up by ifconfig policy, obtains a
// lease over the wire, installs address + subnet + default routes, and answers
// ARP and off-link ICMP echo through the router.
static void
TestDiscoverOfferAndAck(void)
{
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(1, OFFER, 1000);
    NetInterface_t         entry;
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      addressEntry;
    NetRouteResult_t       result;
    NetAddress_t           far = V4((uint8_t[4]) { 192, 0, 2, 7 });
    uint8_t                frame[60] = { 0 };

    AttachAdapter(fixture, 1, false);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(fixture->Core), &fixture->Interfaces[0], &entry));
    CHECK(entry.AdminUp);
    CHECK(HasRoute(fixture, 1, g_broadcast, 32, NULL));
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT);

    SetLink(fixture, 1, true);
    Advance(fixture, SECOND);
    CHECK(fixture->SentCount == 1);
    CheckClientFrame(&fixture->Sent[0], 1, g_broadcastLink, g_unspecified, g_broadcast);

    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REQUESTING && fixture->SentCount == 2);
    CheckClientFrame(&fixture->Sent[1], 1, g_broadcastLink, g_unspecified, g_broadcast);

    reply.Type = ACK;
    SendReply(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(info.State == NET_DHCP_STATE_BOUND);
    CHECK(HasAddress(fixture, g_offered, &addressEntry));
    CHECK(addressEntry.Value.PrefixLength == 24 && addressEntry.Value.State == NET_ADDRESS_PREFERRED);
    CHECK(addressEntry.Value.ValidUntil == info.Lease.ExpiresAt);
    CHECK(HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 2, 0 }, 24, NULL));
    CHECK(HasRoute(fixture, 1, g_unspecified, 0, g_router));
    CHECK_OK(NetRouteTableLookup(NetCoreGetRoutes(fixture->Core), &far, &result));
    CHECK(result.HasNextHop && memcmp(result.NextHop.Bytes, g_router, 4) == 0);

    // Leased address answers ARP.
    ClearSent(fixture);
    memcpy(&frame[0], g_broadcastLink, 6);
    memcpy(&frame[6], g_serverLink, 6);
    WriteBe16(&frame[12], 0x0806);
    WriteBe16(&frame[14], 1);
    WriteBe16(&frame[16], 0x0800);
    frame[18] = 6;
    frame[19] = 4;
    WriteBe16(&frame[20], 1);
    memcpy(&frame[22], g_serverLink, 6);
    memcpy(&frame[28], g_server, 4);
    memcpy(&frame[38], g_offered, 4);
    Offer(fixture, 1, frame, sizeof(frame));
    CHECK(fixture->SentCount == 1 && ReadBe16(&fixture->Sent[0].Bytes[12]) == 0x0806);
    CHECK(ReadBe16(&fixture->Sent[0].Bytes[20]) == 2);

    // Off-link ICMP echo replies through default route.
    ClearSent(fixture);
    {
        uint8_t  echo[60] = { 0 };
        uint8_t* ip = &echo[ETHERNET_SIZE];
        uint8_t* icmp = &ip[IPV4_SIZE];

        memcpy(&echo[0], LinkOf(1), 6);
        memcpy(&echo[6], g_routerLink, 6);
        WriteBe16(&echo[12], 0x0800);
        ip[0] = 0x45;
        WriteBe16(&ip[2], IPV4_SIZE + 8);
        ip[8] = 64;
        ip[9] = 1;
        memcpy(&ip[12], far.Bytes, 4);
        memcpy(&ip[16], g_offered, 4);
        WriteBe16(&ip[10], (uint16_t)~AddWords(0, ip, IPV4_SIZE));
        icmp[0] = 8;
        WriteBe16(&icmp[4], 7);
        WriteBe16(&icmp[2], (uint16_t)~AddWords(0, icmp, 8));
        Offer(fixture, 1, echo, sizeof(echo));
    }
    CHECK(fixture->SentCount == 1 && ReadBe16(&fixture->Sent[0].Bytes[12]) == 0x0806);
    AnswerArp(fixture, 1, g_router, g_routerLink);
    CHECK(fixture->SentCount == 2 && memcmp(&fixture->Sent[1].Bytes[0], g_routerLink, 6) == 0);
    CHECK(fixture->Sent[1].Bytes[ETHERNET_SIZE + 9] == 1 && fixture->Sent[1].Bytes[ETHERNET_SIZE + IPV4_SIZE] == 0);
    Stop(fixture);
}

// End-to-end T1 renewal (unicast), T2 rebinding (broadcast), in-place lifetime
// extension, and prefix replacement in the stack tables.
static void
TestRenewRebindAndReplace(void)
{
    static const uint8_t   wideMask[4] = { 255, 255, 0, 0 };
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(1, OFFER, 1000);
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      before;
    NetAddressEntry_t      after;

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(HasAddress(fixture, g_offered, &before));

    // T1: ARP for server, then unicast REQUEST.
    fixture->Random = 2222;
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_RENEWING);
    AnswerServerArp(fixture, 1);
    CHECK(fixture->SentCount == 2);
    CheckClientFrame(&fixture->Sent[1], 1, g_serverLink, g_offered, g_server);

    // T2: broadcast REQUEST from leased address, answered by ACK extending lifetimes.
    fixture->Random = 3333;
    Advance(fixture, info.Lease.RebindAt - fixture->Now);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REBINDING && fixture->SentCount == 3);
    CheckClientFrame(&fixture->Sent[2], 1, g_broadcastLink, g_offered, g_broadcast);

    Advance(fixture, SECOND);
    reply = MakeReply(1, ACK, 3333);
    reply.Lease = 200;
    SendReply(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(info.State == NET_DHCP_STATE_BOUND);
    CHECK(HasAddress(fixture, g_offered, &after));
    CHECK(after.Self.Slot == before.Self.Slot && after.Self.Generation == before.Self.Generation);
    CHECK(after.Value.ValidUntil == info.Lease.ExpiresAt);

    // Unicast renewal ACK that changes prefix length replaces address & subnet route.
    fixture->Random = 4444;
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(1, ACK, 4444);
    reply.IpDestination = g_offered;
    reply.Mask = wideMask;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND && Info(fixture, 1).Lease.PrefixLength == 16);
    CHECK(HasAddress(fixture, g_offered, &after) && after.Value.PrefixLength == 16);
    CHECK(!HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 2, 0 }, 24, NULL));
    CHECK(HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 0, 0 }, 16, NULL));
    CHECK(HasRoute(fixture, 1, g_unspecified, 0, g_router));
    Stop(fixture);
}

// Lease expiry and NAK tear down the installed address and routes while leaving
// the stack's limited broadcast route intact.
static void
TestLeaseLoss(void)
{
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(1, OFFER, 1000);
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      entry;

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    fixture->Random = 5555;
    Advance(fixture, info.Lease.ExpiresAt - fixture->Now);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
    CHECK(!HasAddress(fixture, g_offered, &entry));
    CHECK(!HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 2, 0 }, 24, NULL));
    CHECK(!HasRoute(fixture, 1, g_unspecified, 0, g_router));
    CHECK(HasRoute(fixture, 1, g_broadcast, 32, NULL));
    CHECK(Stats(fixture).LeasesLost == 1);

    reply = MakeReply(1, OFFER, 5555);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply.Type = NAK;
    reply.Xid = 5555;
    reply.IpDestination = g_offered;
    SendReply(fixture, 1, &reply);
    // The address goes at once. Discovery starts again a second later.
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT && !HasAddress(fixture, g_offered, &entry));
    CHECK(Stats(fixture).LeasesLost == 2 && Stats(fixture).NaksReceived == 1);
    Advance(fixture, SECOND);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
    Stop(fixture);
}

// Takes the link of an interface down and up, and lets the first REQUEST of the
// check go out with the transaction ID xid.
static void
RunToLinkCheck(Fixture_t* fixture, uuid_t device, uint32_t xid)
{
    ClearSent(fixture);
    SetLink(fixture, device, false);
    fixture->Random = xid;
    SetLink(fixture, device, true);
    CHECK(Info(fixture, device).State == NET_DHCP_STATE_REBOOTING && fixture->SentCount == 0);
    Advance(fixture, SECOND);
    CHECK(fixture->SentCount == 1);
}

// The lease stays in the tables while it is checked after a link change. An ACK
// only moves the lifetimes, and a NAK removes the address and the routes.
static void
TestLinkCheck(void)
{
    static const uint8_t subnet[4] = { 10, 0, 2, 0 };
    Fixture_t*           fixture = Start();
    Reply_t              reply = MakeReply(1, OFFER, 1000);
    NetAddressEntry_t    before;
    NetAddressEntry_t    after;
    uint64_t             routes;
    uint32_t             i;

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    CHECK(HasAddress(fixture, g_offered, &before));
    Advance(fixture, 10 * SECOND);

    routes = NetRouteTableGetGeneration(NetCoreGetRoutes(fixture->Core));
    RunToLinkCheck(fixture, 1, 2222);
    // The message has no client address (ciaddr), so it leaves from 0.0.0.0
    // although the interface still has its address.
    CheckClientFrame(&fixture->Sent[0], 1, g_broadcastLink, g_unspecified, g_broadcast);
    CHECK(HasAddress(fixture, g_offered, &after));
    CHECK(after.Self.Slot == before.Self.Slot && after.Self.Generation == before.Self.Generation);
    CHECK(after.Value.ValidUntil == before.Value.ValidUntil);
    reply = MakeReply(1, ACK, 2222);
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND);
    CHECK(HasAddress(fixture, g_offered, &after));
    CHECK(after.Self.Slot == before.Self.Slot && after.Self.Generation == before.Self.Generation);
    CHECK(after.Value.ValidUntil == before.Value.ValidUntil + 11 * SECOND);
    CHECK(NetRouteTableGetGeneration(NetCoreGetRoutes(fixture->Core)) == routes);
    CHECK(HasRoute(fixture, 1, subnet, 24, NULL) && HasRoute(fixture, 1, g_unspecified, 0, g_router));

    // Nobody answers. The client looks for a server and keeps its address.
    RunToLinkCheck(fixture, 1, 1000);
    Advance(fixture, 4 * SECOND);
    Advance(fixture, 8 * SECOND);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING && fixture->SentCount == 3);
    CHECK(HasAddress(fixture, g_offered, &after));
    CHECK(HasRoute(fixture, 1, subnet, 24, NULL) && HasRoute(fixture, 1, g_unspecified, 0, g_router));

    // The second REQUEST of the check, the DISCOVER and the REQUEST for the
    // offer leave from 0.0.0.0 as well, with the old address still installed.
    reply = MakeReply(1, OFFER, 1000);
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REQUESTING && fixture->SentCount == 4);
    CHECK(HasAddress(fixture, g_offered, &after));
    for (i = 1; i < 4; i++) {
        CheckClientFrame(&fixture->Sent[i], 1, g_broadcastLink, g_unspecified, g_broadcast);
    }

    // The old address is still assigned, so an answer to it is taken as well.
    RunToLinkCheck(fixture, 1, 4444);
    reply = MakeReply(1, ACK, 4444);
    reply.IpDestination = g_offered;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND);

    RunToLinkCheck(fixture, 1, 3333);
    reply = MakeReply(1, NAK, 3333);
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT && !HasAddress(fixture, g_offered, &after));
    CHECK(!HasRoute(fixture, 1, subnet, 24, NULL) && !HasRoute(fixture, 1, g_unspecified, 0, g_router));
    Stop(fixture);
}

// A link that goes down makes ARP forget the hosts behind it, and only those.
static void
TestLinkDownForgetsNeighbors(void)
{
    Fixture_t*    fixture = Start();
    Reply_t       reply = MakeReply(1, OFFER, 1000);
    NetArpStats_t arp;
    uuid_t        device;

    RunToDiscover(fixture, 1);
    AttachAdapter(fixture, 2, true);
    Advance(fixture, SECOND);
    for (device = 1; device <= DEVICES; device++) {
        reply = MakeReply(device, OFFER, 1000);
        RunToBound(fixture, device, &reply);
    }

    // Each interface asks for the server at T1, and learns its link address.
    fixture->Random = 2222;
    Advance(fixture, Info(fixture, 1).Lease.RenewAt - fixture->Now);
    CHECK(fixture->SentCount == 2);
    for (device = 1; device <= DEVICES; device++) {
        AnswerArp(fixture, device, g_server, g_serverLink);
    }
    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(arp.Neighbors == 2);
    SetLink(fixture, 2, false);
    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(arp.Neighbors == 1);
    SetLink(fixture, 1, false);
    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(arp.Neighbors == 0);
    Stop(fixture);
}

// Oversized UDP payloads (>1472 bytes) are dropped as NET_DHCP_DROP_TOO_LONG
// and their receive buffers released; unicast OFFERs before assignment are
// dropped by IPv4.
static void
TestOversizedAndUnicastOffer(void)
{
    Fixture_t*     fixture = Start();
    Reply_t        reply = MakeReply(1, OFFER, 1000);
    NetDhcpStats_t stats;
    NetIpv4Stats_t ipv4;

    AttachAdapterWithMtu(fixture, 1, true, 1600);
    Advance(fixture, SECOND);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);

    // Pad payload past 1472 bytes (NET_IFCONFIG_DHCP_MAX_REPLY).
    reply.ExtraPad = 1300;
    SendReply(fixture, 1, &reply);
    stats = Stats(fixture);
    CHECK(stats.Received == 1 && stats.Dropped[NET_DHCP_DROP_TOO_LONG] == 1);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
    CHECK(BuffersInFlight(fixture) == 0);

    // Unicast OFFER to unassigned address never reaches the client.
    reply = MakeReply(1, OFFER, 1000);
    reply.IpDestination = g_offered;
    SendReply(fixture, 1, &reply);
    NetIpv4GetStats(fixture->Modules.Ipv4, &ipv4);
    CHECK(ipv4.Dropped[NET_IPV4_DROP_NOT_LOCAL] == 1);
    CHECK(Stats(fixture).Received == 1);
    Stop(fixture);
}

// Driver replacement preserves a lease; device removal cancels the client's
// timer and clears its interface record.
static void
TestLinkDriverReplacementAndRemoval(void)
{
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(1, OFFER, 1000);
    NetAdapterStatus_t     status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    NetDhcpInterfaceInfo_t info;
    NetIfconfigInterface_t gone;
    NetAddressEntry_t      entry;

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);

    status.State = NET_ADAPTER_CLOSED;
    NetTestOnState(NetCoreGetBridge(fixture->Core), 1, PORT, fixture->Instances[0], &status);
    Drain(fixture);
    status.State = NET_ADAPTER_RUNNING;
    memcpy(status.Mac, LinkOf(1), 6);
    fixture->Instances[0] = 1 + DEVICES;
    NetTestOnState(NetCoreGetBridge(fixture->Core), 1, PORT, fixture->Instances[0], &status);
    Drain(fixture);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND && HasAddress(fixture, g_offered, &entry));
    CHECK(Info(fixture, 1).Lease.ExpiresAt == info.Lease.ExpiresAt);

    NetTestOnRemoved(NetCoreGetBridge(fixture->Core), 1, PORT, fixture->Instances[0]);
    Drain(fixture);
    CHECK_STATUS(OS_ENOENT, NetIfconfigGetInterface(fixture->Ifconfig, &fixture->Interfaces[0], &gone));
    CHECK(NetTimerGetCount(NetCoreGetTimers(fixture->Core)) == 0);
    Stop(fixture);
}

static void
AddConflictingRoute(Fixture_t* fixture, uuid_t device, const uint8_t* destination, uint8_t prefix,
                    const uint8_t* nextHop, NetRoute_t* routeOut)
{
    memset(routeOut, 0, sizeof(*routeOut));
    routeOut->Destination = V4(destination);
    routeOut->PrefixLength = prefix;
    routeOut->Interface = fixture->Interfaces[device - 1];
    routeOut->HasNextHop = nextHop != NULL;
    if (nextHop != NULL) {
        routeOut->NextHop = V4(nextHop);
    }
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(fixture->Core), routeOut));
}

// Two interfaces keep separate leases; route installation conflicts roll back
// all earlier table writes cleanly.
static void
TestTwoInterfacesAndRollbacks(void)
{
    static const uint8_t subnet[4] = { 10, 0, 2, 0 };
    Fixture_t*           fixture = Start();
    Reply_t              reply;
    NetAddressEntry_t    entry;
    NetRoute_t           conflict;

    RunToDiscover(fixture, 1);
    fixture->Random = 2000;
    AttachAdapter(fixture, 2, true);
    Advance(fixture, SECOND);
    CHECK(fixture->SentCount == 2);

    // Reply for interface 2 arriving on interface 1 is dropped as NOT_OURS.
    reply = MakeReply(2, OFFER, 2000);
    SendReply(fixture, 1, &reply);
    CHECK(Stats(fixture).Dropped[NET_DHCP_DROP_NOT_OURS] == 1);

    // Subnet route conflict on interface 1 rolls back the address.
    AddConflictingRoute(fixture, 1, subnet, 24, NULL, &conflict);
    reply = MakeReply(1, OFFER, 1000);
    SendReply(fixture, 1, &reply);
    reply.Type = ACK;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT && Stats(fixture).ConfigurationFailures == 1);
    CHECK(!HasAddress(fixture, g_offered, &entry));
    CHECK(!HasRoute(fixture, 1, g_unspecified, 0, g_router));
    CHECK_OK(NetRouteTableRemove(NetCoreGetRoutes(fixture->Core), &conflict));

    // Default route conflict rolls back subnet route and address.
    AddConflictingRoute(fixture, 1, g_unspecified, 0, g_server, &conflict);
    Advance(fixture, 10 * SECOND);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
    reply = MakeReply(1, OFFER, 2000);
    SendReply(fixture, 1, &reply);
    reply.Type = ACK;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT && Stats(fixture).ConfigurationFailures == 2);
    CHECK(!HasAddress(fixture, g_offered, &entry));
    CHECK(!HasRoute(fixture, 1, subnet, 24, NULL));
    CHECK_OK(NetRouteTableRemove(NetCoreGetRoutes(fixture->Core), &conflict));

    // Both interfaces bind cleanly once the conflict is gone.
    Advance(fixture, 10 * SECOND);
    reply = MakeReply(1, OFFER, 2000);
    RunToBound(fixture, 1, &reply);
    reply = MakeReply(2, OFFER, 2000);
    RunToBound(fixture, 2, &reply);
    CHECK(Info(fixture, 1).Lease.Address.Bytes[3] == 15 && Info(fixture, 2).Lease.Address.Bytes[3] == 16);
    Stop(fixture);
}

static void
AppReceive(void* context, uint64_t now, NetPacketContext_t* packets, NetPacketRef_t* payload,
           const NetUdpDatagram_t* datagram)
{
    CHECK_OK(NetPacketRelease(packets, payload));
}

static void
AppSendCompleted(void* context, uint64_t cookie, oserr_t status)
{
}

// Port 68 in use delays DHCP until freed; shutdown quiesces timers and socket.
static void
TestPortInUseAndShutdown(void)
{
    Fixture_t*        fixture = Start();
    NetUdpHandlers_t  handlers;
    NetUdpSocketRef_t socket;
    NetAddress_t      any = V4(g_unspecified);
    Reply_t           reply = MakeReply(1, OFFER, 1000);

    memset(&handlers, 0, sizeof(handlers));
    handlers.Context = fixture;
    handlers.Receive = AppReceive;
    handlers.SendCompleted = AppSendCompleted;
    CHECK_OK(NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &socket));
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket, &any, 68));

    AttachAdapter(fixture, 1, true);
    Advance(fixture, SECOND);
    CHECK(fixture->SentCount == 0 && Stats(fixture).SendsRefused == 1);

    CHECK_OK(NetUdpSocketClose(fixture->Modules.Udp, &socket));
    Advance(fixture, 4 * SECOND);
    CHECK(fixture->SentCount == 1);
    CheckClientFrame(&fixture->Sent[0], 1, g_broadcastLink, g_unspecified, g_broadcast);

    RunToBound(fixture, 1, &reply);
    fixture->Random = 2000;
    AttachAdapter(fixture, 2, true);
    CHECK(NetTimerGetCount(NetCoreGetTimers(fixture->Core)) >= 2);
    Stop(fixture);
}

/**
 * Log lines.
 */

#define MAX_LOG 16384

// While it runs, the log of the sources goes to a file instead of stderr. The
// log macros of the host tests print only when NET_TEST_VERBOSE is set.
typedef struct LogCapture {
    FILE* File;
    int   SavedStderr;
    char* SavedVerbose;
} LogCapture_t;

static LogCapture_t
StartLogCapture(void)
{
    const char*  verbose = getenv("NET_TEST_VERBOSE");
    LogCapture_t capture = {
        .File = tmpfile(), .SavedStderr = dup(STDERR_FILENO), .SavedVerbose = verbose != NULL ? strdup(verbose) : NULL
    };

    CHECK(capture.File != NULL && capture.SavedStderr >= 0);
    CHECK(dup2(fileno(capture.File), STDERR_FILENO) >= 0);
    CHECK(setenv("NET_TEST_VERBOSE", "1", 1) == 0);
    return capture;
}

// Ends the capture and copies what was logged into text.
static void
StopLogCapture(LogCapture_t* capture, char* text)
{
    size_t length;

    CHECK(dup2(capture->SavedStderr, STDERR_FILENO) >= 0);
    close(capture->SavedStderr);
    CHECK((capture->SavedVerbose != NULL ? setenv("NET_TEST_VERBOSE", capture->SavedVerbose, 1)
                                         : unsetenv("NET_TEST_VERBOSE")) == 0);
    free(capture->SavedVerbose);

    rewind(capture->File);
    length = fread(text, 1, MAX_LOG - 1, capture->File);
    CHECK(length < MAX_LOG - 1);
    text[length] = 0;
    fclose(capture->File);
}

static uint32_t
CountText(const char* text, const char* wanted)
{
    uint32_t count = 0;

    for (text = strstr(text, wanted); text != NULL; text = strstr(text + 1, wanted)) {
        count++;
    }
    return count;
}

#define BOUND_LINE "[DEBUG] NET-DHCP: device 1 port 0 got the address "
#define LOST_LINE  "[DEBUG] NET-DHCP: device 1 port 0 lost the address "

// A lease is logged when it is installed and when it is lost, with the reason.
// A renewal that only moves the lifetimes logs nothing.
static void
TestLeaseLogLines(void)
{
    static const uint8_t   wideMask[4] = { 255, 255, 0, 0 };
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(1, OFFER, 1000);
    char*                  text = malloc(MAX_LOG);
    LogCapture_t           capture;
    NetDhcpInterfaceInfo_t info;
    NetRoute_t             conflict;

    CHECK(text != NULL);
    RunToDiscover(fixture, 1);
    capture = StartLogCapture();
    RunToBound(fixture, 1, &reply);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, BOUND_LINE "10.0.2.15/24, router 10.0.2.1, lease 100 seconds\n") == 1);
    CHECK(CountText(text, LOST_LINE) == 0);

    // A renewal of the same lease.
    capture = StartLogCapture();
    fixture->Random = 2222;
    info = Info(fixture, 1);
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(1, ACK, 2222);
    reply.IpDestination = g_offered;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND);

    // The lease runs out.
    fixture->Random = 5555;
    info = Info(fixture, 1);
    Advance(fixture, info.Lease.ExpiresAt - fixture->Now);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, BOUND_LINE) == 0);
    CHECK(CountText(text, LOST_LINE) == 1 && CountText(text, LOST_LINE "10.0.2.15/24: it expired\n") == 1);

    // A lease without a router and without an end.
    capture = StartLogCapture();
    reply = MakeReply(1, OFFER, 5555);
    reply.Router = NULL;
    reply.Lease = 0xFFFFFFFF;
    RunToBound(fixture, 1, &reply);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, BOUND_LINE "10.0.2.15/24, router none, lease without end\n") == 1);
    Stop(fixture);

    // A renewal with a new prefix length replaces the lease. That is not a loss.
    fixture = Start();
    RunToDiscover(fixture, 1);
    reply = MakeReply(1, OFFER, 1000);
    RunToBound(fixture, 1, &reply);
    capture = StartLogCapture();
    info = Info(fixture, 1);
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(1, ACK, 1000);
    reply.IpDestination = g_offered;
    reply.Mask = wideMask;
    SendReply(fixture, 1, &reply);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, BOUND_LINE "10.0.2.15/16") == 1 && CountText(text, LOST_LINE) == 0);

    // A new prefix length whose subnet route cannot be added.
    AddConflictingRoute(fixture, 1, (uint8_t[4]) { 10, 0, 2, 0 }, 24, NULL, &conflict);
    capture = StartLogCapture();
    ClearSent(fixture);
    info = Info(fixture, 1);
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(1, ACK, 1000);
    reply.IpDestination = g_offered;
    SendReply(fixture, 1, &reply);
    StopLogCapture(&capture, text);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT);
    CHECK(CountText(text, LOST_LINE "10.0.2.15/16: the renewed lease could not be applied\n") == 1);
    CHECK_OK(NetRouteTableRemove(NetCoreGetRoutes(fixture->Core), &conflict));

    // A NAK for a renewal.
    Advance(fixture, 10 * SECOND);
    reply = MakeReply(1, OFFER, 1000);
    RunToBound(fixture, 1, &reply);
    capture = StartLogCapture();
    info = Info(fixture, 1);
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(1, NAK, 1000);
    reply.IpDestination = g_offered;
    SendReply(fixture, 1, &reply);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, LOST_LINE) == 1);
    CHECK(CountText(text, LOST_LINE "10.0.2.15/24: the server refused it (NAK)\n") == 1);

    // The device is removed.
    Advance(fixture, SECOND);
    reply = MakeReply(1, OFFER, 1000);
    RunToBound(fixture, 1, &reply);
    capture = StartLogCapture();
    NetTestOnState(NetCoreGetBridge(fixture->Core), 1, PORT, fixture->Instances[0],
                   &(NetAdapterStatus_t) { .State = NET_ADAPTER_CLOSED, .Mtu = 1500 });
    NetTestOnRemoved(NetCoreGetBridge(fixture->Core), 1, PORT, fixture->Instances[0]);
    Drain(fixture);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, LOST_LINE) == 1);
    CHECK(CountText(text, LOST_LINE "10.0.2.15/24: the interface was removed\n") == 1);
    Stop(fixture);
    free(text);
}

// A lease that is kept by the check after a link change logs nothing. One that
// is replaced logs the new address, and one that is refused names the check.
static void
TestLinkCheckLogLines(void)
{
    Fixture_t*   fixture = Start();
    Reply_t      reply = MakeReply(1, OFFER, 1000);
    char*        text = malloc(MAX_LOG);
    LogCapture_t capture;

    CHECK(text != NULL);
    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);

    capture = StartLogCapture();
    RunToLinkCheck(fixture, 1, 2222);
    reply = MakeReply(1, ACK, 2222);
    SendReply(fixture, 1, &reply);
    StopLogCapture(&capture, text);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND);
    CHECK(CountText(text, BOUND_LINE) == 0 && CountText(text, LOST_LINE) == 0);

    // The second REQUEST is answered. The lease counts from it.
    capture = StartLogCapture();
    RunToLinkCheck(fixture, 1, 1000);
    Advance(fixture, 4 * SECOND);
    CHECK(fixture->SentCount == 2);
    reply = MakeReply(1, ACK, 1000);
    reply.YourAddress[3] = 77;
    SendReply(fixture, 1, &reply);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, BOUND_LINE "10.0.2.77/24, router 10.0.2.1, lease 100 seconds\n") == 1);
    CHECK(CountText(text, LOST_LINE) == 0);

    capture = StartLogCapture();
    RunToLinkCheck(fixture, 1, 3333);
    reply = MakeReply(1, NAK, 3333);
    SendReply(fixture, 1, &reply);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, BOUND_LINE) == 0 && CountText(text, LOST_LINE) == 1);
    CHECK(CountText(text, LOST_LINE "10.0.2.77/24: the server refused it in the check after the link came up (NAK)\n")
          == 1);
    Stop(fixture);
    free(text);
}

#define ROUTER_LINE "[WARN] NET-DHCP: device 1 port 0 ignored the router 0.0.0.0 of its lease"

// A lease whose router is no address of a host is taken without a router. That
// is logged when the lease is installed, and not again when it is extended.
static void
TestIgnoredRouterLogLine(void)
{
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(1, OFFER, 1000);
    char*                  text = malloc(MAX_LOG);
    LogCapture_t           capture;
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      entry;

    CHECK(text != NULL);
    RunToDiscover(fixture, 1);
    capture = StartLogCapture();
    reply.Router = g_unspecified;
    RunToBound(fixture, 1, &reply);
    CHECK(HasAddress(fixture, g_offered, &entry));
    CHECK(!HasRoute(fixture, 1, g_unspecified, 0, g_unspecified) && !HasRoute(fixture, 1, g_unspecified, 0, NULL));

    fixture->Random = 2222;
    info = Info(fixture, 1);
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(1, ACK, 2222);
    reply.IpDestination = g_offered;
    reply.Router = g_unspecified;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, BOUND_LINE "10.0.2.15/24, router none, lease 100 seconds\n") == 1);
    CHECK(CountText(text, ROUTER_LINE) == 1);
    Stop(fixture);
    free(text);
}

#define NO_OFFER_LINE "[DEBUG] NET-DHCP: device 1 port 0 has no offer after "

// The fourth DISCOVER without an offer is logged, and after that at most one
// line in five minutes. A lease starts the count again.
static void
TestNoOfferLogLines(void)
{
    Fixture_t*   fixture = Start();
    Reply_t      reply = MakeReply(1, OFFER, 1000);
    char*        text = malloc(MAX_LOG);
    LogCapture_t capture;
    uint32_t     seconds;

    CHECK(text != NULL);
    capture = StartLogCapture();
    RunToDiscover(fixture, 1);
    // The random value makes the retransmissions follow after 4, 8 and 16
    // seconds, without a random part.
    Advance(fixture, 4 * SECOND);
    Advance(fixture, 8 * SECOND);
    CHECK(Stats(fixture).DiscoversSent == 3);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, NO_OFFER_LINE) == 0);

    capture = StartLogCapture();
    Advance(fixture, 16 * SECOND);
    CHECK(Stats(fixture).DiscoversSent == 4);
    StopLogCapture(&capture, text);
    CHECK(CountText(text, NO_OFFER_LINE "4 DISCOVER messages\n") == 1);

    capture = StartLogCapture();
    for (seconds = 0; seconds < 299; seconds++) {
        Advance(fixture, SECOND);
    }
    StopLogCapture(&capture, text);
    CHECK(CountText(text, NO_OFFER_LINE) == 0);

    // Lines come with a DISCOVER, and those are 64 seconds apart by now.
    capture = StartLogCapture();
    for (seconds = 0; seconds < 65; seconds++) {
        Advance(fixture, SECOND);
    }
    StopLogCapture(&capture, text);
    CHECK(CountText(text, NO_OFFER_LINE) == 1);

    RunToBound(fixture, 1, &reply);
    capture = StartLogCapture();
    Advance(fixture, 100 * SECOND);
    CHECK(Info(fixture, 1).State != NET_DHCP_STATE_BOUND);
    for (seconds = 0; seconds < 60; seconds++) {
        ClearSent(fixture);
        Advance(fixture, SECOND);
    }
    StopLogCapture(&capture, text);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
    CHECK(CountText(text, NO_OFFER_LINE "4 DISCOVER messages\n") == 1);

    // Two checks without an answer, each followed by DISCOVERs without an
    // offer. In between a server extends the lease that was kept, so the
    // second time is logged as well.
    reply.Lease = 1000;
    RunToBound(fixture, 1, &reply);
    capture = StartLogCapture();
    for (seconds = 0; seconds < 2; seconds++) {
        RunToLinkCheck(fixture, 1, 1000);
        Advance(fixture, 4 * SECOND);
        Advance(fixture, 8 * SECOND);
        Advance(fixture, 4 * SECOND);
        Advance(fixture, 8 * SECOND);
        Advance(fixture, 16 * SECOND);
        CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
        RunToBound(fixture, 1, &reply);
    }
    StopLogCapture(&capture, text);
    CHECK(CountText(text, NO_OFFER_LINE "4 DISCOVER messages\n") == 2);
    CHECK(CountText(text, BOUND_LINE) == 0);
    Stop(fixture);
    free(text);
}

int
main(void)
{
    TestCreateChecks();
    TestDiscoverOfferAndAck();
    TestRenewRebindAndReplace();
    TestLeaseLoss();
    TestLinkCheck();
    TestLinkDownForgetsNeighbors();
    TestOversizedAndUnicastOffer();
    TestLinkDriverReplacementAndRemoval();
    TestTwoInterfacesAndRollbacks();
    TestPortInUseAndShutdown();
    TestLeaseLogLines();
    TestLinkCheckLogLines();
    TestIgnoredRouterLogLine();
    TestNoOfferLogLines();
    printf("dhcp_test: ok\n");
    return 0;
}
