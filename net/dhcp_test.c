/**
 * Host tests for the DHCP client (dhcp/dhcp.h). The tests build the whole
 * stack with ARP, IPv4, ICMP, UDP and the client, on adapters of a model that
 * records every frame the stack sends. The test plays the DHCP server with
 * frames it writes itself, and sets the clock and the random numbers, so
 * every delay is known.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core_access.h"
#include "runtime/protocols.h"

#define SECOND      1000000000ULL
#define MILLISECOND 1000000ULL

// Two adapters, each on port 0 of its own device. Device 1 is the first
// interface, which most tests use. An adapter instance is never repeated, so
// the first adapter of a device has the instance of the device number, and a
// replacement adds DEVICES to it.
#define DEVICES  2
#define PORT     0

#define MAX_FRAME   1600
#define RX_BUFFERS  16
#define SENT_FRAMES 64

// The sizes of the headers in a frame from or to the stack.
#define ETHERNET_SIZE 14
#define IPV4_SIZE     20
#define UDP_SIZE      8
#define UDP_START     (ETHERNET_SIZE + IPV4_SIZE)
#define BOOTP_START   (UDP_START + UDP_SIZE)

// The fields of a BOOTP message, and the start of its options.
#define BOOTP_OP      0
#define BOOTP_HTYPE   1
#define BOOTP_HLEN    2
#define BOOTP_HOPS    3
#define BOOTP_XID     4
#define BOOTP_SECS    8
#define BOOTP_FLAGS   10
#define BOOTP_CIADDR  12
#define BOOTP_YIADDR  16
#define BOOTP_CHADDR  28
#define BOOTP_COOKIE  236
#define BOOTP_OPTIONS 240
#define BOOTP_SIZE    300

// Message types of option 53.
#define DISCOVER 1
#define OFFER    2
#define REQUEST  3
#define ACK      5
#define NAK      6

// The time to live of the datagrams of UDP, as protocols.c sets it.
#define UDP_HOP_LIMIT 64

static const uint8_t g_broadcastLink[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t g_serverLink[6] = { 2, 0, 0, 0, 0, 0x20 };
static const uint8_t g_routerLink[6] = { 2, 0, 0, 0, 0, 0x21 };
static const uint8_t g_broadcast[4] = { 255, 255, 255, 255 };
static const uint8_t g_unspecified[4] = { 0, 0, 0, 0 };
static const uint8_t g_server[4] = { 10, 0, 2, 2 };
static const uint8_t g_otherServer[4] = { 10, 0, 2, 3 };
static const uint8_t g_router[4] = { 10, 0, 2, 1 };
static const uint8_t g_offered[4] = { 10, 0, 2, 15 };
static const uint8_t g_mask[4] = { 255, 255, 255, 0 };
static const uint8_t g_cookie[4] = { 99, 130, 83, 99 };
static const uint8_t g_parameters[] = { 1, 3, 6, 51, 54, 58, 59 };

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
    uint64_t             Now;
    // The value every call of the random source returns.
    uint32_t             Random;
    NetInterfaceRef_t    Interfaces[DEVICES];
    // The adapter instance that each device has now.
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
 * The adapter model.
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

// Runs the stack until it is idle, and reports every frame the adapter model
// took as sent, so no datagram waits for its transmit result.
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

// Moves the clock on and runs the stack.
static void
Advance(Fixture_t* fixture, uint64_t nanoseconds)
{
    fixture->Now += nanoseconds;
    Drain(fixture);
}

// Forgets the frames that were recorded so far.
static void
ClearSent(Fixture_t* fixture)
{
    Drain(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;
}

// Delivers one frame on an adapter and runs the stack.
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

// The link address of the adapter of a device.
static const uint8_t*
LinkOf(uuid_t device)
{
    static uint8_t links[DEVICES][6] = { { 2, 0, 0, 0, 0, 1 }, { 2, 0, 0, 0, 0, 2 } };

    CHECK(device >= 1 && device <= DEVICES);
    return links[device - 1];
}

// Creates the stack with the protocols of production and a DHCP client whose
// random numbers the test sets. No adapter is there yet.
static Fixture_t*
Start(void)
{
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    NetCoreConfig_t     config = {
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
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetDhcpAdd(&services, fixture->Modules.Udp, &fixture->Modules.Dhcp));
    return fixture;
}

// Shuts the stack down and checks that nothing is left behind.
static void
Stop(Fixture_t* fixture)
{
    Drain(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(BuffersInFlight(fixture) == 0);
    CHECK(NetOutputIsIdle(NetCoreGetOutput(fixture->Core)));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// Reports the carrier of the adapter of a device.
static void
SetLink(Fixture_t* fixture, uuid_t device, bool up)
{
    struct ctt_netadapter_link link = {
        .status = up ? CTT_NETADAPTER_LINK_STATUS_UP : CTT_NETADAPTER_LINK_STATUS_DOWN
    };

    NetTestOnLink(NetCoreGetBridge(fixture->Core), device, PORT, fixture->Instances[device - 1], &link);
    Drain(fixture);
}

// Reports a running adapter on a device, which adds its interface, and then
// its carrier unless link is false.
static void
AttachAdapter(Fixture_t* fixture, uuid_t device, bool link)
{
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };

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

static NetDhcpInterfaceInfo_t
Info(Fixture_t* fixture, uuid_t device)
{
    NetDhcpInterfaceInfo_t info;

    CHECK_OK(NetDhcpGetInterface(fixture->Modules.Dhcp, &fixture->Interfaces[device - 1], &info));
    return info;
}

static NetDhcpStats_t
Stats(Fixture_t* fixture)
{
    NetDhcpStats_t stats;

    NetDhcpGetStats(fixture->Modules.Dhcp, &stats);
    return stats;
}

/**
 * Bytes. The tests build and check frames with code of their own, so a
 * mistake in the production code is not repeated here.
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

static uint32_t
ReadBe32(const uint8_t* bytes)
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | bytes[3];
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

// The UDP checksum of a segment as a sender stores it.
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

/**
 * The frames of the server.
 */

