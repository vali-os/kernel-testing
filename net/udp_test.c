/**
 * Host tests for UDP over IPv4 (udp/udp.h). The tests build the whole stack
 * with ARP, IPv4, ICMP and UDP. Frames go in the way an adapter delivers them,
 * and the tests look at the frames the stack hands to the adapter. The adapter
 * is a model that records every transmit with its checksum request, and the
 * clock is set by the test.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core_access.h"
#include "runtime/protocols.h"
#include "runtime/random.h"

#define DEVICE   1
#define PORT     0
#define INSTANCE 1

#define SECOND 1000000000ULL

#define MAX_FRAME   1600
#define RX_BUFFERS  16
#define SENT_FRAMES 16

// The sizes of the headers in a frame from or to the stack.
#define ETHERNET_SIZE 14
#define IPV4_SIZE     20
#define UDP_SIZE      8
#define UDP_START     (ETHERNET_SIZE + IPV4_SIZE)

// The settings of the UDP module of most tests. The time to live differs from
// that of ICMP, so a test can tell them apart.
#define TEST_HOP_LIMIT 33
#define TEST_SOCKETS   4

// The bridge has eight data places for the interface and keeps one of them for
// ICMP and one for TCP.
#define UDP_PLACES 6

// The ephemeral range of the tests. The random source returns the offset into
// it that the test sets.
#define EPHEMERAL_FIRST 40000
#define EPHEMERAL_LAST  40003

// Datagrams a test socket keeps.
#define MAX_DATAGRAMS 8
#define MAX_PAYLOAD   64

static const uint8_t g_ourLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 1 };
static const uint8_t g_peerLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 2 };
static const uint8_t g_broadcastLink[NET_MAC_SIZE] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t g_ourAddress[4] = { 10, 0, 0, 1 };
static const uint8_t g_secondAddress[4] = { 10, 0, 0, 5 };
static const uint8_t g_peerAddress[4] = { 10, 0, 0, 2 };
static const uint8_t g_broadcastAddress[4] = { 255, 255, 255, 255 };
static const uint8_t g_directedAddress[4] = { 10, 0, 0, 255 };
static const uint8_t g_unspecifiedAddress[4] = { 0, 0, 0, 0 };

typedef struct SentFrame {
    uint8_t                Bytes[MAX_FRAME];
    uint32_t               Length;
    uint64_t               Cookie;
    NetAdapterTxChecksum_t Checksum;
} SentFrame_t;

typedef struct Fixture {
    // The modules belong to the stack, which frees them.
    NetProtocolModules_t Modules;
    NetCore_t*           Core;
    uint64_t             Now;
    NetInterfaceRef_t    Interface;
    // The offset into the ephemeral range that the random source returns.
    uint32_t             Random;

    // Receive buffers of the adapter model. InFlight says the stack holds one.
    uint8_t              Rx[RX_BUFFERS][MAX_FRAME];
    bool                 InFlight[RX_BUFFERS];

    // Frames the stack submitted. Finished counts those whose result was
    // already reported back.
    uint8_t              TxBuffer[MAX_FRAME];
    SentFrame_t          Sent[SENT_FRAMES];
    uint32_t             SentCount;
    uint32_t             Finished;
} Fixture_t;

/**
 * What a test socket does with a received payload.
 */
enum ReceiveMode {
    // Copy the bytes and release the payload.
    RECEIVE_RELEASE = 0,
    // Keep the payload, so the test can see the adapter buffer stay held.
    RECEIVE_KEEP,
    // Return without taking the payload.
    RECEIVE_LEAVE
};

typedef struct Received {
    NetUdpDatagram_t Datagram;
    uint8_t          Bytes[MAX_PAYLOAD];
    uint32_t         Length;
} Received_t;

typedef struct TestSocket {
    NetUdpSocketRef_t Ref;
    enum ReceiveMode  Mode;
    Received_t        Datagrams[MAX_DATAGRAMS];
    uint32_t          DatagramCount;
    NetPacketRef_t    Kept;
    oserr_t           Statuses[MAX_DATAGRAMS];
    uint32_t          CompletionCount;
} TestSocket_t;

/**
 * The adapter model.
 */

static uint64_t
Clock(void* context)
{
    return ((Fixture_t*)context)->Now;
}

static oserr_t
RxRelease(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterRxPacket_t* packet)
{
    Fixture_t* fixture = context;
    uint32_t   id = packet->Private.Storage.Copy.Slot;

    CHECK(device == DEVICE && port == PORT && instance == INSTANCE);
    CHECK(id < RX_BUFFERS && fixture->InFlight[id]);
    fixture->InFlight[id] = false;
    return OS_EOK;
}

static oserr_t
TxAcquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fixture_t* fixture = context;

    CHECK(device == DEVICE && port == PORT && instance == INSTANCE);
    // An adapter slot is not cleared between uses. The pattern stands in for
    // an old frame.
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

    CHECK(device == DEVICE && port == PORT && instance == INSTANCE);
    CHECK(packet->Data == fixture->TxBuffer && length <= MAX_FRAME);
    CHECK(fixture->SentCount < SENT_FRAMES);
    sent = &fixture->Sent[fixture->SentCount++];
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
    uint32_t passes = 0;

    while (NetCoreRunPass(fixture->Core)) {
        CHECK(++passes < 200);
    }
}

// Reports the result of every frame the adapter model took.
static void
FinishTransmits(Fixture_t* fixture)
{
    while (fixture->Finished < fixture->SentCount) {
        NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE,
                             fixture->Sent[fixture->Finished].Cookie, OS_EOK);
        fixture->Finished++;
    }
    Drain(fixture);
}

// Reports the result of the oldest frame whose result is not reported yet.
static void
FinishOne(Fixture_t* fixture)
{
    CHECK(fixture->Finished < fixture->SentCount);
    NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE,
                         fixture->Sent[fixture->Finished].Cookie, OS_EOK);
    fixture->Finished++;
    Drain(fixture);
}

// Forgets the frames that were recorded and finished so far.
static void
ClearSent(Fixture_t* fixture)
{
    FinishTransmits(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;
}

// Delivers one frame to the stack, with the checksum result of the adapter,
// and runs the stack until it is idle.
static void
OfferWithChecksum(Fixture_t* fixture, const uint8_t* frame, uint32_t length, uint32_t flags, uint16_t sum)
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
    packet.Checksum.Flags = flags;
    packet.Checksum.Sum = sum;
    packet.Private.Backing = NET_ADAPTER_PACKET_COPY;
    packet.Private.Storage.Copy.Slot = id;
    fixture->InFlight[id] = true;
    CHECK(NetTestOfferRx(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &packet));
    Drain(fixture);
}

static void
Offer(Fixture_t* fixture, const uint8_t* frame, uint32_t length)
{
    OfferWithChecksum(fixture, frame, length, 0, 0);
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

// Returns the configured offset into the ephemeral range.
static uint32_t
FixedRandom(void* context)
{
    return ((Fixture_t*)context)->Random;
}

static NetUdpConfig_t
TestConfig(Fixture_t* fixture)
{
    NetUdpConfig_t config = {
        .MaxSockets = TEST_SOCKETS,
        .EphemeralFirst = EPHEMERAL_FIRST,
        .EphemeralLast = EPHEMERAL_LAST,
        .HopLimit = TEST_HOP_LIMIT
    };
    return config;
}

// Creates the stack of a fixture, without protocol modules and without an
// adapter. The number of packet descriptors is limited when packets is nonzero.
static void
CreateStack(Fixture_t* fixture, uint32_t packets)
{
    NetCoreConfig_t config = {
        .Bridge = {
            .RxRecords = RX_BUFFERS, .TxRecords = 16, .TxPerInterface = 8, .TxControlReserve = 4,
            .MaxPorts = 1, .RetryNanoseconds = 1000,
            .Backend = { .Context = fixture, .RxRelease = RxRelease, .TxAcquire = TxAcquire,
                         .TxSubmit = TxSubmit, .TxCancel = UnexpectedCancel }
        },
        .MaxInterfaces = 1, .MaxRoutes = 4, .MaxAddresses = 4, .MaxTimers = 16, .MaxCommands = 2,
        .SourceQuota = 8, .MaxItemsPerPass = 64, .MaxPassNanoseconds = SECOND,
        .Now = Clock, .ClockContext = fixture,
        .Random = FixedRandom, .RandomContext = fixture,
        .LinkFrameResult = LinkFrameCompleted, .LinkFrameResultContext = fixture
    };

    memset(fixture, 0, sizeof(*fixture));
    fixture->Now = 1000 * SECOND;
    NetPacketConfigDefault(&config.Packets);
    if (packets != 0) {
        config.Packets.MaxPackets = packets;
        config.Packets.ControlPackets = 1;
    }
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
}

static void
AddAddress(Fixture_t* fixture, const uint8_t* bytes, NetAddressRef_t* refOut)
{
    NetInterfaceAddress_t address = {
        .Address = { .Family = NET_FAMILY_IPV4 }, .PrefixLength = 24, .Interface = fixture->Interface,
        .State = NET_ADDRESS_PREFERRED, .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };

    memcpy(address.Address.Bytes, bytes, 4);
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(fixture->Core), &address, refOut));
}

// Gives the stack one running adapter with the address 10.0.0.1/24 and a
// route to its network.
static void
AttachAdapter(Fixture_t* fixture)
{
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
    struct ctt_netadapter_link link = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    NetRoute_t route = {
        .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 0 } }, .PrefixLength = 24
    };
    NetAddressRef_t addressRef;

    NetTestOnState(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &status);
    NetTestOnLink(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &link);
    Drain(fixture);
    CHECK_OK(NetCoreSetAdminState(fixture->Core, DEVICE, PORT, INSTANCE, true));
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, &fixture->Interface));
    route.Interface = fixture->Interface;
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(fixture->Core), &route));
    AddAddress(fixture, g_ourAddress, &addressRef);
}

// Creates the stack with ARP, IPv4, ICMP and a UDP module with the given
// settings, and one running adapter.
static void
StartWith(Fixture_t* fixture, uint32_t packets, const NetUdpConfig_t* udpConfig)
{
    static const NetArpConfig_t arpConfig = {
        .MaxNeighbors = 4, .MaxRequests = 2, .RetryNanoseconds = SECOND,
        .ReachableNanoseconds = 60 * SECOND, .UnreachableNanoseconds = 3 * SECOND
    };
    static const NetIcmpConfig_t icmpConfig = {
        .HopLimit = 64, .ErrorsPerSecond = 1000, .ErrorBurst = 100
    };
    NetModuleServices_t services;

    CreateStack(fixture, packets);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetArpAdd(&services, &arpConfig, &fixture->Modules.Arp));
    CHECK_OK(NetIpv4Add(&services, &fixture->Modules.Ipv4));
    CHECK_OK(NetIcmpAdd(&services, fixture->Modules.Ipv4, &icmpConfig, &fixture->Modules.Icmp));
    CHECK_OK(NetUdpAdd(&services, fixture->Modules.Ipv4, fixture->Modules.Icmp, udpConfig,
                       &fixture->Modules.Udp));
    AttachAdapter(fixture);
}

static Fixture_t*
Start(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetUdpConfig_t config;

    CHECK(fixture != NULL);
    // TestConfig needs the address of the fixture, which CreateStack zeroes,
    // so the settings are made first and point at the fixture.
    config = TestConfig(fixture);
    StartWith(fixture, 0, &config);
    return fixture;
}

