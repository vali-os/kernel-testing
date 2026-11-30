/**
 * Host tests for ARP, IPv4 and ICMP echo. The tests build the whole stack with
 * its protocol modules. Frames go in the way an adapter delivers them, and the
 * tests look at the frames the stack hands to the adapter. The adapter is a
 * model that records every transmit, and the clock is set by the test.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core_access.h"
#include "runtime/protocols.h"

#define DEVICE   1
#define PORT     0
#define INSTANCE 1

#define SECOND 1000000000ULL

#define MAX_FRAME   1600
#define RX_BUFFERS  16
#define SENT_FRAMES 16

static const uint8_t g_ourLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 1 };
static const uint8_t g_peerLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 2 };
static const uint8_t g_broadcastLink[NET_MAC_SIZE] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t g_ourAddress[4] = { 10, 0, 0, 1 };
static const uint8_t g_peerAddress[4] = { 10, 0, 0, 2 };
static const uint8_t g_otherAddress[4] = { 10, 0, 0, 9 };

typedef struct SentFrame {
    uint8_t  Bytes[MAX_FRAME];
    uint32_t Length;
    uint64_t Cookie;
} SentFrame_t;

typedef struct Fixture {
    // The modules belong to the stack, which frees them.
    NetProtocolModules_t Modules;
    NetCore_t*           Core;
    uint64_t             Now;

    // Receive buffers of the adapter model. InFlight says the stack holds one.
    uint8_t         Rx[RX_BUFFERS][MAX_FRAME];
    bool            InFlight[RX_BUFFERS];
    uint32_t        Released;

    // Frames the stack submitted. Finished counts those whose result was
    // already reported back.
    uint8_t         TxBuffer[MAX_FRAME];
    SentFrame_t     Sent[SENT_FRAMES];
    uint32_t        SentCount;
    uint32_t        Finished;
    // Results of frames that were not sent by the output engine (ARP).
    uint32_t        LinkFrameResults;
} Fixture_t;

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
    fixture->Released++;
    return OS_EOK;
}

static oserr_t
TxAcquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fixture_t* fixture = context;

    CHECK(device == DEVICE && port == PORT && instance == INSTANCE);
    // An adapter slot is not cleared between uses. The pattern stands in for
    // an old frame, so a byte of it in a sent frame fails the header and
    // checksum checks of the tests.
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
    Fixture_t* fixture = context;

    CHECK(cookie == 0 && status == OS_EOK);
    fixture->LinkFrameResults++;
}

static void
Drain(Fixture_t* fixture)
{
    uint32_t passes = 0;

    while (NetCoreRunPass(fixture->Core)) {
        CHECK(++passes < 200);
    }
}

// Reports the result of every frame the adapter model took, the way a driver
// reports that the device has sent them.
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

// Delivers one frame to the stack and runs the stack until it is idle.
static void
Offer(Fixture_t* fixture, const uint8_t* frame, uint32_t length)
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
    CHECK(NetTestOfferRx(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &packet));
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

// Creates the stack of a fixture, without protocol modules and without an
// adapter.
static void
CreateStack(Fixture_t* fixture)
{
    NetCoreConfig_t config = {
        .Bridge = {
            .RxRecords = RX_BUFFERS, .TxRecords = 16, .TxPerInterface = 8, .TxControlReserve = 4,
            .MaxPorts = 1, .RetryNanoseconds = 1000,
            .Backend = { .Context = fixture, .RxRelease = RxRelease, .TxAcquire = TxAcquire,
                         .TxSubmit = TxSubmit, .TxCancel = UnexpectedCancel }
        },
        // The output engine waits longer than ARP tries, so the tests see how
        // ARP ends a wait. Two echo replies may wait at the same time.
        .Output = {
            .MaxRequests = 8, .MaxBytes = 64 * 1024, .MaxPerAccount = 2, .MaxReselections = 2,
            .WaitNanoseconds = 10 * SECOND, .RetryNanoseconds = 1000
        },
        .MaxInterfaces = 1, .MaxRoutes = 4, .MaxAddresses = 4, .MaxTimers = 16, .MaxCommands = 2,
        .SourceQuota = 8, .MaxItemsPerPass = 64, .MaxPassNanoseconds = SECOND,
        .Now = Clock, .ClockContext = fixture,
        .LinkFrameResult = LinkFrameCompleted, .LinkFrameResultContext = fixture
    };

    memset(fixture, 0, sizeof(*fixture));
    fixture->Now = 1000 * SECOND;
    NetPacketConfigDefault(&config.Packets);
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
}

// Gives the stack of a fixture one running adapter that has the address
// 10.0.0.1/24 and a route to its network.
static void
AttachAdapter(Fixture_t* fixture)
{
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
    struct ctt_netadapter_link link = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    NetInterfaceAddress_t address = {
        .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 1 } }, .PrefixLength = 24,
        .State = NET_ADDRESS_PREFERRED, .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    NetRoute_t route = {
        .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 0 } }, .PrefixLength = 24
    };
    NetAddressRef_t addressRef;

    NetTestOnState(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &status);
    NetTestOnLink(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &link);
    Drain(fixture);
    CHECK_OK(NetCoreSetAdminState(fixture->Core, DEVICE, PORT, INSTANCE, true));
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, &route.Interface));
    address.Interface = route.Interface;
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(fixture->Core), &route));
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(fixture->Core), &address, &addressRef));
}

// Creates the stack with its protocol modules and one running adapter.
static void
Start(Fixture_t* fixture)
{
    CreateStack(fixture);
    CHECK_OK(NetProtocolsAdd(fixture->Core, &fixture->Modules));
    AttachAdapter(fixture);
}

// Shuts the stack down and checks that nothing is left behind: every receive
// buffer is back with the adapter model and every module is idle.
static void
Stop(Fixture_t* fixture)
{
    NetArpStats_t arp;

    FinishTransmits(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(BuffersInFlight(fixture) == 0 && arp.Neighbors == 0);
    CHECK(NetOutputIsIdle(NetCoreGetOutput(fixture->Core)));
    // Destroying the stack frees the modules. The leak check of the sanitizer
    // would report one that was left behind.
    CHECK_OK(NetCoreDestroy(fixture->Core));
}

/**
 * Frames. The tests build and check them with code of their own, so a mistake
 * in the production code is not repeated here.
 */