// One reply of the server. Reply() fills in an OFFER or ACK as a server that
// follows RFC 2131 sends it, and a test changes what it needs.
typedef struct Reply {
    uint8_t        Op;
    uint8_t        Type;
    uint32_t       Xid;
    uint8_t        YourAddress[4];
    uint8_t        LinkAddress[6];
    bool           BadCookie;
    // NULL leaves the option out.
    const uint8_t* Server;
    const uint8_t* Mask;
    const uint8_t* Router;
    uint32_t       DnsCount;
    uint8_t        Dns[4][4];
    // Zero leaves the option out.
    uint32_t       Lease;
    uint32_t       Renew;
    uint32_t       Rebind;
    // Bytes that go right before the end option, and whether the end option
    // is left out.
    const uint8_t* Extra;
    uint32_t       ExtraLength;
    bool           NoEnd;
    // Where the frame goes, and from which port.
    const uint8_t* SourceAddress;
    const uint8_t* IpDestination;
    uint16_t       SourcePort;
} Reply_t;

// The transaction ID the client uses, which is the random number the test
// set when the exchange began.
static Reply_t
MakeReply(Fixture_t* fixture, uuid_t device, uint8_t type, uint32_t xid)
{
    Reply_t reply;

    memset(&reply, 0, sizeof(reply));
    reply.Op = 2;
    reply.Type = type;
    reply.Xid = xid;
    memcpy(reply.YourAddress, g_offered, 4);
    reply.YourAddress[3] = (uint8_t)(reply.YourAddress[3] + device - 1);
    memcpy(reply.LinkAddress, LinkOf(device), 6);
    reply.Server = g_server;
    reply.Mask = g_mask;
    reply.Router = g_router;
    reply.DnsCount = 4;
    memcpy(reply.Dns[0], (uint8_t[4]) { 10, 0, 2, 3 }, 4);
    memcpy(reply.Dns[1], (uint8_t[4]) { 10, 0, 2, 4 }, 4);
    memcpy(reply.Dns[2], (uint8_t[4]) { 10, 0, 2, 5 }, 4);
    memcpy(reply.Dns[3], (uint8_t[4]) { 10, 0, 2, 6 }, 4);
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

// Writes the frame of a reply and returns its length. The datagram is
// addressed to port 68 and has a right UDP checksum.
static uint32_t
MakeReplyFrame(uint8_t* frame, uuid_t device, const Reply_t* reply)
{
    uint8_t* ip = &frame[ETHERNET_SIZE];
    uint8_t* udp = &frame[UDP_START];
    uint8_t* bootp = &frame[BOOTP_START];
    uint32_t position = BOOTP_OPTIONS;
    uint8_t  value[16];
    uint32_t length;
    uint32_t i;

    memset(frame, 0, MAX_FRAME);
    memcpy(&frame[0], memcmp(reply->IpDestination, g_broadcast, 4) == 0 ? g_broadcastLink : LinkOf(device), 6);
    memcpy(&frame[6], g_serverLink, 6);
    WriteBe16(&frame[12], 0x0800);

    bootp[BOOTP_OP] = reply->Op;
    bootp[BOOTP_HTYPE] = 1;
    bootp[BOOTP_HLEN] = 6;
    WriteBe32(&bootp[BOOTP_XID], reply->Xid);
    memcpy(&bootp[BOOTP_YIADDR], reply->YourAddress, 4);
    memcpy(&bootp[BOOTP_CHADDR], reply->LinkAddress, 6);
    memcpy(&bootp[BOOTP_COOKIE], g_cookie, 4);
    if (reply->BadCookie) {
        bootp[BOOTP_COOKIE + 3]++;
    }
    if (reply->Type != 0) {
        PutOption(bootp, &position, 53, &reply->Type, 1);
    }
    if (reply->Server != NULL) {
        PutOption(bootp, &position, 54, reply->Server, 4);
    }
    // A pad option between two options is skipped.
    bootp[position++] = 0;
    if (reply->Mask != NULL) {
        PutOption(bootp, &position, 1, reply->Mask, 4);
    }
    if (reply->Router != NULL) {
        PutOption(bootp, &position, 3, reply->Router, 4);
    }
    if (reply->DnsCount != 0) {
        bootp[position++] = 6;
        bootp[position++] = (uint8_t)(4 * reply->DnsCount);
        for (i = 0; i < reply->DnsCount; i++) {
            memcpy(&bootp[position], reply->Dns[i], 4);
            position += 4;
        }
    }
    if (reply->Lease != 0) {
        WriteBe32(value, reply->Lease);
        PutOption(bootp, &position, 51, value, 4);
    }
    if (reply->Renew != 0) {
        WriteBe32(value, reply->Renew);
        PutOption(bootp, &position, 58, value, 4);
    }
    if (reply->Rebind != 0) {
        WriteBe32(value, reply->Rebind);
        PutOption(bootp, &position, 59, value, 4);
    }
    // An option the client does not use is skipped.
    PutOption(bootp, &position, 15, (const uint8_t*)"lan", 3);
    if (reply->Extra != NULL) {
        memcpy(&bootp[position], reply->Extra, reply->ExtraLength);
        position += reply->ExtraLength;
    }
    if (!reply->NoEnd) {
        bootp[position++] = 255;
    }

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

// Answers the ARP request of the stack for an address with a link address.
static void
AnswerArp(Fixture_t* fixture, uuid_t device, const uint8_t* address, const uint8_t* link)
{
    uint8_t  frame[60] = { 0 };
    uint8_t* arp = &frame[ETHERNET_SIZE];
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

// Answers the ARP request for the server if the last frame the stack sent
// is one, so a REQUEST that waits for it goes out.
static void
AnswerServerArp(Fixture_t* fixture, uuid_t device)
{
    if (fixture->SentCount != 0 && ReadBe16(&fixture->Sent[fixture->SentCount - 1].Bytes[12]) == 0x0806) {
        AnswerArp(fixture, device, g_server, g_serverLink);
    }
}

/**
 * The frames of the client.
 */

// Fills in the checksum that a sent frame asks for, the way an adapter does.
static void
FillChecksum(SentFrame_t* sent)
{
    uint16_t sum;

    CHECK(sent->Checksum.Start == UDP_START && sent->Checksum.Offset == 6 && sent->Checksum.Udp);
    sum = (uint16_t)~AddWords(0, &sent->Bytes[UDP_START], sent->Length - UDP_START);
    WriteBe16(&sent->Bytes[UDP_START + 6], sum == 0 ? 0xFFFF : sum);
}

// Checks the Ethernet, IPv4 and UDP headers of a DHCP message the client
// sent, and returns the BOOTP message in it.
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

// Finds an option of a message the client sent. Returns its value, or NULL.
static const uint8_t*
FindOption(const uint8_t* bootp, uint8_t code, uint8_t* sizeOut)
{
    uint32_t position = BOOTP_OPTIONS;

    while (position < BOOTP_SIZE && bootp[position] != 255) {
        if (bootp[position] == 0) {
            position++;
            continue;
        }
        if (bootp[position] == code) {
            *sizeOut = bootp[position + 1];
            return &bootp[position + 2];
        }
        position += 2 + bootp[position + 1];
    }
    return NULL;
}

// Checks the BOOTP fields of a message the client sent, its message type, and
// that the rest of the 300 bytes after the end option are zero. ciaddr is
// NULL for 0.0.0.0.
static void
CheckMessage(const uint8_t* bootp, uuid_t device, uint8_t type, uint32_t xid, bool broadcastFlag,
             const uint8_t* ciaddr)
{
    const uint8_t* value;
    uint8_t        size;
    uint32_t       end;
    uint32_t       i;

    CHECK(bootp[BOOTP_OP] == 1 && bootp[BOOTP_HTYPE] == 1 && bootp[BOOTP_HLEN] == 6 && bootp[BOOTP_HOPS] == 0);
    CHECK(ReadBe32(&bootp[BOOTP_XID]) == xid);
    CHECK(ReadBe16(&bootp[BOOTP_FLAGS]) == (broadcastFlag ? 0x8000 : 0));
    CHECK(memcmp(&bootp[BOOTP_CIADDR], ciaddr != NULL ? ciaddr : g_unspecified, 4) == 0);
    // yiaddr, siaddr and giaddr are zero.
    for (i = BOOTP_YIADDR; i < BOOTP_CHADDR; i++) {
        CHECK(bootp[i] == 0);
    }
    CHECK(memcmp(&bootp[BOOTP_CHADDR], LinkOf(device), 6) == 0);
    // The rest of chaddr, sname and file are zero.
    for (i = BOOTP_CHADDR + 6; i < BOOTP_COOKIE; i++) {
        CHECK(bootp[i] == 0);
    }
    CHECK(memcmp(&bootp[BOOTP_COOKIE], g_cookie, 4) == 0);

    value = FindOption(bootp, 53, &size);
    CHECK(value != NULL && size == 1 && value[0] == type);
    value = FindOption(bootp, 55, &size);
    CHECK(value != NULL && size == sizeof(g_parameters) && memcmp(value, g_parameters, size) == 0);

    for (end = BOOTP_OPTIONS; end < BOOTP_SIZE && bootp[end] != 255; end += 2 + bootp[end + 1]) {
    }
    CHECK(end < BOOTP_SIZE);
    for (i = end + 1; i < BOOTP_SIZE; i++) {
        CHECK(bootp[i] == 0);
    }
}

// Checks a DISCOVER: broadcast from 0.0.0.0 with the BROADCAST flag, without
// a requested address or server.
static void
CheckDiscover(SentFrame_t* sent, uuid_t device, uint32_t xid)
{
    const uint8_t* bootp = CheckClientFrame(sent, device, g_broadcastLink, g_unspecified, g_broadcast);
    uint8_t        size;

    CheckMessage(bootp, device, DISCOVER, xid, true, NULL);
    CHECK(FindOption(bootp, 50, &size) == NULL && FindOption(bootp, 54, &size) == NULL);
}

// Checks the REQUEST of REQUESTING: like a DISCOVER, with the offered address
// and the server that offered it.
static void
CheckSelectingRequest(SentFrame_t* sent, uuid_t device, uint32_t xid, const uint8_t* offered,
                      const uint8_t* server)
{
    const uint8_t* bootp = CheckClientFrame(sent, device, g_broadcastLink, g_unspecified, g_broadcast);
    const uint8_t* value;
    uint8_t        size;

    CheckMessage(bootp, device, REQUEST, xid, true, NULL);
    value = FindOption(bootp, 50, &size);
    CHECK(value != NULL && size == 4 && memcmp(value, offered, 4) == 0);
    value = FindOption(bootp, 54, &size);
    CHECK(value != NULL && size == 4 && memcmp(value, server, 4) == 0);
}

// Checks a REQUEST of RENEWING or REBINDING: from the leased address, with it
// in ciaddr, without the flag, a requested address or a server.
static void
CheckLeaseRequest(SentFrame_t* sent, uuid_t device, uint32_t xid, const uint8_t* linkDestination,
                  const uint8_t* address, const uint8_t* destination)
{
    const uint8_t* bootp = CheckClientFrame(sent, device, linkDestination, address, destination);
    uint8_t        size;

    CheckMessage(bootp, device, REQUEST, xid, false, address);
    CHECK(FindOption(bootp, 50, &size) == NULL && FindOption(bootp, 54, &size) == NULL);
}

// Returns the secs field of a message the client sent.
static uint16_t
SecondsOf(const SentFrame_t* sent)
{
    return ReadBe16(&sent->Bytes[BOOTP_START + BOOTP_SECS]);
}

/**
 * Steps that many tests share.
 */

// Brings up device 1 with its link and runs to the first DISCOVER. With the
// random number 1000 the start delay is one second and the retransmissions
// have no jitter.
static void
RunToDiscover(Fixture_t* fixture, uuid_t device)
{
    AttachAdapter(fixture, device, true);
    Advance(fixture, SECOND);
    CHECK(Info(fixture, device).State == NET_DHCP_STATE_SELECTING);
}

// Runs from SELECTING to BOUND with the reply of the server, and clears the
// recorded frames.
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
    // Adding the same route again is refused when it is there. The copy that
    // was added for the check is removed again.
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
 * Tests.
 */

static void
TestAddChecks(void)
{
    Fixture_t*           fixture = Start();
    NetModuleServices_t  services;
    NetModuleServices_t  badServices;
    NetDhcp_t*           dhcp;
    NetProtocolModules_t modules;

    NetCoreGetServices(fixture->Core, &services);
    CHECK(NetInterfaceTableGetCapacity(NULL) == 0);
    CHECK(NetInterfaceTableGetCapacity(services.Interfaces) == DEVICES);
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpAdd(NULL, fixture->Modules.Udp, &dhcp));
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpAdd(&services, NULL, &dhcp));
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpAdd(&services, fixture->Modules.Udp, NULL));
    badServices = services;
    badServices.Interfaces = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpAdd(&badServices, fixture->Modules.Udp, &dhcp));
    badServices = services;
    badServices.Random = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetDhcpAdd(&badServices, fixture->Modules.Udp, &dhcp));

    memset(&modules, 0, sizeof(modules));
    CHECK_STATUS(OS_EINVALPARAMS, NetProtocolsAddDhcp(fixture->Core, &modules));
    CHECK_STATUS(OS_EINVALPARAMS, NetProtocolsAddDhcp(NULL, &fixture->Modules));

    // NetProtocolsAddDhcp adds a client using the stack services. No interface
    // exists, so the second client never acts.
    modules = fixture->Modules;
    modules.Dhcp = NULL;
    CHECK_OK(NetProtocolsAddDhcp(fixture->Core, &modules));
    CHECK(modules.Dhcp != NULL && modules.Dhcp != fixture->Modules.Dhcp);
    Stop(fixture);
}