// Shuts the stack down and checks that nothing is left behind: every receive
// buffer is back with the adapter model and every module is idle.
static void
Stop(Fixture_t* fixture)
{
    FinishTransmits(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(BuffersInFlight(fixture) == 0);
    // Destroying the stack frees the modules. The leak check of the sanitizer
    // would report one that was left behind.
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

/**
 * Frames. The tests build and check them with code of their own, so a mistake
 * in the production code is not repeated here.
 */

// The folded one's complement sum of 16-bit big-endian words, not inverted.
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
Checksum(const uint8_t* bytes, uint32_t length)
{
    return (uint16_t)~AddWords(0, bytes, length);
}

// The sum of the IPv4 pseudo-header of UDP.
static uint32_t
PseudoSum(const uint8_t* source, const uint8_t* destination, uint32_t length)
{
    uint8_t pseudo[12] = { 0 };

    memcpy(&pseudo[0], source, 4);
    memcpy(&pseudo[4], destination, 4);
    pseudo[9] = NET_IP_PROTOCOL_UDP;
    pseudo[10] = (uint8_t)(length >> 8);
    pseudo[11] = (uint8_t)(length & 0xFF);
    return AddWords(0, pseudo, sizeof(pseudo));
}

// The UDP checksum of a segment as a sender stores it: the checksum field is
// taken as zero, and a result of zero is sent as 0xFFFF.
static uint16_t
UdpChecksum(const uint8_t* source, const uint8_t* destination, const uint8_t* segment, uint32_t length)
{
    uint8_t  copy[MAX_FRAME];
    uint16_t sum;

    memcpy(copy, segment, length);
    copy[6] = copy[7] = 0;
    sum = (uint16_t)~AddWords(PseudoSum(source, destination, length), copy, length);
    return sum == 0 ? 0xFFFF : sum;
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
    bytes[1] = (uint8_t)(value & 0xFF);
}

static void
PutEthernet(uint8_t* frame, const uint8_t* destination, const uint8_t* source, uint16_t etherType)
{
    memcpy(&frame[0], destination, NET_MAC_SIZE);
    memcpy(&frame[6], source, NET_MAC_SIZE);
    WriteBe16(&frame[12], etherType);
}

// Builds an IPv4 frame around a payload and returns its length. Short frames
// are filled up to 60 bytes, as on Ethernet.
static uint32_t
MakeIpv4(uint8_t* frame, const uint8_t* source, const uint8_t* destination, uint8_t protocol,
         const uint8_t* payload, uint32_t payloadLength)
{
    uint8_t* ip = &frame[ETHERNET_SIZE];
    uint32_t total = IPV4_SIZE + payloadLength;

    memset(frame, 0, MAX_FRAME);
    PutEthernet(frame, g_ourLink, g_peerLink, 0x0800);
    ip[0] = 0x45;
    WriteBe16(&ip[2], (uint16_t)total);
    ip[8] = 50;
    ip[9] = protocol;
    memcpy(&ip[12], source, 4);
    memcpy(&ip[16], destination, 4);
    WriteBe16(&ip[10], Checksum(ip, IPV4_SIZE));
    memcpy(&ip[IPV4_SIZE], payload, payloadLength);
    return ETHERNET_SIZE + total < 60 ? 60 : ETHERNET_SIZE + total;
}

// Builds a UDP segment into segment and returns its length. udpLength is the
// value of the length field, which a test may set apart from the bytes there
// are. The checksum covers udpLength bytes and is right unless the test
// changes it.
static uint32_t
MakeSegment(uint8_t* segment, const uint8_t* source, const uint8_t* destination, uint16_t sourcePort,
            uint16_t destinationPort, const uint8_t* payload, uint32_t payloadLength, uint16_t udpLength)
{
    WriteBe16(&segment[0], sourcePort);
    WriteBe16(&segment[2], destinationPort);
    WriteBe16(&segment[4], udpLength);
    WriteBe16(&segment[6], 0);
    memcpy(&segment[UDP_SIZE], payload, payloadLength);
    if (udpLength >= UDP_SIZE && udpLength <= UDP_SIZE + payloadLength) {
        WriteBe16(&segment[6], UdpChecksum(source, destination, segment, udpLength));
    }
    return UDP_SIZE + payloadLength;
}

// Builds a whole datagram frame from the peer to this host.
static uint32_t
MakeDatagram(uint8_t* frame, uint16_t sourcePort, uint16_t destinationPort, const uint8_t* payload,
             uint32_t payloadLength)
{
    uint8_t  segment[MAX_FRAME];
    uint32_t length = MakeSegment(segment, g_peerAddress, g_ourAddress, sourcePort, destinationPort,
                                  payload, payloadLength, (uint16_t)(UDP_SIZE + payloadLength));

    return MakeIpv4(frame, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, segment, length);
}

// Builds an ARP frame of 60 bytes and returns its length.
static uint32_t
MakeArp(uint8_t* frame, const uint8_t* frameDestination, uint16_t operation,
        const uint8_t* senderLink, const uint8_t* senderAddress,
        const uint8_t* targetLink, const uint8_t* targetAddress)
{
    uint8_t* arp = &frame[ETHERNET_SIZE];

    memset(frame, 0, 60);
    PutEthernet(frame, frameDestination, senderLink, 0x0806);
    arp[1] = 1;
    arp[2] = 0x08;
    arp[4] = 6;
    arp[5] = 4;
    arp[7] = (uint8_t)operation;
    memcpy(&arp[8], senderLink, 6);
    memcpy(&arp[14], senderAddress, 4);
    memcpy(&arp[18], targetLink, 6);
    memcpy(&arp[24], targetAddress, 4);
    return 60;
}

// Makes the stack learn the link address of the peer. The ARP reply of the
// stack is taken out of the record.
static void
LearnPeer(Fixture_t* fixture)
{
    uint8_t  frame[MAX_FRAME];
    uint32_t length;

    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
}

// Answers the ARP request of the stack for the peer.
static void
AnswerArp(Fixture_t* fixture)
{
    uint8_t  frame[MAX_FRAME];
    uint32_t length;

    length = MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress);
    Offer(fixture, frame, length);
}

/**
 * Test sockets.
 */

static void
SocketReceive(void* context, uint64_t now, NetPacketContext_t* packets, NetPacketRef_t* payload,
              const NetUdpDatagram_t* datagram)
{
    TestSocket_t* socket = context;
    Received_t*   received;

    CHECK(socket->DatagramCount < MAX_DATAGRAMS);
    received = &socket->Datagrams[socket->DatagramCount++];
    received->Datagram = *datagram;
    CHECK_OK(NetPacketGetLength(packets, payload, &received->Length));
    CHECK(received->Length <= MAX_PAYLOAD);
    CHECK_OK(NetPacketCopyTo(packets, payload, 0, received->Length, received->Bytes, MAX_PAYLOAD));

    switch (socket->Mode) {
        case RECEIVE_RELEASE:
            CHECK_OK(NetPacketRelease(packets, payload));
            break;
        case RECEIVE_KEEP:
            CHECK(!NetPacketRefIsValid(&socket->Kept));
            socket->Kept = *payload;
            *payload = NET_PACKET_REF_INVALID;
            break;
        case RECEIVE_LEAVE:
            break;
    }
}

static void
SocketSendCompleted(void* context, oserr_t status)
{
    TestSocket_t* socket = context;

    CHECK(socket->CompletionCount < MAX_DATAGRAMS);
    socket->Statuses[socket->CompletionCount] = status;
    socket->CompletionCount++;
}

static void
OpenSocket(Fixture_t* fixture, TestSocket_t* socket)
{
    NetUdpHandlers_t handlers = {
        .Context = socket, .Receive = SocketReceive, .SendCompleted = SocketSendCompleted
    };

    memset(socket, 0, sizeof(*socket));
    CHECK_OK(NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &socket->Ref));
}

static NetAddress_t
V4(const uint8_t* bytes)
{
    NetAddress_t address;

    NetAddressFromIpv4(bytes, &address);
    return address;
}

static NetAddress_t
Any4(void)
{
    return V4((uint8_t[4]) { 0 });
}

// Makes a sealed payload with the bytes 1, 2, 3 and so on.
static NetPacketRef_t
MakePayload(Fixture_t* fixture, uint32_t length)
{
    NetPacketContext_t* packets = NetCoreGetPackets(fixture->Core);
    NetPacketRef_t      payload = NET_PACKET_REF_INVALID;
    uint8_t             bytes[MAX_FRAME];
    uint32_t            i;

    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)(i + 1);
    }
    CHECK_OK(NetPacketCreate(packets, 0, &payload));
    if (length != 0) {
        CHECK_OK(NetPacketAppendCopy(packets, &payload, bytes, length));
    }
    CHECK_OK(NetPacketSeal(packets, &payload));
    return payload;
}

static oserr_t
SendTo(Fixture_t* fixture, TestSocket_t* socket, const uint8_t* destination, uint16_t port, uint32_t length)
{
    NetPacketRef_t payload = MakePayload(fixture, length);
    NetAddress_t   address = V4(destination);
    oserr_t        oserr;

    oserr = NetUdpSocketSend(fixture->Modules.Udp, &socket->Ref, &address, port, &payload, fixture->Now);
    if (oserr == OS_EOK) {
        CHECK(!NetPacketRefIsValid(&payload));
    } else {
        // A refused payload stays with the caller.
        CHECK_OK(NetPacketRelease(NetCoreGetPackets(fixture->Core), &payload));
    }
    return oserr;
}

static oserr_t
SendConnected(Fixture_t* fixture, TestSocket_t* socket, uint32_t length)
{
    NetPacketRef_t payload = MakePayload(fixture, length);
    oserr_t        oserr;

    oserr = NetUdpSocketSend(fixture->Modules.Udp, &socket->Ref, NULL, 0, &payload, fixture->Now);
    if (oserr != OS_EOK) {
        CHECK_OK(NetPacketRelease(NetCoreGetPackets(fixture->Core), &payload));
    }
    return oserr;
}

// Fills memory with the bytes 1, 2, 3 and so on, the payload that
// CheckDatagram expects.
static void
FillPayload(uint8_t* bytes, uint32_t length)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)(i + 1);
    }
}

// Sends the bytes 1, 2, 3 and so on from memory, split into two spans at
// split, the way a datagram that wraps around the end of a ring is. The
// memory is overwritten once the call returns, so a later read of it would
// put other bytes on the wire.
static oserr_t
SendBytesTo(Fixture_t* fixture, TestSocket_t* socket, const uint8_t* destination, uint16_t port, uint32_t length,
            uint32_t split)
{
    static uint8_t memory[MAX_FRAME];
    NetAddress_t   address;
    NetUdpSpan_t   spans[2];
    oserr_t        oserr;

    CHECK(length <= sizeof(memory) && split <= length);
    FillPayload(memory, length);
    spans[0] = (NetUdpSpan_t) { .Data = memory, .Length = split };
    spans[1] = (NetUdpSpan_t) { .Data = memory + split, .Length = length - split };
    if (destination != NULL) {
        address = V4(destination);
    }
    oserr = NetUdpSocketSendBytes(fixture->Modules.Udp, &socket->Ref, destination != NULL ? &address : NULL, port,
                                  spans, 2, fixture->Now);
    memset(memory, 0xEE, sizeof(memory));
    return oserr;
}

static uint32_t
PacketsInUse(Fixture_t* fixture)
{
    NetPacketStats_t stats;

    NetPacketGetStats(NetCoreGetPackets(fixture->Core), &stats);
    return stats.PacketsInUse;
}

static NetPortTuple_t
GetTuple(Fixture_t* fixture, const TestSocket_t* socket)
{
    NetPortTuple_t tuple;

    CHECK_OK(NetUdpSocketGetTuple(fixture->Modules.Udp, &socket->Ref, &tuple));
    return tuple;
}

static NetUdpStats_t
UdpStats(Fixture_t* fixture)
{
    NetUdpStats_t stats;

    NetUdpGetStats(fixture->Modules.Udp, &stats);
    return stats;
}

static NetIcmpStats_t
IcmpStats(Fixture_t* fixture)
{
    NetIcmpStats_t stats;

    NetIcmpGetStats(fixture->Modules.Icmp, &stats);
    return stats;
}

// Fills in the checksum that a sent frame asks for, the way an adapter does
// (see NetFrameChecksum_t), and returns the stored value.
static uint16_t
FillChecksum(SentFrame_t* sent)
{
    uint8_t* field;
    uint16_t sum;

    CHECK(sent->Checksum.Start != 0);
    field = &sent->Bytes[sent->Checksum.Start + sent->Checksum.Offset];
    sum = (uint16_t)~AddWords(0, &sent->Bytes[sent->Checksum.Start], sent->Length - sent->Checksum.Start);
    if (sum == 0 && sent->Checksum.Udp) {
        sum = 0xFFFF;
    }
    WriteBe16(field, sum);
    return sum;
}

// Checks that a sent frame is a datagram to the link address linkDestination
// with the given addresses, ports and payload of the bytes 1, 2, 3 and so on,
// with the checksum request of UDP. The checksum is filled in and compared
// with one computed here.
static void
CheckDatagramTo(SentFrame_t* sent, const uint8_t* linkDestination, const uint8_t* source,
                const uint8_t* destination, uint16_t sourcePort, uint16_t destinationPort, uint32_t payloadLength)
{
    const uint8_t* ip = &sent->Bytes[ETHERNET_SIZE];
    const uint8_t* udp = &sent->Bytes[UDP_START];
    uint32_t       udpLength = UDP_SIZE + payloadLength;
    uint32_t       i;

    CHECK(sent->Length == UDP_START + udpLength);
    CHECK(memcmp(&sent->Bytes[0], linkDestination, 6) == 0 && memcmp(&sent->Bytes[6], g_ourLink, 6) == 0);
    CHECK(ip[0] == 0x45 && ReadBe16(&ip[2]) == IPV4_SIZE + udpLength);
    CHECK(ip[8] == TEST_HOP_LIMIT && ip[9] == NET_IP_PROTOCOL_UDP);
    CHECK(memcmp(&ip[12], source, 4) == 0 && memcmp(&ip[16], destination, 4) == 0);

    CHECK(ReadBe16(&udp[0]) == sourcePort && ReadBe16(&udp[2]) == destinationPort);
    CHECK(ReadBe16(&udp[4]) == udpLength);
    for (i = 0; i < payloadLength; i++) {
        CHECK(udp[UDP_SIZE + i] == (uint8_t)(i + 1));
    }

    // The checksum field holds the sum of the pseudo-header, and the adapter
    // is asked for the rest.
    CHECK(ReadBe16(&udp[6]) == PseudoSum(source, destination, udpLength));
    CHECK(sent->Checksum.Start == UDP_START && sent->Checksum.Offset == 6 && sent->Checksum.Udp);
    CHECK(FillChecksum(sent) == UdpChecksum(source, destination, udp, udpLength));
}