// The Internet checksum of a byte range, as it is stored in a header.
static uint16_t
Checksum(const uint8_t* bytes, uint32_t length)
{
    uint32_t sum = 0;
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
    return (uint16_t)~sum;
}

static void
PutEthernet(uint8_t* frame, const uint8_t* destination, const uint8_t* source, uint16_t etherType)
{
    memcpy(&frame[0], destination, NET_MAC_SIZE);
    memcpy(&frame[6], source, NET_MAC_SIZE);
    frame[12] = (uint8_t)(etherType >> 8);
    frame[13] = (uint8_t)(etherType & 0xFF);
}

// Builds an ARP frame of 60 bytes and returns its length.
static uint32_t
MakeArp(uint8_t* frame, const uint8_t* frameDestination, uint16_t operation,
        const uint8_t* senderLink, const uint8_t* senderAddress,
        const uint8_t* targetLink, const uint8_t* targetAddress)
{
    uint8_t* arp = &frame[14];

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

// Builds an IPv4 frame around a payload and returns its length. optionBytes
// must be a multiple of four. The options are "no operation" bytes.
static uint32_t
MakeIpv4(uint8_t* frame, const uint8_t* source, const uint8_t* destination, uint8_t protocol,
         uint32_t optionBytes, const uint8_t* payload, uint32_t payloadLength)
{
    uint32_t headerSize = 20 + optionBytes;
    uint32_t total = headerSize + payloadLength;
    uint8_t* ip = &frame[14];
    uint16_t sum;

    memset(frame, 0, MAX_FRAME);
    PutEthernet(frame, g_ourLink, g_peerLink, 0x0800);
    ip[0] = (uint8_t)(0x40 | (headerSize / 4));
    ip[2] = (uint8_t)(total >> 8);
    ip[3] = (uint8_t)(total & 0xFF);
    ip[8] = 50;
    ip[9] = protocol;
    memcpy(&ip[12], source, 4);
    memcpy(&ip[16], destination, 4);
    memset(&ip[20], 1, optionBytes);
    sum = Checksum(ip, headerSize);
    ip[10] = (uint8_t)(sum >> 8);
    ip[11] = (uint8_t)(sum & 0xFF);
    memcpy(&ip[headerSize], payload, payloadLength);
    return 14 + total < 60 ? 60 : 14 + total;
}

// Builds an ICMP echo request with dataLength bytes of data into message and
// returns its length.
static uint32_t
MakeEchoMessage(uint8_t* message, uint16_t sequence, uint32_t dataLength)
{
    uint16_t sum;
    uint32_t i;

    memset(message, 0, 8);
    message[0] = 8;
    message[4] = 0x12;
    message[5] = 0x34;
    message[6] = (uint8_t)(sequence >> 8);
    message[7] = (uint8_t)(sequence & 0xFF);
    for (i = 0; i < dataLength; i++) {
        message[8 + i] = (uint8_t)(i * 7 + sequence);
    }
    sum = Checksum(message, 8 + dataLength);
    message[2] = (uint8_t)(sum >> 8);
    message[3] = (uint8_t)(sum & 0xFF);
    return 8 + dataLength;
}

// Builds a whole echo request frame from the peer to this host.
static uint32_t
MakeEcho(uint8_t* frame, uint16_t sequence, uint32_t dataLength)
{
    uint8_t  message[MAX_FRAME];
    uint32_t length = MakeEchoMessage(message, sequence, dataLength);

    return MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, length);
}

// Makes the stack learn the link address of the peer, with an ARP request of
// the peer for this host. The reply of the stack is taken out of the record.
static void
LearnPeer(Fixture_t* fixture)
{
    uint8_t  frame[MAX_FRAME];
    uint32_t length;

    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 1);
    FinishTransmits(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;
}