// A new Ethernet interface is set up and gets the route of the limited
// broadcast, and waits for its link. After the link came up and the start
// delay passed, the client sends a DISCOVER, whose every byte is checked.
static void
TestDiscover(void)
{
    Fixture_t*     fixture = Start();
    NetInterface_t entry;
    NetDhcpStats_t stats;

    // The start delay is the random number modulo 1001, in milliseconds.
    fixture->Random = 500;
    AttachAdapter(fixture, 1, false);
    CHECK_OK(NetInterfaceTableGet(NetCoreGetInterfaces(fixture->Core), &fixture->Interfaces[0], &entry));
    CHECK(entry.AdminUp);
    CHECK(HasRoute(fixture, 1, g_broadcast, 32, NULL));
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT);

    // Without the link nothing is sent.
    Advance(fixture, 10 * SECOND);
    CHECK(fixture->SentCount == 0);

    SetLink(fixture, 1, true);
    Advance(fixture, 499 * MILLISECOND);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckDiscover(&fixture->Sent[0], 1, 500);
    CHECK(SecondsOf(&fixture->Sent[0]) == 0);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);

    stats = Stats(fixture);
    CHECK(stats.DiscoversSent == 1 && stats.RequestsSent == 0 && stats.SendsRefused == 0 && stats.SendsFailed == 0);
    Stop(fixture);
}