// CheckDatagramTo for a datagram to the peer.
static void
CheckDatagram(SentFrame_t* sent, const uint8_t* source, const uint8_t* destination, uint16_t sourcePort,
              uint16_t destinationPort, uint32_t payloadLength)
{
    CheckDatagramTo(sent, g_peerLink, source, destination, sourcePort, destinationPort, payloadLength);
}

// Sends the bytes 1, 2, 3 and so on from memory, in one span, through one
// interface (NetUdpSocketSendBytesOn).
static oserr_t
SendBytesFrom(Fixture_t* fixture, TestSocket_t* socket, const NetInterfaceRef_t* interface,
              enum NetOutputUnspecifiedSource unspecifiedSource, const uint8_t* destination, uint16_t port,
              uint32_t length)
{
    uint8_t      memory[MAX_PAYLOAD];
    NetAddress_t address = V4(destination);
    NetUdpSpan_t span = { .Data = memory, .Length = length };

    CHECK(length <= sizeof(memory));
    FillPayload(memory, length);
    return NetUdpSocketSendBytesOn(fixture->Modules.Udp, &socket->Ref, interface, unspecifiedSource, &address, port,
                                   &span, 1, fixture->Now);
}

// SendBytesFrom for a datagram that leaves the choice of its source to the
// output engine.
static oserr_t
SendBytesOn(Fixture_t* fixture, TestSocket_t* socket, const NetInterfaceRef_t* interface,
            const uint8_t* destination, uint16_t port, uint32_t length)
{
    return SendBytesFrom(fixture, socket, interface, NET_OUTPUT_UNSPECIFIED_SOURCE_FALLBACK, destination, port,
                         length);
}

// Removes the address 10.0.0.1 of the interface, which AttachAdapter gave it.
static void
RemoveOurAddress(Fixture_t* fixture)
{
    NetAddress_t      ours = V4(g_ourAddress);
    NetAddressEntry_t assigned;

    CHECK_OK(NetAddressTableFindLocal(NetCoreGetAddresses(fixture->Core), &ours, &assigned));
    CHECK_OK(NetAddressTableRemove(NetCoreGetAddresses(fixture->Core), &assigned.Self));
}

// Removes the route 255.255.255.255/32 that the stack added with the
// interface.
static void
RemoveBroadcastRoute(Fixture_t* fixture)
{
    NetRoute_t route = {
        .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 255, 255, 255, 255 } }, .PrefixLength = 32,
        .Interface = fixture->Interface
    };

    CHECK_OK(NetRouteTableRemove(NetCoreGetRoutes(fixture->Core), &route));
}

// Builds a datagram frame from the peer to a broadcast address.
static uint32_t
MakeBroadcastDatagram(uint8_t* frame, const uint8_t* destination, uint16_t sourcePort, uint16_t destinationPort,
                      const uint8_t* payload, uint32_t payloadLength)
{
    uint8_t  segment[MAX_FRAME];
    uint32_t length = MakeSegment(segment, g_peerAddress, destination, sourcePort, destinationPort,
                                  payload, payloadLength, (uint16_t)(UDP_SIZE + payloadLength));

    length = MakeIpv4(frame, g_peerAddress, destination, NET_IP_PROTOCOL_UDP, segment, length);
    memcpy(&frame[0], g_broadcastLink, NET_MAC_SIZE);
    return length;
}

/**
 * Tests.
 */

static void
TestAddChecks(void)
{
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    NetUdpConfig_t      config;
    NetIpv4_t*          ipv4;
    NetIcmp_t*          icmp;
    NetUdp_t*           udp = NULL;
    const NetIcmpConfig_t icmpConfig = { .HopLimit = 64, .ErrorsPerSecond = 1, .ErrorBurst = 1 };

    CreateStack(fixture, 0);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetIpv4Add(&services, &ipv4));
    CHECK_OK(NetIcmpAdd(&services, ipv4, &icmpConfig, &icmp));

    config = TestConfig(fixture);
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpAdd(NULL, ipv4, icmp, &config, &udp));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpAdd(&services, NULL, icmp, &config, &udp));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpAdd(&services, ipv4, NULL, &config, &udp));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpAdd(&services, ipv4, icmp, NULL, &udp));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpAdd(&services, ipv4, icmp, &config, NULL));
    config.HopLimit = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpAdd(&services, ipv4, icmp, &config, &udp));
    // The port table checks its own settings, including the stack random service.
    config = TestConfig(fixture);
    config.MaxSockets = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpAdd(&services, ipv4, icmp, &config, &udp));
    config = TestConfig(fixture);
    {
        NetModuleServices_t noRandom = services;
        noRandom.Random = NULL;
        CHECK_STATUS(OS_EINVALPARAMS, NetUdpAdd(&noRandom, ipv4, icmp, &config, &udp));
    }
    CHECK(udp == NULL);

    // UDP is registered once with IPv4. A second module is refused there, but
    // stays with the stack, which frees it.
    config = TestConfig(fixture);
    CHECK_OK(NetUdpAdd(&services, ipv4, icmp, &config, &udp));
    CHECK(udp != NULL);
    CHECK_STATUS(OS_EEXISTS, NetUdpAdd(&services, ipv4, icmp, &config, &udp));

    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// The production settings add UDP after ICMP, with ephemeral ports from the
// IANA range.
static void
TestProtocolsAddUdp(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    TestSocket_t   socket;
    NetPortTuple_t tuple;

    CreateStack(fixture, 0);
    CHECK_OK(NetProtocolsAdd(fixture->Core, &fixture->Modules));
    CHECK(fixture->Modules.Udp != NULL);
    AttachAdapter(fixture);

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &(NetAddress_t) { .Family = NET_FAMILY_IPV4 },
                              0));
    tuple = GetTuple(fixture, &socket);
    CHECK(tuple.LocalPort >= NET_PORT_EPHEMERAL_FIRST);
    Stop(fixture);
}

static void
TestOpen(void)
{
    Fixture_t*        fixture = Start();
    NetUdp_t*         udp = fixture->Modules.Udp;
    NetUdpHandlers_t  handlers = { .Context = NULL, .Receive = SocketReceive, .SendCompleted = SocketSendCompleted };
    NetUdpSocketRef_t refs[TEST_SOCKETS];
    NetUdpSocketRef_t extra;
    NetPortTuple_t    tuple;
    uint32_t          i;

    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketOpen(NULL, &handlers, &extra));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketOpen(udp, NULL, &extra));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketOpen(udp, &handlers, NULL));
    handlers.Receive = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketOpen(udp, &handlers, &extra));
    handlers.Receive = SocketReceive;
    handlers.SendCompleted = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketOpen(udp, &handlers, &extra));
    handlers.SendCompleted = SocketSendCompleted;
    CHECK(UdpStats(fixture).Sockets == 0);

    // A new socket is neither bound nor connected.
    for (i = 0; i < TEST_SOCKETS; i++) {
        CHECK_OK(NetUdpSocketOpen(udp, &handlers, &refs[i]));
        CHECK(refs[i].Generation != 0);
    }
    CHECK_OK(NetUdpSocketGetTuple(udp, &refs[0], &tuple));
    CHECK(tuple.LocalAddress.Family == NET_FAMILY_NONE && tuple.LocalPort == 0);
    CHECK(tuple.RemoteAddress.Family == NET_FAMILY_NONE);
    CHECK(UdpStats(fixture).Sockets == TEST_SOCKETS);
    CHECK_STATUS(OS_EBUSY, NetUdpSocketOpen(udp, &handlers, &extra));

    // A closed socket makes room, and its slot comes back with a new
    // generation.
    CHECK_OK(NetUdpSocketClose(udp, &refs[1]));
    CHECK(UdpStats(fixture).Sockets == TEST_SOCKETS - 1);
    CHECK_OK(NetUdpSocketOpen(udp, &handlers, &extra));
    CHECK(extra.Slot == refs[1].Slot && extra.Generation != refs[1].Generation);

    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketGetTuple(NULL, &extra, &tuple));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketGetTuple(udp, NULL, &tuple));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketGetTuple(udp, &extra, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketClose(NULL, &extra));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketClose(udp, NULL));
    Stop(fixture);
}

// A closed socket and a zeroed reference name nothing, for every function.
static void
TestStaleReferences(void)
{
    Fixture_t*        fixture = Start();
    NetUdp_t*         udp = fixture->Modules.Udp;
    TestSocket_t      socket;
    NetUdpSocketRef_t zero = { 0, 0 };
    NetAddress_t      peer = V4(g_peerAddress);
    NetAddress_t      any = Any4();
    NetPortTuple_t    tuple;
    NetPacketRef_t    payload = NET_PACKET_REF_INVALID;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketClose(udp, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketClose(udp, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketBind(udp, &socket.Ref, &any, 5000));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketConnect(udp, &socket.Ref, &peer, 7, fixture->Now));
    CHECK_STATUS(OS_ENOENT, SendTo(fixture, &socket, g_peerAddress, 7, 4));
    // A missing payload is found before the socket is looked at.
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSend(udp, &socket.Ref, &peer, 7, &payload, fixture->Now));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketGetTuple(udp, &socket.Ref, &tuple));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketGetTuple(udp, &zero, &tuple));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketClose(udp, &zero));
    Stop(fixture);
}

static void
TestBind(void)
{
    Fixture_t*      fixture = Start();
    NetUdp_t*       udp = fixture->Modules.Udp;
    TestSocket_t    first;
    TestSocket_t    second;
    NetAddress_t    any = Any4();
    NetAddress_t    ours = V4(g_ourAddress);
    NetAddress_t    other = V4((uint8_t[4]) { 10, 0, 0, 9 });
    NetAddress_t    six = { .Family = NET_FAMILY_IPV6, .Bytes = { 0x20, 0x01 } };
    NetAddress_t    malformed = ours;
    NetPortTuple_t  tuple;

    malformed.Bytes[5] = 1;
    OpenSocket(fixture, &first);
    OpenSocket(fixture, &second);
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketBind(NULL, &first.Ref, &any, 5000));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketBind(udp, NULL, &any, 5000));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketBind(udp, &first.Ref, NULL, 5000));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketBind(udp, &first.Ref, &malformed, 5000));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketBind(udp, &first.Ref, &(NetAddress_t) { 0 }, 5000));
    CHECK_STATUS(OS_EAFNOSUPPORT, NetUdpSocketBind(udp, &first.Ref, &six, 5000));
    // An address this host does not have cannot be bound.
    CHECK_STATUS(OS_EADDRNOTAVAIL, NetUdpSocketBind(udp, &first.Ref, &other, 5000));
    CHECK(GetTuple(fixture, &first).LocalAddress.Family == NET_FAMILY_NONE);

    // An address of this host, and then the wildcard on the same port, which
    // conflicts with it.
    CHECK_OK(NetUdpSocketBind(udp, &first.Ref, &ours, 5000));
    tuple = GetTuple(fixture, &first);
    CHECK(NetAddressEquals(&tuple.LocalAddress, &ours) && tuple.LocalPort == 5000);
    CHECK(tuple.RemoteAddress.Family == NET_FAMILY_NONE);
    CHECK_STATUS(OS_EADDRINUSE, NetUdpSocketBind(udp, &second.Ref, &any, 5000));
    // A bound socket cannot be bound again.
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketBind(udp, &first.Ref, &ours, 5001));

    // Port 0 picks a port from the ephemeral range, at the random offset.
    fixture->Random = 2;
    CHECK_OK(NetUdpSocketBind(udp, &second.Ref, &any, 0));
    tuple = GetTuple(fixture, &second);
    CHECK(NetAddressEquals(&tuple.LocalAddress, &any) && tuple.LocalPort == EPHEMERAL_FIRST + 2);
    Stop(fixture);
}

// An unconnected socket sends to the destination it is given, from the source
// that the output engine picks.
static void
TestSendUnconnected(void)
{
    Fixture_t*    fixture = Start();
    NetUdpStats_t stats;
    TestSocket_t  socket;
    NetAddress_t  any = Any4();

    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));

    // An odd length checks that the last byte is summed.
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 5));
    CHECK(fixture->SentCount == 1);
    CheckDatagram(&fixture->Sent[0], g_ourAddress, g_peerAddress, 5000, 7000, 5);
    stats = UdpStats(fixture);
    CHECK(stats.SendsAccepted == 1 && stats.SendsInFlight == 1 && socket.CompletionCount == 0);

    // The end is reported once the adapter has sent the frame.
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 1 && socket.Statuses[0] == OS_EOK);
    stats = UdpStats(fixture);
    CHECK(stats.SendsCompleted == 1 && stats.SendsFailed == 0 && stats.SendsInFlight == 0);

    // An empty datagram is only the header.
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7001, 0));
    CheckDatagram(&fixture->Sent[1], g_ourAddress, g_peerAddress, 5000, 7001, 0);
    Stop(fixture);
}