// Checks that a sent frame is an ARP message with the given fields.
static void
CheckArp(const SentFrame_t* sent, const uint8_t* frameDestination, uint16_t operation,
         const uint8_t* senderAddress, const uint8_t* targetLink, const uint8_t* targetAddress)
{
    const uint8_t* arp = &sent->Bytes[14];

    // The frame is the Ethernet header and the 28 byte message. The stack
    // does not fill it up to the shortest Ethernet frame. The driver of the
    // adapter does that when it sends the frame.
    CHECK(sent->Length == 14 + 28);
    CHECK(memcmp(&sent->Bytes[0], frameDestination, 6) == 0);
    CHECK(memcmp(&sent->Bytes[6], g_ourLink, 6) == 0);
    CHECK(sent->Bytes[12] == 0x08 && sent->Bytes[13] == 0x06);
    CHECK(arp[0] == 0 && arp[1] == 1 && arp[2] == 0x08 && arp[3] == 0 && arp[4] == 6 && arp[5] == 4);
    CHECK(arp[6] == 0 && arp[7] == operation);
    CHECK(memcmp(&arp[8], g_ourLink, 6) == 0 && memcmp(&arp[14], senderAddress, 4) == 0);
    CHECK(memcmp(&arp[18], targetLink, 6) == 0 && memcmp(&arp[24], targetAddress, 4) == 0);
}

// Checks that a sent frame is the echo reply to an echo request frame.
static void
CheckEchoReply(const SentFrame_t* sent, const uint8_t* request, uint32_t requestHeaderSize)
{
    const uint8_t* ip = &sent->Bytes[14];
    const uint8_t* requestIp = &request[14];
    uint32_t       requestTotal = (uint32_t)(requestIp[2] << 8) | requestIp[3];
    uint32_t       messageLength = requestTotal - requestHeaderSize;
    const uint8_t* message = &ip[20];
    const uint8_t* requestMessage = &requestIp[requestHeaderSize];
    uint32_t       total = 20 + messageLength;

    // The frame ends with the IP packet. A short one is not filled up by the
    // stack, see CheckArp.
    CHECK(sent->Length == 14 + total);
    CHECK(memcmp(&sent->Bytes[0], g_peerLink, 6) == 0 && memcmp(&sent->Bytes[6], g_ourLink, 6) == 0);
    CHECK(sent->Bytes[12] == 0x08 && sent->Bytes[13] == 0x00);

    // The IPv4 header: no options, a valid checksum, and the addresses of the
    // request the other way around.
    CHECK(ip[0] == 0x45 && (((uint32_t)ip[2] << 8) | ip[3]) == total);
    CHECK((ip[6] & 0x3F) == 0 && ip[7] == 0 && ip[8] == 64 && ip[9] == 1);
    CHECK(Checksum(ip, 20) == 0);
    CHECK(memcmp(&ip[12], g_ourAddress, 4) == 0 && memcmp(&ip[16], g_peerAddress, 4) == 0);

    // The ICMP message: an echo reply with a valid checksum that carries the
    // identifier, the sequence number and the data of the request.
    CHECK(message[0] == 0 && message[1] == 0);
    CHECK(Checksum(message, messageLength) == 0);
    CHECK(memcmp(&message[4], &requestMessage[4], messageLength - 4) == 0);
}

/**
 * ARP.
 */

static void
TestArpAnswersRequest(void)
{
    Fixture_t*    fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t stats;
    uint8_t       frame[MAX_FRAME];
    uint32_t      length;

    Start(fixture);
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);

    // The reply goes to the asker alone, and the asker is remembered.
    CHECK(fixture->SentCount == 1 && BuffersInFlight(fixture) == 0);
    CheckArp(&fixture->Sent[0], g_peerLink, 2, g_ourAddress, g_peerLink, g_peerAddress);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Received == 1 && stats.RequestsReceived == 1 && stats.RepliesSent == 1 && stats.Neighbors == 1);

    FinishTransmits(fixture);
    CHECK(fixture->LinkFrameResults == 1);
    Stop(fixture);
    free(fixture);
}

static void
TestArpIgnoresOthers(void)
{
    Fixture_t*    fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t stats;
    uint8_t       frame[MAX_FRAME];
    uint32_t      length;

    Start(fixture);

    // A request for another host is not answered, and its sender is not
    // remembered, so the traffic of others cannot fill the cache.
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_otherAddress);
    Offer(fixture, frame, length);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(fixture->SentCount == 0 && stats.RequestsReceived == 1 && stats.Neighbors == 0);

    // A frame this host sent itself and got back.
    length = MakeArp(frame, g_broadcastLink, 1, g_ourLink, g_ourAddress, (uint8_t[6]) { 0 }, g_peerAddress);
    Offer(fixture, frame, length);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(fixture->SentCount == 0 && stats.DroppedOwn == 1);

    // Another host uses the address of this host. It gets no answer.
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_ourAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(fixture->SentCount == 0 && stats.Conflicts == 1 && stats.Neighbors == 0);

    // A probe has no sender address. It is answered but not remembered.
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, (uint8_t[4]) { 0 }, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(fixture->SentCount == 1 && stats.RepliesSent == 1 && stats.Neighbors == 0);

    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
    free(fixture);
}