// DISCOVER goes out again after 4, 8, 16, 32 and then 64 seconds, with the
// same transaction ID and a growing secs field. The random number moves each
// delay by -1 to +1 seconds.
static void
TestRetransmissions(void)
{
    static const uint64_t delays[] = { 4, 8, 16, 32, 64, 64 };
    Fixture_t*            fixture = Start();
    uint32_t              seconds = 0;
    uint32_t              i;

    RunToDiscover(fixture, 1);
    for (i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
        Advance(fixture, delays[i] * SECOND - 1);
        CHECK(fixture->SentCount == i + 1);
        Advance(fixture, 1);
        CHECK(fixture->SentCount == i + 2);
        seconds += (uint32_t)delays[i];
        CheckDiscover(&fixture->Sent[i + 1], 1, 1000);
        CHECK(SecondsOf(&fixture->Sent[i + 1]) == seconds);
    }
    Stop(fixture);

    // The random number 0 takes a second off, and 2000 adds one.
    fixture = Start();
    fixture->Random = 0;
    AttachAdapter(fixture, 1, true);
    CHECK(fixture->SentCount == 1);
    CheckDiscover(&fixture->Sent[0], 1, 0);
    Advance(fixture, 3 * SECOND - 1);
    CHECK(fixture->SentCount == 1);
    // The delay after the second DISCOVER is drawn when it is sent.
    fixture->Random = 2000;
    Advance(fixture, 1);
    CHECK(fixture->SentCount == 2);
    CheckDiscover(&fixture->Sent[1], 1, 0);
    Advance(fixture, 9 * SECOND - 1);
    CHECK(fixture->SentCount == 2);
    Advance(fixture, 1);
    CHECK(fixture->SentCount == 3);
    Stop(fixture);
}

// An OFFER is answered with a REQUEST for it, and the ACK applies the lease:
// the address with its prefix and lifetimes, the route to the subnet, the
// default route through the router and three of the DNS servers. The address
// answers ARP afterwards.
static void
TestOfferAndAck(void)
{
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(fixture, 1, OFFER, 1000);
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      entry;
    NetRouteResult_t       result;
    NetAddress_t           far = V4((uint8_t[4]) { 192, 0, 2, 7 });
    NetAddress_t           offered = V4(g_offered);
    uint64_t               requestTime;
    uint8_t                frame[60] = { 0 };

    RunToDiscover(fixture, 1);
    Advance(fixture, 2 * SECOND);
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REQUESTING);
    CHECK(fixture->SentCount == 2);
    CheckSelectingRequest(&fixture->Sent[1], 1, 1000, g_offered, g_server);
    CHECK(SecondsOf(&fixture->Sent[1]) == 2);
    requestTime = fixture->Now;
    CHECK(!HasAddress(fixture, g_offered, &entry));

    Advance(fixture, SECOND);
    reply.Type = ACK;
    SendReply(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(info.State == NET_DHCP_STATE_BOUND);
    CHECK(NetAddressEquals(&info.Lease.Address, &offered));
    CHECK(info.Lease.PrefixLength == 24);
    CHECK(memcmp(info.Lease.Server.Bytes, g_server, 4) == 0 && memcmp(info.Lease.Router.Bytes, g_router, 4) == 0);
    CHECK(info.Lease.DnsServerCount == 3 && info.Lease.DnsServers[2].Bytes[3] == 5);
    // The lease counts from the REQUEST, with T1 and T2 at half and seven
    // eighths of it.
    CHECK(info.Lease.RenewAt == requestTime + 50 * SECOND);
    CHECK(info.Lease.RebindAt == requestTime + 87 * SECOND);
    CHECK(info.Lease.ExpiresAt == requestTime + 100 * SECOND);

    CHECK(HasAddress(fixture, g_offered, &entry));
    CHECK(entry.Value.PrefixLength == 24 && entry.Value.State == NET_ADDRESS_PREFERRED);
    CHECK(entry.Value.PreferredUntil == info.Lease.ExpiresAt && entry.Value.ValidUntil == info.Lease.ExpiresAt);
    CHECK(NetInterfaceRefEquals(&entry.Value.Interface, &fixture->Interfaces[0]));
    CHECK(HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 2, 0 }, 24, NULL));
    CHECK(HasRoute(fixture, 1, g_unspecified, 0, g_router));
    CHECK_OK(NetRouteTableLookup(NetCoreGetRoutes(fixture->Core), &far, &result));
    CHECK(result.HasNextHop && memcmp(result.NextHop.Bytes, g_router, 4) == 0);

    // The address answers ARP.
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

    // A host off the link reaches the address through the router, and the
    // echo reply goes back through the default route: ARP for the router,
    // then the reply to its link address.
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
    CHECK(memcmp(&fixture->Sent[0].Bytes[38], g_router, 4) == 0);
    AnswerArp(fixture, 1, g_router, g_routerLink);
    CHECK(fixture->SentCount == 2 && memcmp(&fixture->Sent[1].Bytes[0], g_routerLink, 6) == 0);
    CHECK(fixture->Sent[1].Bytes[ETHERNET_SIZE + 9] == 1 && fixture->Sent[1].Bytes[ETHERNET_SIZE + IPV4_SIZE] == 0);
    CHECK(memcmp(&fixture->Sent[1].Bytes[ETHERNET_SIZE + 16], far.Bytes, 4) == 0);

    CHECK(Stats(fixture).LeasesApplied == 1 && Stats(fixture).Accepted == 2);
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
}