// A datagram whose checksum adds up to zero is sent with 0xFFFF, since zero
// means "no checksum" in UDP. The adapter stores it, because the request says
// it is UDP.
static void
TestSendZeroChecksum(void)
{
    Fixture_t*          fixture = Start();
    NetPacketContext_t* packets = NetCoreGetPackets(fixture->Core);
    TestSocket_t        socket;
    NetAddress_t        any = Any4();
    NetAddress_t        peer = V4(g_peerAddress);
    NetPacketRef_t      payload = NET_PACKET_REF_INVALID;
    uint8_t             header[UDP_SIZE] = { 0 };
    uint8_t             bytes[2];
    uint32_t            sum;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));

    // Two payload bytes that bring the sum of everything else up to 0xFFFF.
    WriteBe16(&header[0], 5000);
    WriteBe16(&header[2], 7000);
    WriteBe16(&header[4], UDP_SIZE + 2);
    sum = AddWords(PseudoSum(g_ourAddress, g_peerAddress, UDP_SIZE + 2), header, UDP_SIZE);
    WriteBe16(bytes, (uint16_t)(0xFFFF - sum));
    CHECK_OK(NetPacketCreate(packets, 0, &payload));
    CHECK_OK(NetPacketAppendCopy(packets, &payload, bytes, sizeof(bytes)));
    CHECK_OK(NetPacketSeal(packets, &payload));
    CHECK_OK(NetUdpSocketSend(fixture->Modules.Udp, &socket.Ref, &peer, 7000, &payload, fixture->Now));

    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Checksum.Udp);
    CHECK(FillChecksum(&fixture->Sent[0]) == 0xFFFF);
    Stop(fixture);
}

// A connected socket sends to its peer from the source it was connected with,
// and keeps that source when the output engine would pick another one.
static void
TestSendConnected(void)
{
    Fixture_t*      fixture = Start();
    NetUdp_t*       udp = fixture->Modules.Udp;
    TestSocket_t      socket;
    NetAddressEntry_t first;
    NetAddressRef_t   second;
    NetAddress_t      peer = V4(g_peerAddress);
    NetAddress_t      ours = V4(g_ourAddress);
    NetPortTuple_t    tuple;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    fixture->Random = 1;
    CHECK_OK(NetUdpSocketConnect(udp, &socket.Ref, &peer, 7000, fixture->Now));
    tuple = GetTuple(fixture, &socket);
    CHECK(NetAddressEquals(&tuple.LocalAddress, &ours) && tuple.LocalPort == EPHEMERAL_FIRST + 1);
    CHECK(NetAddressEquals(&tuple.RemoteAddress, &peer) && tuple.RemotePort == 7000);

    // A connected socket sends without a destination, and refuses one.
    CHECK_OK(SendConnected(fixture, &socket, 3));
    CheckDatagram(&fixture->Sent[0], g_ourAddress, g_peerAddress, EPHEMERAL_FIRST + 1, 7000, 3);
    CHECK_STATUS(OS_EISCONNECTED, SendTo(fixture, &socket, g_peerAddress, 7000, 3));
    ClearSent(fixture);

    // The source stays when the address table changes. The second address
    // would be picked now, since the first one is gone, but the socket fails
    // instead of moving to it.
    CHECK_OK(NetAddressTableFindLocal(NetCoreGetAddresses(fixture->Core), &ours, &first));
    AddAddress(fixture, g_secondAddress, &second);
    CHECK_OK(NetAddressTableRemove(NetCoreGetAddresses(fixture->Core), &first.Self));
    CHECK_STATUS(OS_ENOENT, SendConnected(fixture, &socket, 3));
    CHECK(UdpStats(fixture).SendsRefused == 1);
    Stop(fixture);
}

// A socket bound to one address of this host sends from that address only.
static void
TestSendFromBoundAddress(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    NetAddressRef_t second;
    NetAddress_t    secondAddress = V4(g_secondAddress);

    AddAddress(fixture, g_secondAddress, &second);
    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &secondAddress, 6000));
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    CheckDatagram(&fixture->Sent[0], g_secondAddress, g_peerAddress, 6000, 7000, 4);

    // A wildcard socket gets the address that was added first.
    ClearSent(fixture);
    OpenSocket(fixture, &socket);
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    CheckDatagram(&fixture->Sent[0], g_ourAddress, g_peerAddress, EPHEMERAL_FIRST, 7000, 4);
    Stop(fixture);
}

// Connect chooses the source, narrows a wildcard to it, and can be done again.
static void
TestConnect(void)
{
    Fixture_t*      fixture = Start();
    NetUdp_t*       udp = fixture->Modules.Udp;
    TestSocket_t    socket;
    TestSocket_t    other;
    NetAddressRef_t second;
    NetAddress_t    any = Any4();
    NetAddress_t    ours = V4(g_ourAddress);
    NetAddress_t    secondAddress = V4(g_secondAddress);
    NetAddress_t    peer = V4(g_peerAddress);
    NetAddress_t    third = V4((uint8_t[4]) { 10, 0, 0, 3 });
    NetAddress_t    unrouted = V4((uint8_t[4]) { 192, 0, 2, 1 });
    NetAddress_t    six = { .Family = NET_FAMILY_IPV6, .Bytes = { 0x20, 0x01 } };
    NetAddress_t    malformed = peer;
    NetPortTuple_t  tuple;

    malformed.Bytes[4] = 1;
    AddAddress(fixture, g_secondAddress, &second);
    OpenSocket(fixture, &socket);
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketConnect(NULL, &socket.Ref, &peer, 7, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketConnect(udp, NULL, &peer, 7, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketConnect(udp, &socket.Ref, NULL, 7, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketConnect(udp, &socket.Ref, &peer, 0, fixture->Now));
    // A zero port is refused before a source is looked for.
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketConnect(udp, &socket.Ref, &unrouted, 0, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketConnect(udp, &socket.Ref, &any, 7, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketConnect(udp, &socket.Ref, &malformed, 7, fixture->Now));
    CHECK_STATUS(OS_EAFNOSUPPORT, NetUdpSocketConnect(udp, &socket.Ref, &six, 7, fixture->Now));
    // No route leads to the peer, so no source can be chosen.
    CHECK_STATUS(OS_ENETUNREACH, NetUdpSocketConnect(udp, &socket.Ref, &unrouted, 7, fixture->Now));
    CHECK(GetTuple(fixture, &socket).LocalAddress.Family == NET_FAMILY_NONE);

    // A wildcard socket is narrowed to the source chosen for the peer, and
    // keeps its port. The port is held on that address only.
    CHECK_OK(NetUdpSocketBind(udp, &socket.Ref, &any, 5000));
    CHECK_OK(NetUdpSocketConnect(udp, &socket.Ref, &peer, 7000, fixture->Now));
    tuple = GetTuple(fixture, &socket);
    CHECK(NetAddressEquals(&tuple.LocalAddress, &ours) && tuple.LocalPort == 5000);
    CHECK(NetAddressEquals(&tuple.RemoteAddress, &peer) && tuple.RemotePort == 7000);
    OpenSocket(fixture, &other);
    CHECK_STATUS(OS_EADDRINUSE, NetUdpSocketBind(udp, &other.Ref, &any, 5000));
    CHECK_OK(NetUdpSocketBind(udp, &other.Ref, &secondAddress, 5000));

    // A connected socket can connect to another peer, and keeps its source.
    CHECK_OK(NetUdpSocketConnect(udp, &socket.Ref, &third, 9, fixture->Now));
    tuple = GetTuple(fixture, &socket);
    CHECK(NetAddressEquals(&tuple.LocalAddress, &ours) && tuple.LocalPort == 5000);
    CHECK(NetAddressEquals(&tuple.RemoteAddress, &third) && tuple.RemotePort == 9);

    // A socket bound to an address keeps it, so the source must be that
    // address.
    CHECK_OK(NetUdpSocketConnect(udp, &other.Ref, &peer, 7000, fixture->Now));
    tuple = GetTuple(fixture, &other);
    CHECK(NetAddressEquals(&tuple.LocalAddress, &secondAddress) && tuple.LocalPort == 5000);
    Stop(fixture);
}

// An unbound socket that connects gets an ephemeral port that no bind and no
// other connection holds on its address, and stays unbound when none is free.
// The range of this test has two ports.
static void
TestConnectEphemeral(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetUdpConfig_t config;
    TestSocket_t   holder;
    TestSocket_t   first;
    TestSocket_t   second;
    NetAddress_t   peer = V4(g_peerAddress);
    NetAddress_t   any = Any4();
    NetUdpStats_t  stats;

    config = TestConfig(fixture);
    config.EphemeralLast = EPHEMERAL_FIRST + 1;
    StartWith(fixture, 0, &config);
    OpenSocket(fixture, &holder);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &holder.Ref, &any, 0));
    CHECK(GetTuple(fixture, &holder).LocalPort == EPHEMERAL_FIRST);

    OpenSocket(fixture, &first);
    CHECK_OK(NetUdpSocketConnect(fixture->Modules.Udp, &first.Ref, &peer, 7000, fixture->Now));
    CHECK(GetTuple(fixture, &first).LocalPort == EPHEMERAL_FIRST + 1);

    // Both ports are held, the second one by a connection to the same peer
    // from the same address.
    OpenSocket(fixture, &second);
    CHECK_STATUS(OS_EADDRINUSE, NetUdpSocketConnect(fixture->Modules.Udp, &second.Ref, &peer, 7001, fixture->Now));
    CHECK(GetTuple(fixture, &second).LocalAddress.Family == NET_FAMILY_NONE);
    stats = UdpStats(fixture);
    CHECK(stats.Sockets == 3);
    Stop(fixture);
}

// A socket that sends before it binds is bound to the wildcard and an
// ephemeral port first. A send that is wrong from the start leaves it unbound.
static void
TestImplicitBind(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetAddress_t   any = Any4();
    NetPortTuple_t tuple;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    CHECK_STATUS(OS_EINVALPARAMS, SendTo(fixture, &socket, g_peerAddress, 0, 4));
    CHECK_STATUS(OS_ENOTCONNECTED, SendConnected(fixture, &socket, 4));
    CHECK(GetTuple(fixture, &socket).LocalAddress.Family == NET_FAMILY_NONE);

    fixture->Random = 3;
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    tuple = GetTuple(fixture, &socket);
    CHECK(NetAddressEquals(&tuple.LocalAddress, &any) && tuple.LocalPort == EPHEMERAL_LAST);
    CHECK(tuple.RemoteAddress.Family == NET_FAMILY_NONE);
    CheckDatagram(&fixture->Sent[0], g_ourAddress, g_peerAddress, EPHEMERAL_LAST, 7000, 4);
    Stop(fixture);
}

// When no ephemeral port is free the implicit bind fails, and so does the
// send. The payload stays with the caller (SendTo checks that), and the
// socket stays unbound. The range of this test has one port.
static void
TestImplicitBindWithoutPorts(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetUdpConfig_t config;
    TestSocket_t   holder;
    TestSocket_t   socket;
    NetAddress_t   any = Any4();

    config = TestConfig(fixture);
    config.EphemeralLast = EPHEMERAL_FIRST;
    StartWith(fixture, 0, &config);
    OpenSocket(fixture, &holder);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &holder.Ref, &any, 0));
    OpenSocket(fixture, &socket);
    CHECK_STATUS(OS_EADDRINUSE, SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    CHECK(GetTuple(fixture, &socket).LocalAddress.Family == NET_FAMILY_NONE);
    CHECK(UdpStats(fixture).SendsRefused == 0 && fixture->SentCount == 0);
    Stop(fixture);
}