static void
TestArpMalformed(void)
{
    Fixture_t*    fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t stats;
    uint8_t       frame[MAX_FRAME];
    uint8_t       group[6] = { 3, 0, 0, 0, 0, 2 };
    uint32_t      length;

    Start(fixture);

    // Too short for an ARP packet.
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, 14 + 27);
    // Not Ethernet, not IPv4, wrong address sizes and an unknown operation.
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    frame[14 + 1] = 6;
    Offer(fixture, frame, length);
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    frame[14 + 2] = 0x86;
    Offer(fixture, frame, length);
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    frame[14 + 4] = 8;
    Offer(fixture, frame, length);
    length = MakeArp(frame, g_broadcastLink, 3, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    // A group address cannot be the link address of a sender.
    length = MakeArp(frame, g_broadcastLink, 1, group, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);

    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Received == 6 && stats.DroppedMalformed == 6 && stats.Neighbors == 0);
    CHECK(fixture->SentCount == 0 && BuffersInFlight(fixture) == 0);
    Stop(fixture);
    free(fixture);
}

static void
TestArpForgetsNeighbor(void)
{
    Fixture_t*    fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t stats;

    Start(fixture);
    LearnPeer(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 1);

    // Just before the minute is over the entry is still there.
    fixture->Now += 59 * SECOND;
    Drain(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 1);

    fixture->Now += SECOND;
    Drain(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 0);
    Stop(fixture);
    free(fixture);
}

// The neighbors that were learned through an adapter are dropped when the
// adapter goes away, since another one may be on a link with other hosts.
static void
TestArpDropsNeighborsWithAdapter(void)
{
    Fixture_t*         fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t      stats;
    NetAdapterStatus_t closed = { .State = NET_ADAPTER_CLOSED, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };

    Start(fixture);
    LearnPeer(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 1);

    NetTestOnState(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &closed);
    Drain(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 0);
    Stop(fixture);
    free(fixture);
}

/**
 * ICMP echo, end to end.
 */

static void
TestEchoToKnownNeighbor(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetIcmpStats_t icmp;
    NetIpv4Stats_t ipv4;
    uint8_t        frame[MAX_FRAME];
    uint32_t       length;

    Start(fixture);
    LearnPeer(fixture);

    length = MakeEcho(frame, 1, 56);
    Offer(fixture, frame, length);
    // The reply is on its way, and the receive buffer is back already.
    CHECK(fixture->SentCount == 1 && BuffersInFlight(fixture) == 0);
    CheckEchoReply(&fixture->Sent[0], frame, 20);

    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.Received == 1 && icmp.EchoRequests == 1 && icmp.RepliesAccepted == 1 && icmp.RepliesSent == 0);
    FinishTransmits(fixture);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.RepliesSent == 1 && icmp.RepliesFailed == 0);
    NetIpv4GetStats(fixture->Modules.Ipv4, &ipv4);
    CHECK(ipv4.Received == 1 && ipv4.Delivered == 1 && ipv4.FramesBuilt == 1);
    Stop(fixture);
    free(fixture);
}

static void
TestEchoSizes(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetIcmpStats_t icmp;
    uint8_t        frame[MAX_FRAME];
    uint8_t        message[MAX_FRAME];
    uint32_t       sizes[] = { 0, 1, 17, 18, 19, 255, 256, 257, 1000, 1472 };
    uint32_t       length;
    uint32_t       i;

    Start(fixture);
    LearnPeer(fixture);

    // From no data at all, which gives a frame that must be filled up, to the
    // largest message that fits the MTU. The odd sizes end on half a word of
    // the checksum.
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        length = MakeEcho(frame, (uint16_t)(100 + i), sizes[i]);
        Offer(fixture, frame, length);
        CHECK(fixture->SentCount == 1);
        CheckEchoReply(&fixture->Sent[0], frame, 20);
        FinishTransmits(fixture);
        fixture->SentCount = 0;
        fixture->Finished = 0;
    }

    // A request with IPv4 options is answered without options.
    length = MakeEchoMessage(message, 7, 32);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 8, message, length);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 1);
    CheckEchoReply(&fixture->Sent[0], frame, 28);

    FinishTransmits(fixture);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.EchoRequests == 11 && icmp.RepliesSent == 11);
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
    free(fixture);
}

static void
TestEchoResolvesNeighbor(void)
{
    Fixture_t*       fixture = calloc(1, sizeof(Fixture_t));
    NetOutputStats_t output;
    NetArpStats_t    arp;
    NetIcmpStats_t   icmp;
    uint8_t          request[MAX_FRAME];
    uint8_t          frame[MAX_FRAME];
    uint32_t         length;

    Start(fixture);

    // The link address of the peer is not known, so the stack asks for it and
    // keeps the reply. The receive buffer does not wait with it.
    length = MakeEcho(request, 3, 40);
    Offer(fixture, request, length);
    CHECK(fixture->SentCount == 1 && BuffersInFlight(fixture) == 0);
    CheckArp(&fixture->Sent[0], g_broadcastLink, 1, g_ourAddress, (uint8_t[6]) { 0 }, g_peerAddress);
    NetOutputGetStats(NetCoreGetOutput(fixture->Core), &output);
    CHECK(output.LiveRequests == 1 && output.NeighborWaits == 1);
    FinishTransmits(fixture);

    // The answer of the peer lets the reply go.
    length = MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 2);
    CheckEchoReply(&fixture->Sent[1], request, 20);
    FinishTransmits(fixture);

    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(arp.RequestsSent == 1 && arp.RepliesReceived == 1 && arp.Resolved == 1 && arp.Neighbors == 1);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.RepliesSent == 1);
    NetOutputGetStats(NetCoreGetOutput(fixture->Core), &output);
    CHECK(output.LiveRequests == 0);
    Stop(fixture);
    free(fixture);
}