// Replies that are not for the client, are broken or do not fit the state
// are dropped and counted, and the state stays.
static void
TestIgnoredReplies(void)
{
    static const uint8_t overrun[] = { 51, 8, 0, 0 };
    static const uint8_t wrongSize[] = { 53, 2, OFFER, 0 };
    static const uint8_t noType[] = { 53, 1, 9 };
    Fixture_t*           fixture = Start();
    Reply_t              reply;
    NetDhcpStats_t       stats;
    NetIpv4Stats_t       ipv4;
    uint8_t              frame[MAX_FRAME];
    uint32_t             length;

    RunToDiscover(fixture, 1);

    // Not ours: transaction ID, link address, source port.
    reply = MakeReply(fixture, 1, OFFER, 1001);
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, OFFER, 1000);
    reply.LinkAddress[5] ^= 0xFF;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, OFFER, 1000);
    reply.SourcePort = 1067;
    SendReply(fixture, 1, &reply);
    stats = Stats(fixture);
    CHECK(stats.Dropped[NET_DHCP_DROP_NOT_OURS] == 3);

    // Malformed: op, cookie, no type, an unknown type, a type of two bytes,
    // an option that runs past the end, no end option, and a message too
    // short to hold the options.
    reply = MakeReply(fixture, 1, OFFER, 1000);
    reply.Op = 1;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, OFFER, 1000);
    reply.BadCookie = true;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, 0, 1000);
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, 0, 1000);
    reply.Extra = noType;
    reply.ExtraLength = sizeof(noType);
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, 0, 1000);
    reply.Extra = wrongSize;
    reply.ExtraLength = sizeof(wrongSize);
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, OFFER, 1000);
    reply.Extra = overrun;
    reply.ExtraLength = sizeof(overrun);
    reply.NoEnd = true;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, OFFER, 1000);
    reply.NoEnd = true;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, OFFER, 1000);
    length = MakeReplyFrame(frame, 1, &reply);
    // Cut the datagram to the fixed fields and the cookie, with right lengths
    // and checksums.
    {
        uint8_t* ip = &frame[ETHERNET_SIZE];
        uint8_t* udp = &frame[UDP_START];

        length = BOOTP_START + BOOTP_OPTIONS;
        WriteBe16(&udp[4], UDP_SIZE + BOOTP_OPTIONS);
        WriteBe16(&udp[6], UdpChecksum(g_server, g_broadcast, udp, UDP_SIZE + BOOTP_OPTIONS));
        WriteBe16(&ip[2], IPV4_SIZE + UDP_SIZE + BOOTP_OPTIONS);
        ip[10] = ip[11] = 0;
        WriteBe16(&ip[10], (uint16_t)~AddWords(0, ip, IPV4_SIZE));
    }
    Offer(fixture, 1, frame, length);
    stats = Stats(fixture);
    CHECK(stats.Dropped[NET_DHCP_DROP_MALFORMED] == 8);

    // Unexpected in SELECTING: an ACK and a NAK.
    reply = MakeReply(fixture, 1, ACK, 1000);
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, NAK, 1000);
    SendReply(fixture, 1, &reply);
    // Unusable offers: no server, and an address that is not a host's.
    reply = MakeReply(fixture, 1, OFFER, 1000);
    reply.Server = NULL;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, OFFER, 1000);
    memcpy(reply.YourAddress, g_unspecified, 4);
    SendReply(fixture, 1, &reply);
    stats = Stats(fixture);
    CHECK(stats.Dropped[NET_DHCP_DROP_UNEXPECTED] == 2 && stats.Dropped[NET_DHCP_DROP_UNUSABLE] == 2);

    // An OFFER sent to the offered address, which is not assigned yet, never
    // reaches the client.
    reply = MakeReply(fixture, 1, OFFER, 1000);
    reply.IpDestination = g_offered;
    SendReply(fixture, 1, &reply);
    NetIpv4GetStats(fixture->Modules.Ipv4, &ipv4);
    CHECK(ipv4.Dropped[NET_IPV4_DROP_NOT_LOCAL] == 1);

    stats = Stats(fixture);
    CHECK(stats.Received == 15 && stats.Accepted == 0);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING && fixture->SentCount == 1);

    // In REQUESTING: an ACK from another server, an OFFER, an ACK without a
    // lease time, with T1 after T2, with a mask that is not a prefix, and with
    // an all-zero mask (with and without a router).
    reply = MakeReply(fixture, 1, OFFER, 1000);
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REQUESTING);
    reply = MakeReply(fixture, 1, ACK, 1000);
    reply.Server = g_otherServer;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, OFFER, 1000);
    SendReply(fixture, 1, &reply);
    stats = Stats(fixture);
    CHECK(stats.Dropped[NET_DHCP_DROP_UNEXPECTED] == 4);
    reply = MakeReply(fixture, 1, ACK, 1000);
    reply.Lease = 0;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, ACK, 1000);
    reply.Renew = 60;
    reply.Rebind = 50;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, ACK, 1000);
    reply.Rebind = 101;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, ACK, 1000);
    reply.Mask = (const uint8_t[4]) { 255, 0, 255, 0 };
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, ACK, 1000);
    reply.Mask = g_unspecified;
    SendReply(fixture, 1, &reply);
    reply = MakeReply(fixture, 1, ACK, 1000);
    reply.Mask = g_unspecified;
    reply.Router = NULL;
    SendReply(fixture, 1, &reply);
    stats = Stats(fixture);
    CHECK(stats.Dropped[NET_DHCP_DROP_UNUSABLE] == 8);
    CHECK(stats.ConfigurationFailures == 0 && stats.LeasesApplied == 0);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REQUESTING && fixture->SentCount == 2);
    {
        NetAddressEntry_t entry;

        CHECK(!HasAddress(fixture, g_offered, &entry));
        CHECK(!HasRoute(fixture, 1, g_unspecified, 0, NULL));
        CHECK(!HasRoute(fixture, 1, g_unspecified, 0, g_router));
    }
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
}