static void
TestSendChecks(void)
{
    Fixture_t*          fixture = Start();
    NetUdp_t*           udp = fixture->Modules.Udp;
    NetPacketContext_t* packets = NetCoreGetPackets(fixture->Core);
    TestSocket_t        socket;
    NetAddress_t        peer = V4(g_peerAddress);
    NetAddress_t        any = Any4();
    NetAddress_t        six = { .Family = NET_FAMILY_IPV6, .Bytes = { 0x20, 0x01 } };
    NetAddress_t        malformed = peer;
    NetPacketRef_t      payload = NET_PACKET_REF_INVALID;
    NetPacketRef_t      zero = NET_PACKET_REF_INVALID;
    NetPacketRef_t      released;
    NetPacketRef_t      copy;

    malformed.Bytes[4] = 1;
    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    payload = MakePayload(fixture, 4);
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSend(NULL, &socket.Ref, &peer, 7, &payload, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSend(udp, NULL, &peer, 7, &payload, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSend(udp, &socket.Ref, &peer, 7, NULL, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSend(udp, &socket.Ref, &peer, 7, &zero, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSend(udp, &socket.Ref, &any, 7, &payload, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSend(udp, &socket.Ref, &malformed, 7, &payload, fixture->Now));
    CHECK_STATUS(OS_EAFNOSUPPORT, NetUdpSocketSend(udp, &socket.Ref, &six, 7, &payload, fixture->Now));
    // A payload that was released already.
    released = MakePayload(fixture, 4);
    copy = released;
    CHECK_OK(NetPacketRelease(packets, &copy));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketSend(udp, &socket.Ref, &peer, 7, &released, fixture->Now));
    CHECK(GetTuple(fixture, &socket).LocalAddress.Family == NET_FAMILY_NONE);
    CHECK(UdpStats(fixture).SendsRefused == 0);

    // The output engine refuses a destination without a route, and a
    // datagram larger than the MTU of 1500 allows. The payload stays with the
    // caller.
    CHECK_STATUS(OS_ENETUNREACH, SendTo(fixture, &socket, (uint8_t[4]) { 192, 0, 2, 1 }, 7, 4));
    CHECK_STATUS(OS_EMSGSIZE, SendTo(fixture, &socket, g_peerAddress, 7, 1500 - IPV4_SIZE - UDP_SIZE + 1));
    CHECK(UdpStats(fixture).SendsRefused == 2);
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7, 1500 - IPV4_SIZE - UDP_SIZE));
    CHECK(UdpStats(fixture).SendsAccepted == 1);

    CHECK_OK(NetPacketRelease(packets, &payload));
    Stop(fixture);
}

// Counts the calls of the room function, and what UDP counted at the last one.
typedef struct Room {
    NetUdp_t* Udp;
    uint32_t  Calls;
    uint32_t  InFlight;
} Room_t;

static void
OnRoom(void* context)
{
    Room_t* room = context;

    room->Calls++;
    room->InFlight = NetUdpGetSendsInFlight(room->Udp);
}

// Sets the room function before the first socket is opened.
static void
WatchRoom(Fixture_t* fixture, Room_t* room)
{
    *room = (Room_t) { .Udp = fixture->Modules.Udp };
    NetUdpSetRoomFunction(fixture->Modules.Udp, OnRoom, room);
}

// Four datagrams of all sockets wait for one neighbor. A fifth takes the place
// of the oldest, which ends inside the send of the fifth with OS_EBUSY. Every
// datagram is counted for its own socket.
static void
TestSendQueueFull(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    TestSocket_t  other;
    NetUdpStats_t stats;
    Room_t        room;
    uint32_t      i;

    WatchRoom(fixture, &room);
    OpenSocket(fixture, &socket);
    OpenSocket(fixture, &other);
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 1000, 4));
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 1001, 4));
    CHECK_OK(SendTo(fixture, &other, g_peerAddress, 1002, 4));
    CHECK_OK(SendTo(fixture, &other, g_peerAddress, 1003, 4));
    CHECK(socket.CompletionCount == 0 && room.Calls == 0 && UdpStats(fixture).SendsInFlight == 4);

    CHECK_OK(SendTo(fixture, &other, g_peerAddress, 1004, 4));
    CHECK(socket.CompletionCount == 1 && socket.Statuses[0] == OS_EBUSY && other.CompletionCount == 0);
    CHECK(room.Calls == 1);
    stats = UdpStats(fixture);
    CHECK(stats.SendsAccepted == 5 && stats.SendsRefused == 0 && stats.SendsFailed == 1 && stats.SendsInFlight == 4);
    // Only the ARP request left so far.
    CHECK(fixture->SentCount == 1);

    // The waiting frames leave through the four control places of the bridge, and
    // the ARP request has one of them until it ends.
    FinishTransmits(fixture);

    // The peer answers, and the four that are left leave in order.
    AnswerArp(fixture);
    CHECK(fixture->SentCount == 5);
    for (i = 0; i < 4; i++) {
        CHECK(ReadBe16(&fixture->Sent[1 + i].Bytes[UDP_START + 2]) == 1001 + i);
    }
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 2 && socket.Statuses[1] == OS_EOK && other.CompletionCount == 3);
    stats = UdpStats(fixture);
    CHECK(stats.SendsCompleted == 4 && stats.SendsFailed == 1 && stats.SendsInFlight == 0);
    CHECK(room.Calls == 5 && room.InFlight == 0);
    Stop(fixture);
}

// A send that finds the bridge full is refused. Nothing is counted for it and
// its end is not reported. The end of any other datagram makes room.
static void
TestSendWithoutRoom(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    TestSocket_t  other;
    NetUdpStats_t stats;
    Room_t        room;
    uint32_t      i;

    WatchRoom(fixture, &room);
    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    OpenSocket(fixture, &other);
    CHECK_STATUS(OS_ENETUNREACH, SendTo(fixture, &socket, (uint8_t[4]) { 192, 0, 2, 1 }, 7, 4));
    CHECK(NetUdpGetSendsInFlight(fixture->Modules.Udp) == 0);
    for (i = 0; i < UDP_PLACES; i++) {
        CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7, 4));
    }
    CHECK_STATUS(OS_EBUSY, SendTo(fixture, &other, g_peerAddress, 7, 4));
    CHECK_STATUS(OS_EBUSY, SendBytesTo(fixture, &other, g_peerAddress, 7, 4, 2));
    stats = UdpStats(fixture);
    CHECK(stats.SendsAccepted == UDP_PLACES && stats.SendsRefused == 3 && stats.SendsInFlight == UDP_PLACES);
    CHECK(NetUdpGetSendsInFlight(fixture->Modules.Udp) == UDP_PLACES && room.Calls == 0);

    // The count is right when the room function runs.
    FinishOne(fixture);
    CHECK(room.Calls == 1 && room.InFlight == UDP_PLACES - 1 && socket.CompletionCount == 1);
    CHECK_OK(SendTo(fixture, &other, g_peerAddress, 7, 4));
    FinishTransmits(fixture);
    CHECK(other.CompletionCount == 1 && other.Statuses[0] == OS_EOK && room.Calls == UDP_PLACES + 1);
    Stop(fixture);
}

static void
TestReceive(void)
{
    Fixture_t*          fixture = Start();
    TestSocket_t        socket;
    NetAddress_t        any = Any4();
    NetAddress_t        ours = V4(g_ourAddress);
    NetAddress_t        peer = V4(g_peerAddress);
    const Received_t*   received;
    NetUdpStats_t       stats;
    NetIpv4Stats_t      ipv4;
    uint8_t             frame[MAX_FRAME];
    uint8_t             payload[16] = { 'h', 'e', 'l', 'l', 'o', 9, 9, 9 };
    uint32_t            length;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));

    length = MakeDatagram(frame, 7000, 5000, payload, 5);
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 1);
    received = &socket.Datagrams[0];
    CHECK(received->Length == 5 && memcmp(received->Bytes, "hello", 5) == 0);
    CHECK(NetAddressEquals(&received->Datagram.Source, &peer) && received->Datagram.SourcePort == 7000);
    CHECK(NetAddressEquals(&received->Datagram.Destination, &ours) && received->Datagram.DestinationPort == 5000);
    CHECK(NetInterfaceRefEquals(&received->Datagram.Interface, &fixture->Interface));
    CHECK(BuffersInFlight(fixture) == 0);

    // Bytes after the length of the datagram belong to nobody. The datagram
    // claims 5 of the 8 payload bytes, and its checksum covers those.
    {
        uint8_t segment[MAX_FRAME];

        length = MakeSegment(segment, g_peerAddress, g_ourAddress, 7000, 5000, payload, 8, UDP_SIZE + 5);
        length = MakeIpv4(frame, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, segment, length);
    }
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 2 && socket.Datagrams[1].Length == 5);
    CHECK(memcmp(socket.Datagrams[1].Bytes, "hello", 5) == 0);

    // An empty datagram, and one without a checksum, which IPv4 allows.
    length = MakeDatagram(frame, 7000, 5000, payload, 0);
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 3 && socket.Datagrams[2].Length == 0);
    length = MakeDatagram(frame, 7000, 5000, payload, 5);
    WriteBe16(&frame[UDP_START + 6], 0);
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 4);

    stats = UdpStats(fixture);
    CHECK(stats.Received == 4 && stats.Delivered == 4 && stats.ReceiveLeaks == 0);
    // UDP released every frame it was given, so IPv4 had none to clean up.
    NetIpv4GetStats(fixture->Modules.Ipv4, &ipv4);
    CHECK(ipv4.Delivered == 4 && ipv4.HandlerLeaks == 0);
    Stop(fixture);
}

// A socket that keeps a payload keeps the receive buffer of the adapter, and
// one that leaves the payload behind has it released for it.
static void
TestReceivePayloadRelease(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    NetAddress_t  any = Any4();
    uint8_t       frame[MAX_FRAME];
    uint8_t       payload[4] = { 1, 2, 3, 4 };
    uint32_t      length;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));

    socket.Mode = RECEIVE_KEEP;
    length = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(BuffersInFlight(fixture) == 1 && NetPacketRefIsValid(&socket.Kept));
    // The buffer goes back to the adapter once the last view of it is gone.
    CHECK_OK(NetPacketRelease(NetCoreGetPackets(fixture->Core), &socket.Kept));
    Drain(fixture);
    CHECK(BuffersInFlight(fixture) == 0);

    socket.Mode = RECEIVE_LEAVE;
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 2 && UdpStats(fixture).ReceiveLeaks == 1);
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
}

static void
TestReceiveDrops(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    NetAddress_t  any = Any4();
    NetUdpStats_t stats;
    uint8_t       frame[MAX_FRAME];
    uint8_t       segment[MAX_FRAME];
    uint8_t       payload[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uint32_t      length;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));

    // Shorter than the header, once with the padding of a short Ethernet
    // frame after it and once without.
    length = MakeSegment(segment, g_peerAddress, g_ourAddress, 7000, 5000, payload, 0, UDP_SIZE);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, segment, UDP_SIZE - 1);
    Offer(fixture, frame, length);
    Offer(fixture, frame, UDP_START + UDP_SIZE - 1);
    // A length field below the header, and one beyond the IPv4 payload.
    length = MakeSegment(segment, g_peerAddress, g_ourAddress, 7000, 5000, payload, 4, UDP_SIZE - 1);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, segment, length);
    Offer(fixture, frame, length);
    length = MakeSegment(segment, g_peerAddress, g_ourAddress, 7000, 5000, payload, 4, UDP_SIZE + 5);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, segment, length);
    Offer(fixture, frame, length);
    // A changed byte of the payload.
    length = MakeDatagram(frame, 7000, 5000, payload, 8);
    frame[UDP_START + UDP_SIZE + 3] ^= 0x10;
    Offer(fixture, frame, length);
    // A changed address of the pseudo-header: the checksum was made for
    // another destination.
    length = MakeSegment(segment, g_peerAddress, g_secondAddress, 7000, 5000, payload, 8, UDP_SIZE + 8);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, segment, length);
    Offer(fixture, frame, length);

    stats = UdpStats(fixture);
    CHECK(stats.Received == 6 && stats.Delivered == 0 && socket.DatagramCount == 0);
    CHECK(stats.Dropped[NET_UDP_DROP_LENGTH] == 4 && stats.Dropped[NET_UDP_DROP_CHECKSUM] == 2);
    CHECK(stats.Dropped[NET_UDP_DROP_NO_SOCKET] == 0 && stats.Dropped[NET_UDP_DROP_INTERNAL] == 0);
    // None of them gets an ICMP error.
    CHECK(fixture->SentCount == 0 && IcmpStats(fixture).ErrorsAccepted == 0);
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
}

// The adapter's checksum result is used when it has one: a verified checksum
// is trusted, and a sum of the frame replaces the software sum.
static void
TestReceiveAdapterChecksum(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    NetAddress_t  any = Any4();
    NetUdpStats_t stats;
    uint8_t       frame[MAX_FRAME];
    uint8_t       payload[5] = { 1, 2, 3, 4, 5 };
    uint32_t      length;
    uint16_t      sum;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));

    // The device verified it, so a wrong checksum is not checked again.
    length = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));
    frame[UDP_START + 6] ^= 0x01;
    OfferWithChecksum(fixture, frame, length, CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED, 0);
    CHECK(socket.DatagramCount == 1);

    // The sum of everything after the Ethernet header, padding included. With
    // the right sum the datagram passes, and with a wrong one it does not,
    // although its bytes are right.
    length = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));
    sum = (uint16_t)AddWords(0, &frame[ETHERNET_SIZE], length - ETHERNET_SIZE);
    OfferWithChecksum(fixture, frame, length, CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE, sum);
    CHECK(socket.DatagramCount == 2);
    OfferWithChecksum(fixture, frame, length, CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE,
                      (uint16_t)(sum + 1));
    CHECK(socket.DatagramCount == 2);

    // Without a result the datagram is summed here.
    frame[UDP_START + 6] ^= 0x01;
    OfferWithChecksum(fixture, frame, length, 0, 0);
    CHECK(socket.DatagramCount == 2);

    stats = UdpStats(fixture);
    CHECK(stats.Delivered == 2 && stats.Dropped[NET_UDP_DROP_CHECKSUM] == 2);
    Stop(fixture);
}