static void
TestEchoToSilentNeighbor(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t  arp;
    NetIcmpStats_t icmp;
    uint8_t        request[MAX_FRAME];
    uint32_t       length;
    uint32_t       i;

    Start(fixture);
    length = MakeEcho(request, 4, 8);
    Offer(fixture, request, length);
    CHECK(fixture->SentCount == 1);

    // Nobody answers. A request goes out every second, three in all.
    for (i = 1; i < 3; i++) {
        fixture->Now += SECOND;
        Drain(fixture);
        CHECK(fixture->SentCount == i + 1);
        CheckArp(&fixture->Sent[i], g_broadcastLink, 1, g_ourAddress, (uint8_t[6]) { 0 }, g_peerAddress);
    }
    FinishTransmits(fixture);

    // After the third second the stack gives up, and the reply fails.
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.RepliesAccepted == 1 && icmp.RepliesFailed == 0);
    fixture->Now += SECOND;
    Drain(fixture);
    NetArpGetStats(fixture->Modules.Arp, &arp);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(fixture->SentCount == 3 && arp.RequestsSent == 3 && arp.Unanswered == 1 && arp.Neighbors == 1);
    CHECK(icmp.RepliesFailed == 1 && NetOutputIsIdle(NetCoreGetOutput(fixture->Core)));

    // While the address is known not to answer, a new packet for it is
    // refused at once and no request is sent.
    Offer(fixture, request, length);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(fixture->SentCount == 3 && icmp.RepliesRefused == 1);

    // Three seconds later the address may be asked for again.
    fixture->Now += 3 * SECOND;
    Drain(fixture);
    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(arp.Neighbors == 0);
    Offer(fixture, request, length);
    CHECK(fixture->SentCount == 4);
    CheckArp(&fixture->Sent[3], g_broadcastLink, 1, g_ourAddress, (uint8_t[6]) { 0 }, g_peerAddress);

    // The stack is shut down while a reply waits and a request is on its way.
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
    free(fixture);
}

static void
TestEchoFloodIsLimited(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetIcmpStats_t icmp;
    uint8_t        request[MAX_FRAME];
    uint8_t        frame[MAX_FRAME];
    uint32_t       length;
    uint32_t       i;

    Start(fixture);

    // Five requests arrive while the link address of the sender is unknown.
    // Two replies may wait, the others are not made. One ARP request is sent
    // for all of them.
    for (i = 0; i < 5; i++) {
        length = MakeEcho(request, (uint16_t)(20 + i), 16);
        Offer(fixture, request, length);
    }
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.EchoRequests == 5 && icmp.RepliesAccepted == 2 && icmp.RepliesRefused == 3);
    CHECK(fixture->SentCount == 1 && BuffersInFlight(fixture) == 0);

    // The two that waited are sent once the peer answers.
    length = MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 3);
    FinishTransmits(fixture);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.RepliesSent == 2);
    Stop(fixture);
    free(fixture);
}

/**
 * IPv4 and ICMP checks.
 */