// REQUESTING sends four REQUESTs, after 4, 8 and 16 seconds, and starts over
// with a new DISCOVER and a new transaction ID when no answer came 32
// seconds after the last one. A NAK starts over at once.
static void
TestRequestingGivesUp(void)
{
    Fixture_t* fixture = Start();
    Reply_t    reply = MakeReply(fixture, 1, OFFER, 1000);

    RunToDiscover(fixture, 1);
    SendReply(fixture, 1, &reply);
    Advance(fixture, 4 * SECOND);
    Advance(fixture, 8 * SECOND);
    Advance(fixture, 16 * SECOND);
    CHECK(fixture->SentCount == 5);
    CheckSelectingRequest(&fixture->Sent[4], 1, 1000, g_offered, g_server);
    fixture->Random = 1234;
    Advance(fixture, 32 * SECOND - 1);
    CHECK(fixture->SentCount == 5);
    Advance(fixture, 1);
    CHECK(fixture->SentCount == 6 && Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
    CheckDiscover(&fixture->Sent[5], 1, 1234);

    // A NAK for the next offer.
    reply = MakeReply(fixture, 1, OFFER, 1234);
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REQUESTING);
    fixture->Random = 77;
    reply.Type = NAK;
    reply.Lease = 0;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING && fixture->SentCount == 8);
    CheckDiscover(&fixture->Sent[7], 1, 77);
    CHECK(Stats(fixture).NaksReceived == 1);
    Stop(fixture);
}

// At T1 the client asks the server of the lease directly, from the leased
// address. Half the time to T2 is less than a minute, so it waits for T2 and
// then asks every server. An ACK extends the lease without touching the
// address entry.
static void
TestRenewAndRebind(void)
{
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(fixture, 1, OFFER, 1000);
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      before;
    NetAddressEntry_t      after;
    uint64_t               rebindTime;

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(HasAddress(fixture, g_offered, &before));

    // T1: ARP for the server, then the REQUEST to it.
    fixture->Random = 2222;
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_RENEWING);
    CHECK(fixture->SentCount == 1 && ReadBe16(&fixture->Sent[0].Bytes[12]) == 0x0806);
    AnswerArp(fixture, 1, g_server, g_serverLink);
    CHECK(fixture->SentCount == 2);
    CheckLeaseRequest(&fixture->Sent[1], 1, 2222, g_serverLink, g_offered, g_server);

    // Nothing more until T2, then a broadcast from the leased address.
    fixture->Random = 3333;
    Advance(fixture, info.Lease.RebindAt - fixture->Now - 1);
    CHECK(fixture->SentCount == 2);
    Advance(fixture, 1);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REBINDING && fixture->SentCount == 3);
    CheckLeaseRequest(&fixture->Sent[2], 1, 3333, g_broadcastLink, g_offered, g_broadcast);
    rebindTime = fixture->Now;

    // A server answers a second later.
    Advance(fixture, SECOND);
    reply = MakeReply(fixture, 1, ACK, 3333);
    reply.Lease = 200;
    SendReply(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(info.State == NET_DHCP_STATE_BOUND && info.Lease.ExpiresAt == rebindTime + 200 * SECOND);
    CHECK(HasAddress(fixture, g_offered, &after));
    CHECK(after.Self.Slot == before.Self.Slot && after.Self.Generation == before.Self.Generation);
    CHECK(after.Value.ValidUntil == info.Lease.ExpiresAt);
    CHECK(Stats(fixture).LeasesApplied == 2);

    // A renewal answered by a unicast ACK to the leased address.
    fixture->Random = 4444;
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_RENEWING);
    reply = MakeReply(fixture, 1, ACK, 4444);
    reply.IpDestination = g_offered;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND);
    Stop(fixture);
}

// A lease that runs out takes its address and routes with it, and the client
// starts over at once. So does a NAK in RENEWING.
static void
TestLeaseEnds(void)
{
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(fixture, 1, OFFER, 1000);
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      entry;

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    fixture->Random = 5555;
    Advance(fixture, info.Lease.ExpiresAt - fixture->Now - 1);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_REBINDING && HasAddress(fixture, g_offered, &entry));
    ClearSent(fixture);
    Advance(fixture, 1);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
    CHECK(!HasAddress(fixture, g_offered, &entry));
    CHECK(!HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 2, 0 }, 24, NULL));
    CHECK(!HasRoute(fixture, 1, g_unspecified, 0, g_router));
    CHECK(HasRoute(fixture, 1, g_broadcast, 32, NULL));
    CHECK(fixture->SentCount == 1);
    CheckDiscover(&fixture->Sent[0], 1, 5555);
    CHECK(Stats(fixture).LeasesLost == 1);

    // A NAK in RENEWING.
    reply = MakeReply(fixture, 1, OFFER, 5555);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerArp(fixture, 1, g_server, g_serverLink);
    reply.Type = NAK;
    reply.Xid = 5555;
    reply.IpDestination = g_offered;
    ClearSent(fixture);
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING && !HasAddress(fixture, g_offered, &entry));
    CHECK(fixture->SentCount == 1);
    CHECK(Stats(fixture).LeasesLost == 2 && Stats(fixture).NaksReceived == 1);
    Stop(fixture);
}