// A connected socket only takes datagrams from its peer.
static void
TestReceiveConnected(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    NetAddress_t  any = Any4();
    NetAddress_t  peer = V4(g_peerAddress);
    uint8_t       frame[MAX_FRAME];
    uint8_t       payload[4] = { 1, 2, 3, 4 };
    uint32_t      length;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));
    CHECK_OK(NetUdpSocketConnect(fixture->Modules.Udp, &socket.Ref, &peer, 7000, fixture->Now));

    length = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 1);
    length = MakeDatagram(frame, 7001, 5000, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 1 && UdpStats(fixture).Dropped[NET_UDP_DROP_NO_SOCKET] == 1);
    Stop(fixture);
}

// A datagram for a port without a socket is answered with ICMP port
// unreachable, which quotes its IPv4 header and its UDP header.
static void
TestPortUnreachable(void)
{
    Fixture_t*     fixture = Start();
    NetIcmpStats_t icmp;
    SentFrame_t*   sent;
    const uint8_t* ip;
    const uint8_t* message;
    uint8_t        frame[MAX_FRAME];
    uint8_t        payload[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    uint32_t       length;

    LearnPeer(fixture);
    length = MakeDatagram(frame, 7000, 9999, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(UdpStats(fixture).Dropped[NET_UDP_DROP_NO_SOCKET] == 1);
    CHECK(fixture->SentCount == 1 && BuffersInFlight(fixture) == 0);

    sent = &fixture->Sent[0];
    ip = &sent->Bytes[ETHERNET_SIZE];
    message = &ip[IPV4_SIZE];
    CHECK(sent->Length == UDP_START + 8 + IPV4_SIZE + UDP_SIZE);
    CHECK(ip[9] == NET_IP_PROTOCOL_ICMP);
    CHECK(memcmp(&ip[12], g_ourAddress, 4) == 0 && memcmp(&ip[16], g_peerAddress, 4) == 0);
    CHECK(message[0] == 3 && message[1] == 3 && Checksum(message, 8 + IPV4_SIZE + UDP_SIZE) == 0);
    CHECK(message[4] == 0 && message[5] == 0 && message[6] == 0 && message[7] == 0);
    CHECK(memcmp(&message[8], &frame[ETHERNET_SIZE], IPV4_SIZE + UDP_SIZE) == 0);
    icmp = IcmpStats(fixture);
    CHECK(icmp.ErrorsAccepted == 1);
    FinishTransmits(fixture);
    CHECK(IcmpStats(fixture).ErrorsSent == 1);
    Stop(fixture);
}

// Without a descriptor for the payload the datagram is dropped. The stack has
// eight descriptors, one for control packets. The socket keeps every payload
// it gets, until the frame takes the last free descriptor and no view of it
// can be made.
static void
TestReceiveWithoutDescriptors(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetUdpConfig_t config;
    TestSocket_t   socket;
    NetPacketRef_t kept[8];
    NetAddress_t   any = Any4();
    uint8_t        frame[MAX_FRAME];
    uint8_t        payload[4] = { 1, 2, 3, 4 };
    uint32_t       length;
    uint32_t       count = 0;
    uint32_t       i;

    config = TestConfig(fixture);
    StartWith(fixture, 8, &config);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));
    length = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));

    socket.Mode = RECEIVE_KEEP;
    while (UdpStats(fixture).Dropped[NET_UDP_DROP_NO_BUFFERS] == 0) {
        CHECK(count < 8);
        Offer(fixture, frame, length);
        if (NetPacketRefIsValid(&socket.Kept)) {
            kept[count++] = socket.Kept;
            socket.Kept = NET_PACKET_REF_INVALID;
        }
    }
    CHECK(count > 0 && socket.DatagramCount == count && UdpStats(fixture).Delivered == count);
    for (i = 0; i < count; i++) {
        CHECK_OK(NetPacketRelease(NetCoreGetPackets(fixture->Core), &kept[i]));
    }
    Drain(fixture);
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
}

// A closed socket leaves the port table and gives its record back at once,
// although a datagram of it waits for ARP. UDP counts that datagram until it ends
// and reports room then. Its end is not reported to the closed socket.
static void
TestCloseWithSendsInFlight(void)
{
    Fixture_t*     fixture = Start();
    NetUdp_t*      udp = fixture->Modules.Udp;
    TestSocket_t   socket;
    TestSocket_t   other;
    NetAddress_t   any = Any4();
    NetUdpStats_t  stats;
    Room_t         room;
    uint8_t        frame[MAX_FRAME];
    uint8_t        payload[4] = { 1, 2, 3, 4 };
    uint32_t       length;

    WatchRoom(fixture, &room);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(udp, &socket.Ref, &any, 5000));
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    CHECK_OK(NetUdpSocketClose(udp, &socket.Ref));
    stats = UdpStats(fixture);
    CHECK(stats.Sockets == 0 && stats.SendsInFlight == 1 && stats.SendsFailed == 0);
    CHECK(room.Calls == 0);
    CHECK_STATUS(OS_ENOENT, SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketClose(udp, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketBind(udp, &socket.Ref, &any, 5001));

    // The port is free, and a datagram for it finds no socket.
    length = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 0 && UdpStats(fixture).Dropped[NET_UDP_DROP_NO_SOCKET] == 1);
    OpenSocket(fixture, &other);
    CHECK_OK(NetUdpSocketBind(udp, &other.Ref, &any, 5000));

    // The peer answers ARP, and the datagram leaves.
    AnswerArp(fixture);
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 0 && other.CompletionCount == 0);
    CHECK(room.Calls == 1 && room.InFlight == 0);
    stats = UdpStats(fixture);
    CHECK(stats.SendsCompleted == 1 && stats.SendsInFlight == 0 && stats.Sockets == 1);
    Stop(fixture);
}

// A new socket gets the slot of a closed one while two datagrams of the closed
// one are under way. Their results do not reach the new socket. Its own does.
static void
TestSlotUsedAgain(void)
{
    Fixture_t*    fixture = Start();
    NetUdp_t*     udp = fixture->Modules.Udp;
    TestSocket_t  closed;
    TestSocket_t  next;
    NetUdpStats_t stats;

    LearnPeer(fixture);
    OpenSocket(fixture, &closed);
    CHECK_OK(SendTo(fixture, &closed, g_peerAddress, 7000, 4));
    CHECK_OK(SendTo(fixture, &closed, g_peerAddress, 7000, 4));
    CHECK_OK(NetUdpSocketClose(udp, &closed.Ref));
    OpenSocket(fixture, &next);
    CHECK(next.Ref.Slot == closed.Ref.Slot && next.Ref.Generation != closed.Ref.Generation);
    CHECK_OK(SendTo(fixture, &next, g_peerAddress, 7001, 4));
    CHECK(fixture->SentCount == 3 && UdpStats(fixture).SendsInFlight == 3);

    FinishOne(fixture);
    FinishOne(fixture);
    stats = UdpStats(fixture);
    CHECK(stats.SendsCompleted == 2 && stats.SendsInFlight == 1);
    CHECK(closed.CompletionCount == 0 && next.CompletionCount == 0);
    FinishOne(fixture);
    stats = UdpStats(fixture);
    CHECK(stats.SendsCompleted == 3 && stats.SendsInFlight == 0);
    CHECK(closed.CompletionCount == 0 && next.CompletionCount == 1 && next.Statuses[0] == OS_EOK);
    Stop(fixture);
}

// The placeholder random source is splitmix64. From a state of zero it gives
// the high halves of the first values of the published sequence.
static void
TestPlaceholderRandom(void)
{
    NetRandom_t random = { .State = 0 };

    CHECK(NetRandomNext(&random) == 0xE220A839U);
    CHECK(NetRandomNext(&random) == 0x6E789E6AU);
    CHECK(NetRandomNext(&random) == 0x06C45D18U);
}

// The completion of a datagram can run inside the send of another one, so it
// only marks work. The datagram that was marked is sent after that.
typedef struct Resender {
    TestSocket_t Socket;
    uint32_t     Marked;
} Resender_t;

static void
MarkSendCompleted(void* context, oserr_t status)
{
    Resender_t* resender = context;

    SocketSendCompleted(&resender->Socket, status);
    if (status == OS_EBUSY) {
        resender->Marked++;
    }
}

static void
TestSendAfterCompletion(void)
{
    Fixture_t*       fixture = Start();
    Resender_t       resender;
    NetUdpHandlers_t handlers = { .Context = &resender, .Receive = SocketReceive, .SendCompleted = MarkSendCompleted };
    uint32_t         i;

    memset(&resender, 0, sizeof(resender));
    CHECK_OK(NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &resender.Socket.Ref));
    for (i = 0; i < 5; i++) {
        CHECK_OK(SendTo(fixture, &resender.Socket, g_peerAddress, 1000 + i, 4));
    }
    // The fifth send reported the end of the first datagram.
    CHECK(resender.Marked == 1 && UdpStats(fixture).SendsInFlight == 4);

    // The waiting frames leave through the four control places of the bridge, and
    // the ARP request has one of them until it ends.
    FinishTransmits(fixture);
    AnswerArp(fixture);
    CHECK_OK(SendTo(fixture, &resender.Socket, g_peerAddress, 1000, 4));
    CHECK(fixture->SentCount == 6 && ReadBe16(&fixture->Sent[5].Bytes[UDP_START + 2]) == 1000);
    FinishTransmits(fixture);
    CHECK(resender.Socket.CompletionCount == 6 && UdpStats(fixture).SendsInFlight == 0);
    Stop(fixture);
}

// The shutdown of the stack ends a datagram that waits for ARP, and the open
// socket hears of it. After that the module refuses new work.
static void
TestQuiesce(void)
{
    Fixture_t*        fixture = Start();
    NetUdp_t*         udp = fixture->Modules.Udp;
    TestSocket_t      socket;
    TestSocket_t      bound;
    NetAddress_t      any = Any4();
    NetAddress_t      peer = V4(g_peerAddress);
    NetUdpStats_t     stats;
    NetUdpSocketRef_t ref;
    NetUdpHandlers_t  handlers = {
        .Context = &socket, .Receive = SocketReceive, .SendCompleted = SocketSendCompleted
    };

    OpenSocket(fixture, &socket);
    OpenSocket(fixture, &bound);
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    // The ARP request for the peer has left. Only the datagram waits.
    FinishTransmits(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(socket.CompletionCount == 1 && socket.Statuses[0] == OS_ECANCELLED);
    stats = UdpStats(fixture);
    CHECK(stats.SendsFailed == 1 && stats.SendsInFlight == 0);

    CHECK_STATUS(OS_ENOTCONNECTED, NetUdpSocketOpen(udp, &handlers, &ref));
    CHECK_STATUS(OS_ENOTCONNECTED, NetUdpSocketBind(udp, &bound.Ref, &any, 5000));
    CHECK_STATUS(OS_ENOTCONNECTED, NetUdpSocketConnect(udp, &bound.Ref, &peer, 7, fixture->Now));
    CHECK_STATUS(OS_ENOTCONNECTED, SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    // A socket that never sent is not bound by a refused send.
    CHECK_STATUS(OS_ENOTCONNECTED, SendTo(fixture, &bound, g_peerAddress, 7000, 4));
    CHECK(GetTuple(fixture, &bound).LocalAddress.Family == NET_FAMILY_NONE);
    // Closing still works.
    CHECK_OK(NetUdpSocketClose(udp, &socket.Ref));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// A datagram of a closed socket that waits for ARP is ended by the shutdown. The
// stack is only idle after that.
static void
TestShutdownWithClosedSocket(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;

    OpenSocket(fixture, &socket);
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    CHECK_OK(NetUdpSocketClose(fixture->Modules.Udp, &socket.Ref));
    FinishTransmits(fixture);
    CHECK(UdpStats(fixture).Sockets == 0 && UdpStats(fixture).SendsFailed == 0);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(socket.CompletionCount == 0);
    CHECK(UdpStats(fixture).SendsFailed == 1 && UdpStats(fixture).SendsInFlight == 0);
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

typedef struct CapturedModule {
    NetModule_t Module;
    uint32_t    Count;
} CapturedModule_t;

// See NetModuleServices_t.AddModule. Keeps a copy of the module.
static oserr_t
CaptureModule(void* context, const NetModule_t* module, uint32_t* moduleOut)
{
    CapturedModule_t* captured = context;

    captured->Module = *module;
    captured->Count++;
    if (moduleOut != NULL) {
        *moduleOut = 0;
    }
    return OS_EOK;
}

static uint32_t
CaptureRandom(void* context)
{
    return 0;
}

// UDP is idle when every datagram has ended, also that of a closed socket. The
// module is kept by the test here, so its functions can be called while a
// datagram is on its way.
static void
TestIsIdle(void)
{
    static const NetArpConfig_t arpConfig = {
        .MaxNeighbors = 4, .MaxRequests = 2, .RetryNanoseconds = SECOND,
        .ReachableNanoseconds = 60 * SECOND, .UnreachableNanoseconds = 3 * SECOND
    };
    static const NetIcmpConfig_t icmpConfig = {
        .HopLimit = 64, .ErrorsPerSecond = 1000, .ErrorBurst = 100
    };
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    NetModuleServices_t capturing;
    CapturedModule_t    captured;
    NetUdpConfig_t      config;
    TestSocket_t        socket;
    NetUdpSocketRef_t   ref;
    NetUdpHandlers_t    handlers = {
        .Context = &socket, .Receive = SocketReceive, .SendCompleted = SocketSendCompleted
    };

    config = TestConfig(fixture);
    CreateStack(fixture, 0);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetArpAdd(&services, &arpConfig, &fixture->Modules.Arp));
    CHECK_OK(NetIpv4Add(&services, &fixture->Modules.Ipv4));
    CHECK_OK(NetIcmpAdd(&services, fixture->Modules.Ipv4, &icmpConfig, &fixture->Modules.Icmp));
    memset(&captured, 0, sizeof(captured));
    capturing = services;
    capturing.CoreContext = &captured;
    capturing.AddModule = CaptureModule;
    capturing.Random = CaptureRandom;
    CHECK_OK(NetUdpAdd(&capturing, fixture->Modules.Ipv4, fixture->Modules.Icmp, &config, &fixture->Modules.Udp));
    CHECK(captured.Count == 1 && captured.Module.IsIdle != NULL && captured.Module.Quiesce != NULL);
    AttachAdapter(fixture);
    LearnPeer(fixture);

    OpenSocket(fixture, &socket);
    CHECK(captured.Module.IsIdle(captured.Module.Context));
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    CHECK(!captured.Module.IsIdle(captured.Module.Context));
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 1 && captured.Module.IsIdle(captured.Module.Context));

    // The result of the datagram still comes to the module after the close.
    CHECK_OK(SendTo(fixture, &socket, g_peerAddress, 7000, 4));
    CHECK_OK(NetUdpSocketClose(fixture->Modules.Udp, &socket.Ref));
    CHECK(UdpStats(fixture).Sockets == 0 && !captured.Module.IsIdle(captured.Module.Context));
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 1 && captured.Module.IsIdle(captured.Module.Context));

    captured.Module.Quiesce(captured.Module.Context);
    CHECK_STATUS(OS_ENOTCONNECTED, NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &ref));

    // The stack never had the module, so it is freed here, after the stack.
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    captured.Module.Destroy(captured.Module.Context);
    free(fixture);
}