static void
TestIpv4Drops(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetIpv4Stats_t stats;
    uint8_t        frame[MAX_FRAME];
    uint8_t        message[MAX_FRAME];
    uint8_t        group[4] = { 224, 0, 0, 1 };
    uint8_t        loopback[4] = { 127, 0, 0, 1 };
    uint32_t       messageLength = MakeEchoMessage(message, 1, 32);
    uint32_t       length;
    uint16_t       sum;

    Start(fixture);
    LearnPeer(fixture);

    // Shorter than an IPv4 header.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, 14 + 19);
    // A total length that the frame does not hold.
    Offer(fixture, frame, 14 + 20 + messageLength - 1);

    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    frame[14] = 0x65;
    Offer(fixture, frame, length);

    // A header of 16 bytes, and a total length below the header.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    frame[14] = 0x44;
    Offer(fixture, frame, length);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    frame[14 + 2] = 0;
    frame[14 + 3] = 19;
    Offer(fixture, frame, length);

    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    frame[14 + 8] ^= 0x01;
    Offer(fixture, frame, length);

    // A first fragment, and a later one. The checksum is made right again.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    frame[14 + 6] = 0x20;
    frame[14 + 10] = frame[14 + 11] = 0;
    sum = Checksum(&frame[14], 20);
    frame[14 + 10] = (uint8_t)(sum >> 8);
    frame[14 + 11] = (uint8_t)(sum & 0xFF);
    Offer(fixture, frame, length);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    frame[14 + 6] = 0;
    frame[14 + 7] = 4;
    frame[14 + 10] = frame[14 + 11] = 0;
    sum = Checksum(&frame[14], 20);
    frame[14 + 10] = (uint8_t)(sum >> 8);
    frame[14 + 11] = (uint8_t)(sum & 0xFF);
    Offer(fixture, frame, length);

    // Sources that cannot be one host on the link.
    length = MakeIpv4(frame, group, g_ourAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    length = MakeIpv4(frame, loopback, g_ourAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    length = MakeIpv4(frame, (uint8_t[4]) { 0 }, g_ourAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, length);

    // For another host, and for everyone.
    length = MakeIpv4(frame, g_peerAddress, g_otherAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    length = MakeIpv4(frame, g_peerAddress, (uint8_t[4]) { 255, 255, 255, 255 }, 1, 0, message, messageLength);
    Offer(fixture, frame, length);

    // UDP has no handler yet.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 17, 0, message, messageLength);
    Offer(fixture, frame, length);

    NetIpv4GetStats(fixture->Modules.Ipv4, &stats);
    CHECK(stats.Received == 14 && stats.Delivered == 0);
    CHECK(stats.Dropped[NET_IPV4_DROP_TRUNCATED] == 2);
    CHECK(stats.Dropped[NET_IPV4_DROP_VERSION] == 1);
    CHECK(stats.Dropped[NET_IPV4_DROP_LENGTH] == 2);
    CHECK(stats.Dropped[NET_IPV4_DROP_CHECKSUM] == 1);
    CHECK(stats.Dropped[NET_IPV4_DROP_FRAGMENT] == 2);
    CHECK(stats.Dropped[NET_IPV4_DROP_SOURCE] == 3);
    CHECK(stats.Dropped[NET_IPV4_DROP_NOT_LOCAL] == 2);
    CHECK(stats.Dropped[NET_IPV4_DROP_PROTOCOL] == 1);
    // Every one of them was a fault of the frame, and none a fault of the stack.
    CHECK(stats.Dropped[NET_IPV4_DROP_INTERNAL] == 0);
    CHECK(fixture->SentCount == 0 && BuffersInFlight(fixture) == 0);
    Stop(fixture);
    free(fixture);
}

static void
TestIcmpChecks(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetIcmpStats_t stats;
    uint8_t        frame[MAX_FRAME];
    uint8_t        message[MAX_FRAME];
    uint32_t       messageLength;
    uint32_t       length;
    uint16_t       sum;

    Start(fixture);
    LearnPeer(fixture);

    // Shorter than an ICMP header.
    messageLength = MakeEchoMessage(message, 1, 0);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength - 1);
    Offer(fixture, frame, length);

    // One changed byte of the data.
    messageLength = MakeEchoMessage(message, 1, 32);
    message[20] ^= 0x40;
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, length);

    // A timestamp request, and an echo request with a code. Both are valid
    // messages that this stage does not answer.
    messageLength = MakeEchoMessage(message, 1, 12);
    message[0] = 13;
    message[2] = message[3] = 0;
    sum = Checksum(message, messageLength);
    message[2] = (uint8_t)(sum >> 8);
    message[3] = (uint8_t)(sum & 0xFF);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    messageLength = MakeEchoMessage(message, 1, 12);
    message[1] = 1;
    message[2] = message[3] = 0;
    sum = Checksum(message, messageLength);
    message[2] = (uint8_t)(sum >> 8);
    message[3] = (uint8_t)(sum & 0xFF);
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, length);

    NetIcmpGetStats(fixture->Modules.Icmp, &stats);
    CHECK(stats.Received == 4 && stats.Malformed == 2 && stats.Unhandled == 2 && stats.EchoRequests == 0);
    CHECK(fixture->SentCount == 0 && BuffersInFlight(fixture) == 0);
    Stop(fixture);
    free(fixture);
}

// An interface that is administratively down neither answers ARP nor takes
// IPv4 packets.
static void
TestInterfaceDown(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t  arp;
    NetIpv4Stats_t ipv4;
    uint8_t        frame[MAX_FRAME];
    uint32_t       length;

    Start(fixture);
    CHECK_OK(NetCoreSetAdminState(fixture->Core, DEVICE, PORT, INSTANCE, false));

    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    length = MakeEcho(frame, 1, 8);
    Offer(fixture, frame, length);

    NetArpGetStats(fixture->Modules.Arp, &arp);
    NetIpv4GetStats(fixture->Modules.Ipv4, &ipv4);
    CHECK(arp.DroppedInterface == 1 && arp.Neighbors == 0);
    CHECK(ipv4.Dropped[NET_IPV4_DROP_NOT_LOCAL] == 1);
    CHECK(fixture->SentCount == 0 && BuffersInFlight(fixture) == 0);
    Stop(fixture);
    free(fixture);
}

/**
 * One module on its own. The tests below add a single module with services
 * whose AddModule keeps the module instead of handing it to the stack. They
 * can then call the functions of the module directly, with frames and in
 * states that the stack never lets through.
 */

// The times that the stack itself gives ARP: three requests one second apart,
// a minute for a known address and three seconds for a silent one. The cache
// is small, since these tests learn one neighbor at most.
static const NetArpConfig_t g_arpConfig = {
    .MaxNeighbors = 4, .MaxRequests = 3, .RetryNanoseconds = SECOND,
    .ReachableNanoseconds = 60 * SECOND, .UnreachableNanoseconds = 3 * SECOND
};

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