// A renewal that gives another address or router replaces the configuration.
// A lease without a router has no default route, one without a subnet mask
// takes the prefix of its class, and an infinite lease has no timer.
static void
TestChangedAndSpecialLeases(void)
{
    static const uint8_t moved[4] = { 10, 0, 2, 99 };
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(fixture, 1, OFFER, 1000);
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      entry;

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    fixture->Random = 6000;
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(fixture, 1, ACK, 6000);
    memcpy(reply.YourAddress, moved, 4);
    reply.Router = NULL;
    reply.Mask = NULL;
    SendReply(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(info.State == NET_DHCP_STATE_BOUND && memcmp(info.Lease.Address.Bytes, moved, 4) == 0);
    CHECK(info.Lease.PrefixLength == 8 && info.Lease.Router.Family == NET_FAMILY_NONE);
    CHECK(!HasAddress(fixture, g_offered, &entry) && HasAddress(fixture, moved, &entry));
    CHECK(entry.Value.PrefixLength == 8);
    CHECK(!HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 2, 0 }, 24, NULL));
    CHECK(!HasRoute(fixture, 1, g_unspecified, 0, g_router));
    CHECK(HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 0, 0 }, 8, NULL));

    // An infinite lease: no lifetimes, and no timer, so nothing is sent.
    fixture->Random = 7000;
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(fixture, 1, ACK, 7000);
    memcpy(reply.YourAddress, moved, 4);
    reply.Lease = 0xFFFFFFFF;
    reply.Mask = NULL;
    reply.Router = NULL;
    SendReply(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(info.State == NET_DHCP_STATE_BOUND && info.Lease.ExpiresAt == NET_TIME_NONE);
    CHECK(info.Lease.RenewAt == NET_TIME_NONE && info.Lease.RebindAt == NET_TIME_NONE);
    CHECK(HasAddress(fixture, moved, &entry) && entry.Value.ValidUntil == NET_TIME_NONE);
    ClearSent(fixture);
    Advance(fixture, 1000000 * SECOND);
    CHECK(fixture->SentCount == 0 && Info(fixture, 1).State == NET_DHCP_STATE_BOUND);
    Stop(fixture);
}

// The link and the adapter: a client that asks for a lease stops when the
// link goes down and starts again after it came back. A lease survives a
// lost link and a replaced driver. A removed interface takes its record and
// its timer with it.
static void
TestLinkAndRemoval(void)
{
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(fixture, 1, OFFER, 1000);
    NetAdapterStatus_t     status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500 };
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      entry;

    RunToDiscover(fixture, 1);
    SetLink(fixture, 1, false);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT);
    Advance(fixture, 100 * SECOND);
    CHECK(fixture->SentCount == 1);
    SetLink(fixture, 1, true);
    Advance(fixture, SECOND);
    CHECK(fixture->SentCount == 2 && Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);

    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    SetLink(fixture, 1, false);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_BOUND && HasAddress(fixture, g_offered, &entry));

    // The driver is replaced: the old adapter goes, a new one comes.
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

    // The device goes away. Its record and timer go too.
    NetTestOnRemoved(NetCoreGetBridge(fixture->Core), 1, PORT, fixture->Instances[0]);
    Drain(fixture);
    {
        NetDhcpInterfaceInfo_t gone;
        CHECK_STATUS(OS_ENOENT, NetDhcpGetInterface(fixture->Modules.Dhcp, &fixture->Interfaces[0], &gone));
    }
    CHECK(NetTimerGetCount(NetCoreGetTimers(fixture->Core)) == 0);
    Stop(fixture);
}

// Two interfaces keep their own records. A reply is only taken by the record
// of the interface it arrived on. Two leases with the same address cannot
// both be applied, and the second client tries again after ten seconds.
static void
TestTwoInterfaces(void)
{
    Fixture_t* fixture = Start();
    Reply_t    reply;

    RunToDiscover(fixture, 1);
    fixture->Random = 2000;
    AttachAdapter(fixture, 2, true);
    Advance(fixture, SECOND);
    CHECK(fixture->SentCount == 2);
    CheckDiscover(&fixture->Sent[1], 2, 2000);

    // The OFFER of interface 2 arrives on interface 1.
    reply = MakeReply(fixture, 2, OFFER, 2000);
    SendReply(fixture, 1, &reply);
    CHECK(Stats(fixture).Dropped[NET_DHCP_DROP_NOT_OURS] == 1);

    reply = MakeReply(fixture, 1, OFFER, 1000);
    RunToBound(fixture, 1, &reply);
    reply = MakeReply(fixture, 2, OFFER, 2000);
    RunToBound(fixture, 2, &reply);
    CHECK(Info(fixture, 1).Lease.Address.Bytes[3] == 15 && Info(fixture, 2).Lease.Address.Bytes[3] == 16);

    // Interface 2 is offered the address of interface 1 at its renewal.
    fixture->Random = 8000;
    Advance(fixture, Info(fixture, 2).Lease.RenewAt - fixture->Now);
    reply = MakeReply(fixture, 2, ACK, 8000);
    memcpy(reply.YourAddress, g_offered, 4);
    reply.IpDestination = (const uint8_t[4]) { 10, 0, 2, 16 };
    SendReply(fixture, 2, &reply);
    CHECK(Info(fixture, 2).State == NET_DHCP_STATE_INIT && Stats(fixture).ConfigurationFailures == 1);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_RENEWING);
    {
        NetAddressEntry_t entry;
        CHECK(HasAddress(fixture, g_offered, &entry));
        CHECK(NetInterfaceRefEquals(&entry.Value.Interface, &fixture->Interfaces[0]));
        CHECK(!HasAddress(fixture, (const uint8_t[4]) { 10, 0, 2, 16 }, &entry));
    }
    ClearSent(fixture);
    Advance(fixture, 10 * SECOND - 1);
    CHECK(Info(fixture, 2).State == NET_DHCP_STATE_INIT);
    Advance(fixture, 1);
    CHECK(Info(fixture, 2).State == NET_DHCP_STATE_SELECTING);
    Stop(fixture);
}

// The receive function of the socket of an application, which only releases
// the payload.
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

// Adds a route that conflicts with one of a lease: the same destination,
// prefix, interface and metric. The route table refuses the route of the
// lease then.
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