// A datagram from memory goes straight into the frame when it can be sent at
// once. No packet is made for it, and the spans are read in order.
static void
TestSendBytes(void)
{
    Fixture_t*    fixture = Start();
    NetUdp_t*     udp = fixture->Modules.Udp;
    TestSocket_t  socket;
    NetAddress_t  any = Any4();
    NetAddress_t  peer = V4(g_peerAddress);
    NetUdpSpan_t  empty = { .Data = NULL, .Length = 0 };
    NetUdpStats_t stats;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(udp, &socket.Ref, &any, 5000));

    CHECK_OK(SendBytesTo(fixture, &socket, g_peerAddress, 7000, 37, 11));
    CHECK(fixture->SentCount == 1 && PacketsInUse(fixture) == 0);
    CheckDatagram(&fixture->Sent[0], g_ourAddress, g_peerAddress, 5000, 7000, 37);
    stats = UdpStats(fixture);
    CHECK(stats.SendsAccepted == 1 && stats.SendsInFlight == 1);
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 1 && socket.Statuses[0] == OS_EOK);

    // All of it in the second span, and all of it in the first.
    CHECK_OK(SendBytesTo(fixture, &socket, g_peerAddress, 7000, 9, 0));
    CheckDatagram(&fixture->Sent[1], g_ourAddress, g_peerAddress, 5000, 7000, 9);
    CHECK_OK(SendBytesTo(fixture, &socket, g_peerAddress, 7000, 9, 9));
    CheckDatagram(&fixture->Sent[2], g_ourAddress, g_peerAddress, 5000, 7000, 9);
    FinishTransmits(fixture);

    // An empty datagram, with no spans or with an empty one.
    CHECK_OK(NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7001, NULL, 0, fixture->Now));
    CheckDatagram(&fixture->Sent[3], g_ourAddress, g_peerAddress, 5000, 7001, 0);
    CHECK_OK(NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7001, &empty, 1, fixture->Now));
    CheckDatagram(&fixture->Sent[4], g_ourAddress, g_peerAddress, 5000, 7001, 0);
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 5);

    // A connected socket sends from memory without a destination.
    CHECK_OK(NetUdpSocketConnect(udp, &socket.Ref, &peer, 7002, fixture->Now));
    CHECK_OK(SendBytesTo(fixture, &socket, NULL, 0, 20, 5));
    CheckDatagram(&fixture->Sent[5], g_ourAddress, g_peerAddress, 5000, 7002, 20);
    CHECK_STATUS(OS_EISCONNECTED, SendBytesTo(fixture, &socket, g_peerAddress, 7002, 4, 2));
    CHECK(PacketsInUse(fixture) == 0);
    Stop(fixture);
}

// A datagram from memory that waits for ARP is copied into a packet before
// the call returns. The memory of the caller is overwritten right after, and
// the datagram still leaves with its own bytes.
static void
TestSendBytesWaits(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    NetAddress_t  any = Any4();
    NetUdpStats_t stats;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 5000));
    CHECK_OK(SendBytesTo(fixture, &socket, g_peerAddress, 7000, 30, 17));
    // Only the ARP request left, and the datagram keeps one packet.
    CHECK(fixture->SentCount == 1 && PacketsInUse(fixture) == 1);
    stats = UdpStats(fixture);
    CHECK(stats.SendsAccepted == 1 && stats.SendsInFlight == 1);

    AnswerArp(fixture);
    CHECK(fixture->SentCount == 2);
    CheckDatagram(&fixture->Sent[1], g_ourAddress, g_peerAddress, 5000, 7000, 30);
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 1 && socket.Statuses[0] == OS_EOK && PacketsInUse(fixture) == 0);
    Stop(fixture);
}

// The checks of NetUdpSocketSendBytes come before anything is read.
static void
TestSendBytesChecks(void)
{
    static uint8_t large[NET_UDP_MAX_PAYLOAD + 1];
    Fixture_t*    fixture = Start();
    NetUdp_t*     udp = fixture->Modules.Udp;
    TestSocket_t  socket;
    NetAddress_t  peer = V4(g_peerAddress);
    uint8_t       bytes[4] = { 1, 2, 3, 4 };
    NetUdpSpan_t  spans[3] = {
        { .Data = bytes, .Length = 1 }, { .Data = bytes, .Length = 1 }, { .Data = bytes, .Length = 1 }
    };
    NetUdpSpan_t  noData = { .Data = NULL, .Length = 4 };
    NetUdpSpan_t  halves[2] = {
        { .Data = large, .Length = NET_UDP_MAX_PAYLOAD / 2 + 1 }, { .Data = large, .Length = NET_UDP_MAX_PAYLOAD / 2 + 1 }
    };
    NetUdpSpan_t  most = { .Data = large, .Length = NET_UDP_MAX_PAYLOAD };
    NetUdpSpan_t  tooMany = { .Data = large, .Length = NET_UDP_MAX_PAYLOAD + 1 };
    NetUdpSpan_t  huge[2] = { { .Data = large, .Length = UINT32_MAX }, { .Data = large, .Length = 2 } };

    LearnPeer(fixture);
    OpenSocket(fixture, &socket);
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSendBytes(NULL, &socket.Ref, &peer, 7, spans, 1, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSendBytes(udp, NULL, &peer, 7, spans, 1, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7, spans, 3, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7, NULL, 1, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7, &noData, 1, fixture->Now));
    CHECK_STATUS(OS_EMSGSIZE, NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7, &tooMany, 1, fixture->Now));
    CHECK_STATUS(OS_EMSGSIZE, NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7, halves, 2, fixture->Now));
    CHECK_STATUS(OS_EMSGSIZE, NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7, huge, 2, fixture->Now));
    CHECK_STATUS(OS_ENOTCONNECTED, NetUdpSocketSendBytes(udp, &socket.Ref, NULL, 7, spans, 1, fixture->Now));
    // None of these reached the socket or the output engine.
    CHECK(GetTuple(fixture, &socket).LocalAddress.Family == NET_FAMILY_NONE);
    CHECK(UdpStats(fixture).SendsRefused == 0);

    // The largest payload passes the checks of the module, and the output
    // engine refuses it for the MTU of 1500 without reading it.
    CHECK_STATUS(OS_EMSGSIZE, NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7, &most, 1, fixture->Now));
    CHECK(UdpStats(fixture).SendsRefused == 1 && fixture->SentCount == 0);

    // A stale socket.
    CHECK_OK(NetUdpSocketClose(udp, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketSendBytes(udp, &socket.Ref, &peer, 7, spans, 1, fixture->Now));
    Stop(fixture);
}

// A datagram from memory that has to wait while the packet layer has no
// descriptor cannot be kept. It is refused before the call returns.
static void
TestSendBytesWithoutDescriptors(void)
{
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetPacketContext_t* packets;
    NetUdpConfig_t      config;
    TestSocket_t        socket;
    NetPacketRef_t      held[8];
    uint32_t            count = 0;
    uint32_t            i;

    config = TestConfig(fixture);
    StartWith(fixture, 8, &config);
    packets = NetCoreGetPackets(fixture->Core);
    OpenSocket(fixture, &socket);
    for (count = 0; count < 8; count++) {
        held[count] = NET_PACKET_REF_INVALID;
        if (NetPacketCreate(packets, 0, &held[count]) != OS_EOK) {
            break;
        }
    }
    CHECK(count > 0 && count < 8);

    CHECK_STATUS(OS_EBUSY, SendBytesTo(fixture, &socket, g_peerAddress, 7000, 10, 4));
    CHECK(UdpStats(fixture).SendsRefused == 1 && UdpStats(fixture).SendsInFlight == 0);
    for (i = 0; i < count; i++) {
        CHECK_OK(NetPacketRelease(packets, &held[i]));
    }

    // The same datagram now waits.
    CHECK_OK(SendBytesTo(fixture, &socket, g_peerAddress, 7000, 10, 4));
    AnswerArp(fixture);
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 1 && socket.Statuses[0] == OS_EOK);
    Stop(fixture);
}