// See NetModuleServices_t.SendLinkFrame. A module on its own sends nothing.
static oserr_t
UnexpectedLinkFrame(void* context, const NetBindingRef_t* binding, enum NetPacketClass packetClass,
                    const NetEthernetMessage_t* linkFrame)
{
    CHECK(false);
    return OS_EUNKNOWN;
}

// Fills in the services of the stack of a fixture, changed so that a module
// that is added with them ends up in captured.
static void
CapturingServices(Fixture_t* fixture, CapturedModule_t* captured, NetModuleServices_t* services)
{
    memset(captured, 0, sizeof(*captured));
    NetCoreGetServices(fixture->Core, services);
    services->CoreContext = captured;
    services->AddModule = CaptureModule;
    services->SendLinkFrame = UnexpectedLinkFrame;
}

// Makes a sealed packet that holds the given bytes. It has no origin, so it
// names no interface that it arrived on.
static NetPacketRef_t
MakePacket(NetPacketContext_t* packets, const uint8_t* bytes, uint32_t length)
{
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;

    CHECK_OK(NetPacketCreate(packets, 0, &packet));
    CHECK_OK(NetPacketAppendCopy(packets, &packet, bytes, length));
    CHECK_OK(NetPacketSeal(packets, &packet));
    return packet;
}