// A lease whose route cannot be added leaves nothing of itself behind: the
// steps before the failed one are undone, the failure is counted, and the
// client asks again after ten seconds. First the subnet route fails, which
// takes the address back, then the default route, which takes the subnet
// route and the address back. Once the conflict is gone, the lease is
// applied.
static void
TestLeaseThatCannotBeApplied(void)
{
    static const uint8_t subnet[4] = { 10, 0, 2, 0 };
    Fixture_t*           fixture = Start();
    Reply_t              reply = MakeReply(fixture, 1, OFFER, 1000);
    NetAddressEntry_t    entry;
    NetRoute_t           conflict;

    RunToDiscover(fixture, 1);
    AddConflictingRoute(fixture, 1, subnet, 24, NULL, &conflict);
    SendReply(fixture, 1, &reply);
    reply.Type = ACK;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT);
    CHECK(Stats(fixture).ConfigurationFailures == 1 && Stats(fixture).LeasesApplied == 0);
    CHECK(!HasAddress(fixture, g_offered, &entry));
    CHECK(!HasRoute(fixture, 1, g_unspecified, 0, g_router));
    CHECK_OK(NetRouteTableRemove(NetCoreGetRoutes(fixture->Core), &conflict));
    CHECK(!HasRoute(fixture, 1, subnet, 24, NULL));

    // The default route conflicts next.
    AddConflictingRoute(fixture, 1, g_unspecified, 0, g_server, &conflict);
    ClearSent(fixture);
    Advance(fixture, 10 * SECOND - 1);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT && fixture->SentCount == 0);
    Advance(fixture, 1);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING && fixture->SentCount == 1);
    CheckDiscover(&fixture->Sent[0], 1, 1000);
    reply.Type = OFFER;
    SendReply(fixture, 1, &reply);
    reply.Type = ACK;
    SendReply(fixture, 1, &reply);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_INIT && Stats(fixture).ConfigurationFailures == 2);
    CHECK(!HasAddress(fixture, g_offered, &entry));
    CHECK(!HasRoute(fixture, 1, subnet, 24, NULL));
    CHECK_OK(NetRouteTableRemove(NetCoreGetRoutes(fixture->Core), &conflict));

    // Without a conflict the next attempt is applied.
    Advance(fixture, 10 * SECOND);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);
    RunToBound(fixture, 1, &reply);
    CHECK(HasAddress(fixture, g_offered, &entry) && HasRoute(fixture, 1, subnet, 24, NULL));
    CHECK(HasRoute(fixture, 1, g_unspecified, 0, g_router));
    CHECK(Stats(fixture).LeasesApplied == 1);
    Stop(fixture);
}

// A renewal that keeps the address and the router but changes the subnet
// mask replaces the address entry and the subnet route.
static void
TestRenewalChangesPrefix(void)
{
    static const uint8_t wideMask[4] = { 255, 255, 0, 0 };
    Fixture_t*             fixture = Start();
    Reply_t                reply = MakeReply(fixture, 1, OFFER, 1000);
    NetDhcpInterfaceInfo_t info;
    NetAddressEntry_t      entry;

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    info = Info(fixture, 1);
    fixture->Random = 9000;
    Advance(fixture, info.Lease.RenewAt - fixture->Now);
    AnswerServerArp(fixture, 1);
    reply = MakeReply(fixture, 1, ACK, 9000);
    reply.Mask = wideMask;
    SendReply(fixture, 1, &reply);
    info = Info(fixture, 1);
    CHECK(info.State == NET_DHCP_STATE_BOUND && info.Lease.PrefixLength == 16);
    CHECK(HasAddress(fixture, g_offered, &entry) && entry.Value.PrefixLength == 16);
    CHECK(!HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 2, 0 }, 24, NULL));
    CHECK(HasRoute(fixture, 1, (uint8_t[4]) { 10, 0, 0, 0 }, 16, NULL));
    CHECK(HasRoute(fixture, 1, g_unspecified, 0, g_router));
    Stop(fixture);
}

// A socket of an application that holds port 68 keeps the client from
// sending. Once it is closed, the next retransmission goes out.
static void
TestPortInUse(void)
{
    Fixture_t*        fixture = Start();
    NetUdpHandlers_t  handlers;
    NetUdpSocketRef_t socket;
    NetAddress_t      any = V4(g_unspecified);

    // The client opens its socket when the first interface is added, so the
    // application takes the port before that.
    memset(&handlers, 0, sizeof(handlers));
    handlers.Context = fixture;
    handlers.Receive = AppReceive;
    handlers.SendCompleted = AppSendCompleted;
    CHECK_OK(NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &socket));
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket, &any, 68));

    AttachAdapter(fixture, 1, true);
    Advance(fixture, SECOND);
    CHECK(fixture->SentCount == 0 && Stats(fixture).SendsRefused == 1);
    CHECK(Info(fixture, 1).State == NET_DHCP_STATE_SELECTING);

    CHECK_OK(NetUdpSocketClose(fixture->Modules.Udp, &socket));
    Advance(fixture, 4 * SECOND);
    CHECK(fixture->SentCount == 1);
    CheckDiscover(&fixture->Sent[0], 1, 1000);
    Stop(fixture);
}

// A shutdown with timers and a lease leaves the stack idle and frees all.
static void
TestShutdown(void)
{
    Fixture_t* fixture = Start();
    Reply_t    reply = MakeReply(fixture, 1, OFFER, 1000);

    RunToDiscover(fixture, 1);
    RunToBound(fixture, 1, &reply);
    fixture->Random = 2000;
    AttachAdapter(fixture, 2, true);
    CHECK(NetTimerGetCount(NetCoreGetTimers(fixture->Core)) >= 2);
    Stop(fixture);
}

int
main(void)
{
    TestAddChecks();
    TestDiscover();
    TestRetransmissions();
    TestOfferAndAck();
    TestIgnoredReplies();
    TestRequestingGivesUp();
    TestRenewAndRebind();
    TestLeaseEnds();
    TestChangedAndSpecialLeases();
    TestLinkAndRemoval();
    TestTwoInterfaces();
    TestLeaseThatCannotBeApplied();
    TestRenewalChangesPrefix();
    TestPortInUse();
    TestShutdown();
    printf("dhcp_test: ok\n");
    return 0;
}