// A broadcast needs permission, which a socket gets with
// NetUdpSocketSetBroadcast (SO_BROADCAST). A datagram pinned to an interface
// with NetUdpSocketSendBytesOn needs it too. Without it the output engine
// refuses a datagram, and a connect, to 255.255.255.255 and to the directed
// broadcast 10.0.0.255 of the subnet of 10.0.0.1/24 with OS_EPERMISSIONS,
// which POSIX reports as EACCES. With it both go to the Ethernet broadcast
// address, without ARP.
static void
TestBroadcastSend(void)
{
    Fixture_t*        fixture = Start();
    NetUdp_t*         udp = fixture->Modules.Udp;
    TestSocket_t      socket;
    NetAddress_t      any = Any4();
    NetAddress_t      broadcast = V4(g_broadcastAddress);
    NetAddress_t      directed = V4(g_directedAddress);
    NetUdpSocketRef_t stale;
    NetInterfaceRef_t staleInterface = { .Slot = 0, .Generation = 0 };
    uint8_t           bytes[4] = { 1, 2, 3, 4 };
    NetUdpSpan_t      span = { .Data = bytes, .Length = sizeof(bytes) };
    NetArpStats_t     arp;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(udp, &socket.Ref, &any, 68));
    stale = socket.Ref;
    stale.Generation++;
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSetBroadcast(udp, &socket.Ref, (enum NetUdpBroadcast)2));
    CHECK_STATUS(OS_ENOENT, NetUdpSocketSetBroadcast(udp, &stale, NET_UDP_BROADCAST_ALLOWED));

    // A pinned send needs an interface. The limited broadcast uses the route
    // that the stack added with the interface.
    CHECK_STATUS(OS_EINVALPARAMS, NetUdpSocketSendBytesOn(udp, &socket.Ref, NULL,
                                                          NET_OUTPUT_UNSPECIFIED_SOURCE_FALLBACK, &broadcast, 67,
                                                          &span, 1, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, SendBytesOn(fixture, &socket, &staleInterface, g_broadcastAddress, 67, 4));

    // Without permission: refused for a payload in memory, for a packet, for
    // a pinned datagram and for a connect, to both kinds of broadcast.
    // Nothing is sent, and ARP does not ask for 10.0.0.255.
    CHECK_STATUS(OS_EPERMISSIONS, NetUdpSocketSendBytes(udp, &socket.Ref, &broadcast, 67, &span, 1,
                                                        fixture->Now));
    CHECK_STATUS(OS_EPERMISSIONS, SendBytesOn(fixture, &socket, &fixture->Interface, g_broadcastAddress, 67, 4));
    CHECK_STATUS(OS_EPERMISSIONS, SendTo(fixture, &socket, g_broadcastAddress, 67, 4));
    CHECK_STATUS(OS_EPERMISSIONS, NetUdpSocketConnect(udp, &socket.Ref, &broadcast, 67, fixture->Now));
    CHECK_STATUS(OS_EPERMISSIONS, SendBytesTo(fixture, &socket, g_directedAddress, 67, 4, 2));
    CHECK_STATUS(OS_EPERMISSIONS, SendTo(fixture, &socket, g_directedAddress, 67, 4));
    CHECK_STATUS(OS_EPERMISSIONS, NetUdpSocketConnect(udp, &socket.Ref, &directed, 67, fixture->Now));
    CHECK(GetTuple(fixture, &socket).RemoteAddress.Family == NET_FAMILY_NONE);
    CHECK(fixture->SentCount == 0 && UdpStats(fixture).SendsAccepted == 0);

    // With SO_BROADCAST a pinned datagram leaves from the address of the
    // interface.
    CHECK_OK(NetUdpSocketSetBroadcast(udp, &socket.Ref, NET_UDP_BROADCAST_ALLOWED));
    CHECK_OK(SendBytesOn(fixture, &socket, &fixture->Interface, g_broadcastAddress, 67, 4));
    CHECK(fixture->SentCount == 1);
    CheckDatagramTo(&fixture->Sent[0], g_broadcastLink, g_ourAddress, g_broadcastAddress, 68, 67, 4);
    FinishTransmits(fixture);

    // Unpinned, both kinds leave to the Ethernet broadcast address.
    CHECK_OK(SendBytesTo(fixture, &socket, g_broadcastAddress, 67, 4, 2));
    CHECK_OK(SendBytesTo(fixture, &socket, g_directedAddress, 67, 4, 2));
    CHECK(fixture->SentCount == 3);
    CheckDatagramTo(&fixture->Sent[1], g_broadcastLink, g_ourAddress, g_broadcastAddress, 68, 67, 4);
    CheckDatagramTo(&fixture->Sent[2], g_broadcastLink, g_ourAddress, g_directedAddress, 68, 67, 4);
    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(arp.RequestsSent == 0);
    FinishTransmits(fixture);

    // Without it again, refused again, also when pinned.
    CHECK_OK(NetUdpSocketSetBroadcast(udp, &socket.Ref, NET_UDP_BROADCAST_DENIED));
    CHECK_STATUS(OS_EPERMISSIONS, SendBytesTo(fixture, &socket, g_directedAddress, 67, 4, 2));
    CHECK_STATUS(OS_EPERMISSIONS, SendBytesOn(fixture, &socket, &fixture->Interface, g_broadcastAddress, 67, 4));
    CHECK(fixture->SentCount == 3);

    // Without an address the pinned limited broadcast leaves from 0.0.0.0.
    CHECK_OK(NetUdpSocketSetBroadcast(udp, &socket.Ref, NET_UDP_BROADCAST_ALLOWED));
    RemoveOurAddress(fixture);
    CHECK_OK(SendBytesOn(fixture, &socket, &fixture->Interface, g_broadcastAddress, 67, 4));
    CHECK(fixture->SentCount == 4);
    CheckDatagramTo(&fixture->Sent[3], g_broadcastLink, g_unspecifiedAddress, g_broadcastAddress, 68, 67, 4);
    FinishTransmits(fixture);
    CHECK(socket.CompletionCount == 4);
    CHECK(socket.Statuses[0] == OS_EOK && socket.Statuses[3] == OS_EOK);

    // Only the limited broadcast may leave from 0.0.0.0. A pinned datagram to
    // the peer still needs an address of the interface.
    CHECK_STATUS(OS_EHOSTUNREACHABLE, SendBytesOn(fixture, &socket, &fixture->Interface, g_peerAddress, 7000, 4));
    CHECK(fixture->SentCount == 4);

    // Without its route the limited broadcast finds no way out.
    RemoveBroadcastRoute(fixture);
    CHECK_STATUS(OS_ENETUNREACH, SendBytesOn(fixture, &socket, &fixture->Interface, g_broadcastAddress, 67, 4));
    CHECK(fixture->SentCount == 4);
    Stop(fixture);
}

// A pinned limited broadcast that requires 0.0.0.0 leaves from it although the
// interface has the address 10.0.0.1. The IPv4 header and the pseudo-header of
// the checksum both hold 0.0.0.0, and ARP asks the link nothing.
static void
TestRequiredUnspecifiedSource(void)
{
    const enum NetOutputUnspecifiedSource required = NET_OUTPUT_UNSPECIFIED_SOURCE_REQUIRED;
    Fixture_t*                            fixture = Start();
    NetUdp_t*                             udp = fixture->Modules.Udp;
    NetAddress_t                          any = Any4();
    NetAddress_t                          ours = V4(g_ourAddress);
    TestSocket_t                          socket;
    TestSocket_t                          local;
    NetArpStats_t                         arp;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(udp, &socket.Ref, &any, 68));
    CHECK_STATUS(OS_EPERMISSIONS, SendBytesFrom(fixture, &socket, &fixture->Interface, required,
                                                g_broadcastAddress, 67, 4));
    CHECK_OK(NetUdpSocketSetBroadcast(udp, &socket.Ref, NET_UDP_BROADCAST_ALLOWED));
    CHECK_OK(SendBytesFrom(fixture, &socket, &fixture->Interface, required, g_broadcastAddress, 67, 5));
    CHECK(fixture->SentCount == 1);
    CheckDatagramTo(&fixture->Sent[0], g_broadcastLink, g_unspecifiedAddress, g_broadcastAddress, 68, 67, 5);
    FinishTransmits(fixture);

    // The next datagram of the socket does not require it and leaves from the
    // address of the interface.
    CHECK_OK(SendBytesOn(fixture, &socket, &fixture->Interface, g_broadcastAddress, 67, 5));
    CHECK(fixture->SentCount == 2);
    CheckDatagramTo(&fixture->Sent[1], g_broadcastLink, g_ourAddress, g_broadcastAddress, 68, 67, 5);
    FinishTransmits(fixture);

    // Any other destination is refused, and so is a socket with an address of
    // its own.
    CHECK_STATUS(OS_EINVALPARAMS, SendBytesFrom(fixture, &socket, &fixture->Interface, required,
                                                g_peerAddress, 7000, 4));
    CHECK_STATUS(OS_EINVALPARAMS, SendBytesFrom(fixture, &socket, &fixture->Interface, required,
                                                g_directedAddress, 67, 4));
    OpenSocket(fixture, &local);
    CHECK_OK(NetUdpSocketBind(udp, &local.Ref, &ours, 69));
    CHECK_OK(NetUdpSocketSetBroadcast(udp, &local.Ref, NET_UDP_BROADCAST_ALLOWED));
    CHECK_STATUS(OS_EINVALPARAMS, SendBytesFrom(fixture, &local, &fixture->Interface, required,
                                                g_broadcastAddress, 67, 4));

    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(fixture->SentCount == 2 && arp.RequestsSent == 0);
    Stop(fixture);
}

// A socket with SO_BROADCAST may connect to a broadcast address, and its
// datagrams then go to the Ethernet broadcast address. When it loses the
// option, its next datagram is refused.
static void
TestBroadcastConnect(void)
{
    Fixture_t*   fixture = Start();
    NetUdp_t*    udp = fixture->Modules.Udp;
    TestSocket_t socket;
    NetAddress_t directed = V4(g_directedAddress);

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketSetBroadcast(udp, &socket.Ref, NET_UDP_BROADCAST_ALLOWED));
    CHECK_OK(NetUdpSocketConnect(udp, &socket.Ref, &directed, 9001, fixture->Now));
    CHECK_OK(SendBytesTo(fixture, &socket, NULL, 0, 4, 2));
    CHECK(fixture->SentCount == 1);
    CheckDatagramTo(&fixture->Sent[0], g_broadcastLink, g_ourAddress, g_directedAddress, EPHEMERAL_FIRST, 9001, 4);
    FinishTransmits(fixture);
    CHECK_OK(NetUdpSocketSetBroadcast(udp, &socket.Ref, NET_UDP_BROADCAST_DENIED));
    CHECK_STATUS(OS_EPERMISSIONS, SendBytesTo(fixture, &socket, NULL, 0, 4, 2));
    CHECK(fixture->SentCount == 1);
    Stop(fixture);
}

// A socket on the wildcard gets datagrams to the limited broadcast address,
// with the interface they arrived on, also while the interface has no
// address, and to the directed broadcast of the subnet of an address of the
// interface. A socket bound to the address does not get a broadcast. A
// broadcast to a port without a socket gets no ICMP error, and a broadcast
// on an interface that is down is dropped by IPv4.
static void
TestBroadcastReceive(void)
{
    Fixture_t*        fixture = Start();
    TestSocket_t      socket;
    TestSocket_t      bound;
    NetAddress_t      any = Any4();
    NetAddress_t      ours = V4(g_ourAddress);
    NetAddress_t      broadcast = V4(g_broadcastAddress);
    NetAddress_t      directed = V4(g_directedAddress);
    const Received_t* received;
    NetIpv4Stats_t    ipv4;
    uint8_t           frame[MAX_FRAME];
    uint8_t           payload[4] = { 'o', 'f', 'f', 'r' };
    uint32_t          length;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &socket.Ref, &any, 68));
    OpenSocket(fixture, &bound);
    CHECK_OK(NetUdpSocketBind(fixture->Modules.Udp, &bound.Ref, &ours, 69));

    length = MakeBroadcastDatagram(frame, g_broadcastAddress, 67, 68, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 1);
    received = &socket.Datagrams[0];
    CHECK(received->Length == 4 && memcmp(received->Bytes, payload, 4) == 0);
    CHECK(NetAddressEquals(&received->Datagram.Destination, &broadcast) && received->Datagram.DestinationPort == 68);
    CHECK(NetInterfaceRefEquals(&received->Datagram.Interface, &fixture->Interface));

    // The directed broadcast of 10.0.0.1/24 reaches the wildcard socket, and
    // not the socket on 10.0.0.1, which drops it without an ICMP error.
    length = MakeBroadcastDatagram(frame, g_directedAddress, 67, 68, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 2);
    CHECK(NetAddressEquals(&socket.Datagrams[1].Datagram.Destination, &directed));
    length = MakeBroadcastDatagram(frame, g_directedAddress, 67, 69, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(bound.DatagramCount == 0 && UdpStats(fixture).Dropped[NET_UDP_DROP_NO_SOCKET] == 1);
    CHECK(IcmpStats(fixture).ErrorsSuppressed[NET_ICMP_SUPPRESS_DESTINATION] == 1);

    // An interface without an address still takes the limited broadcast, and
    // no longer the directed one.
    RemoveOurAddress(fixture);
    length = MakeBroadcastDatagram(frame, g_broadcastAddress, 67, 68, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 3);
    length = MakeBroadcastDatagram(frame, g_directedAddress, 67, 68, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 3);

    // No socket on the port: dropped, and ICMP keeps its error back.
    length = MakeBroadcastDatagram(frame, g_broadcastAddress, 67, 9999, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(UdpStats(fixture).Dropped[NET_UDP_DROP_NO_SOCKET] == 2);
    CHECK(IcmpStats(fixture).ErrorsSuppressed[NET_ICMP_SUPPRESS_DESTINATION] == 2);
    CHECK(fixture->SentCount == 0);

    // An interface that is down takes nothing, not even a broadcast.
    CHECK_OK(NetCoreSetAdminState(fixture->Core, DEVICE, PORT, INSTANCE, false));
    length = MakeBroadcastDatagram(frame, g_broadcastAddress, 67, 68, payload, sizeof(payload));
    Offer(fixture, frame, length);
    CHECK(socket.DatagramCount == 3);
    NetIpv4GetStats(fixture->Modules.Ipv4, &ipv4);
    CHECK(ipv4.Dropped[NET_IPV4_DROP_NOT_LOCAL] == 2 && ipv4.Delivered == 5);
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
}

int
main(void)
{
    TestAddChecks();
    TestProtocolsAddUdp();
    TestOpen();
    TestStaleReferences();
    TestBind();
    TestSendUnconnected();
    TestSendZeroChecksum();
    TestSendConnected();
    TestSendFromBoundAddress();
    TestConnect();
    TestConnectEphemeral();
    TestImplicitBind();
    TestImplicitBindWithoutPorts();
    TestSendChecks();
    TestSendQueueFull();
    TestSendWithoutRoom();
    TestSendBytes();
    TestSendBytesWaits();
    TestSendBytesChecks();
    TestSendBytesWithoutDescriptors();
    TestReceive();
    TestReceivePayloadRelease();
    TestReceiveDrops();
    TestReceiveAdapterChecksum();
    TestReceiveConnected();
    TestPortUnreachable();
    TestBroadcastSend();
    TestRequiredUnspecifiedSource();
    TestBroadcastConnect();
    TestBroadcastReceive();
    TestReceiveWithoutDescriptors();
    TestCloseWithSendsInFlight();
    TestSlotUsedAgain();
    TestSendAfterCompletion();
    TestQuiesce();
    TestShutdownWithClosedSocket();
    TestIsIdle();
    TestPlaceholderRandom();
    printf("udp_test: ok\n");
    return 0;
}