// A frame that the stack fails to read is counted as an internal error, apart
// from the frames that are truncated. The link header that IPv4 is given here
// names bytes that the packet does not hold, which the Ethernet dispatcher of
// the stack never does.
static void
TestIpv4CountsInternalErrors(void)
{
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    CapturedModule_t    captured;
    NetIpv4_t*          ipv4 = NULL;
    NetIpv4Stats_t      stats;
    NetEthernetHeader_t link = { .EtherType = 0x0800 };
    NetPacketRef_t      packet;
    uint8_t             frame[MAX_FRAME];
    uint8_t             message[MAX_FRAME];
    uint32_t            messageLength = MakeEchoMessage(message, 1, 32);
    uint32_t            length;

    CreateStack(fixture);
    CapturingServices(fixture, &captured, &services);
    CHECK_OK(NetIpv4Add(&services, &ipv4));
    CHECK(captured.Count == 1 && captured.Module.Receive != NULL);

    // The fixed part of the header lies behind the end of the packet.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    packet = MakePacket(services.Packets, frame, length);
    link.PayloadOffset = length;
    link.PayloadLength = 20 + messageLength;
    captured.Module.Receive(captured.Module.Context, fixture->Now, services.Packets, &packet, &link);
    CHECK(!NetPacketRefIsValid(&packet));
    NetIpv4GetStats(ipv4, &stats);
    CHECK(stats.Received == 1 && stats.Dropped[NET_IPV4_DROP_INTERNAL] == 1);

    // The fixed part can be read, and says that four bytes of options follow.
    // The packet ends before them.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 4, message, 0);
    packet = MakePacket(services.Packets, frame, 14 + 20);
    link.PayloadOffset = 14;
    link.PayloadLength = 24;
    captured.Module.Receive(captured.Module.Context, fixture->Now, services.Packets, &packet, &link);
    CHECK(!NetPacketRefIsValid(&packet));
    NetIpv4GetStats(ipv4, &stats);
    CHECK(stats.Received == 2 && stats.Dropped[NET_IPV4_DROP_INTERNAL] == 2);

    // A frame that can be read is not counted that way. This one names no
    // interface it arrived on, so it is not for this host.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 1, 0, message, messageLength);
    packet = MakePacket(services.Packets, frame, length);
    link.PayloadOffset = 14;
    link.PayloadLength = length - 14;
    captured.Module.Receive(captured.Module.Context, fixture->Now, services.Packets, &packet, &link);
    CHECK(!NetPacketRefIsValid(&packet));
    NetIpv4GetStats(ipv4, &stats);
    CHECK(stats.Received == 3 && stats.Delivered == 0);
    CHECK(stats.Dropped[NET_IPV4_DROP_INTERNAL] == 2 && stats.Dropped[NET_IPV4_DROP_NOT_LOCAL] == 1);
    CHECK(stats.Dropped[NET_IPV4_DROP_TRUNCATED] == 0);

    // The module was never handed to the stack, so it is freed here. The
    // stack only goes away if every packet above was released.
    captured.Module.Destroy(captured.Module.Context);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// A frame that reaches ARP after the module was quiesced has a counter of its
// own. DroppedInterface only counts frames whose interface cannot be used.
static void
TestArpCountsFramesAfterQuiesce(void)
{
    Fixture_t*           fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t  services;
    CapturedModule_t     captured;
    NetArp_t*            arp = NULL;
    NetArpStats_t        stats;
    NetEthernetHeader_t  link = { .EtherType = 0x0806, .PayloadOffset = 14, .PayloadLength = 60 - 14 };
    NetPacketRef_t       packet;
    uint8_t              frame[MAX_FRAME];
    uint32_t             length;

    CreateStack(fixture);
    CapturingServices(fixture, &captured, &services);
    CHECK_OK(NetArpAdd(&services, &g_arpConfig, &arp));
    CHECK(captured.Count == 1 && captured.Module.Receive != NULL && captured.Module.Quiesce != NULL);

    // A request that names no interface it arrived on.
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    packet = MakePacket(services.Packets, frame, length);
    captured.Module.Receive(captured.Module.Context, fixture->Now, services.Packets, &packet, &link);
    CHECK(!NetPacketRefIsValid(&packet));
    NetArpGetStats(arp, &stats);
    CHECK(stats.Received == 1 && stats.DroppedInterface == 1 && stats.DroppedQuiesced == 0);

    // The same request after the module was quiesced.
    captured.Module.Quiesce(captured.Module.Context);
    packet = MakePacket(services.Packets, frame, length);
    captured.Module.Receive(captured.Module.Context, fixture->Now, services.Packets, &packet, &link);
    CHECK(!NetPacketRefIsValid(&packet));
    NetArpGetStats(arp, &stats);
    CHECK(stats.Received == 2 && stats.DroppedInterface == 1 && stats.DroppedQuiesced == 1);
    CHECK(stats.RequestsReceived == 0 && stats.DroppedMalformed == 0);

    CHECK(captured.Module.IsIdle(captured.Module.Context));
    captured.Module.Destroy(captured.Module.Context);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// ICMP is idle when the output engine has reported the end of every reply it
// took. ARP and IPv4 are added to the stack here, and ICMP is kept by the
// test, so its idle check can be asked while replies are on their way.
static void
TestIcmpIsIdleWithoutPendingReplies(void)
{
    Fixture_t*            fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t   services;
    NetModuleServices_t   capturing;
    CapturedModule_t      captured;
    NetIcmp_t*            icmp = NULL;
    NetIcmpStats_t        stats;
    uint8_t               frame[MAX_FRAME];
    uint8_t               message[MAX_FRAME];
    uint32_t              length;
    const NetIcmpConfig_t config = { .HopLimit = 64, .Account = 1 };

    CreateStack(fixture);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetArpAdd(&services, &g_arpConfig, &fixture->Modules.Arp));
    CHECK_OK(NetIpv4Add(&services, &fixture->Modules.Ipv4));
    CapturingServices(fixture, &captured, &capturing);
    CHECK_OK(NetIcmpAdd(&capturing, fixture->Modules.Ipv4, &config, &icmp));
    CHECK(captured.Count == 1 && captured.Module.IsIdle != NULL);
    AttachAdapter(fixture);
    CHECK(captured.Module.IsIdle(captured.Module.Context));

    // The reply waits for the link address of the peer.
    length = MakeEcho(frame, 1, 16);
    Offer(fixture, frame, length);
    NetIcmpGetStats(icmp, &stats);
    CHECK(stats.RepliesAccepted == 1 && !captured.Module.IsIdle(captured.Module.Context));

    // The peer answers and the reply is handed to the adapter. Its end is not
    // reported before the adapter has sent it.
    length = MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 2 && !captured.Module.IsIdle(captured.Module.Context));
    FinishTransmits(fixture);
    NetIcmpGetStats(icmp, &stats);
    CHECK(stats.RepliesSent == 1 && captured.Module.IsIdle(captured.Module.Context));

    // A reply that the engine refused was never taken, so nothing is pending.
    // This request comes from an address without a route back.
    length = MakeEchoMessage(message, 2, 16);
    length = MakeIpv4(frame, (uint8_t[4]) { 192, 0, 2, 1 }, g_ourAddress, 1, 0, message, length);
    Offer(fixture, frame, length);
    NetIcmpGetStats(icmp, &stats);
    CHECK(stats.RepliesRefused == 1 && captured.Module.IsIdle(captured.Module.Context));

    // A reply that still waits when the stack shuts down ends as failed, and
    // the module is idle again.
    length = MakeEchoMessage(message, 3, 16);
    length = MakeIpv4(frame, g_otherAddress, g_ourAddress, 1, 0, message, length);
    Offer(fixture, frame, length);
    NetIcmpGetStats(icmp, &stats);
    CHECK(stats.RepliesAccepted == 2 && !captured.Module.IsIdle(captured.Module.Context));
    Stop(fixture);
    NetIcmpGetStats(icmp, &stats);
    CHECK(stats.RepliesFailed == 1 && captured.Module.IsIdle(captured.Module.Context));

    // The stack never had the module, so it is freed here.
    captured.Module.Destroy(captured.Module.Context);
    free(fixture);
}

int
main(void)
{
    TestArpAnswersRequest();
    TestArpIgnoresOthers();
    TestArpMalformed();
    TestArpForgetsNeighbor();
    TestArpDropsNeighborsWithAdapter();
    TestEchoToKnownNeighbor();
    TestEchoSizes();
    TestEchoResolvesNeighbor();
    TestEchoToSilentNeighbor();
    TestEchoFloodIsLimited();
    TestIpv4Drops();
    TestIcmpChecks();
    TestInterfaceDown();
    TestIpv4CountsInternalErrors();
    TestArpCountsFramesAfterQuiesce();
    TestIcmpIsIdleWithoutPendingReplies();
    printf("ipv4_test: ok\n");
    return 0;
}
