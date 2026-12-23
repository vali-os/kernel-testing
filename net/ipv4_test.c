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
#include "wire/bridge/bridge-private.h"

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

// A neighbor that no packet uses stays for the reachable minute and the ten
// minutes after it. Nothing is sent for it.
static void
TestArpForgetsNeighbor(void)
{
    Fixture_t*    fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t stats;

    Start(fixture);
    LearnPeer(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 1);

    fixture->Now += 60 * SECOND;
    Drain(fixture);
    fixture->Now += 599 * SECOND;
    Drain(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 1);

    fixture->Now += SECOND;
    Drain(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 0 && stats.RequestsSent == 0 && fixture->SentCount == 0);
    Stop(fixture);
    free(fixture);
}

// A minute after a neighbor was learned, the next packet for it leaves at once
// and has the address checked. The request goes to the neighbor alone. It names
// the address of the neighbor and leaves the target link address zero, as a
// broadcast request does.
static void
TestArpChecksNeighbor(void)
{
    Fixture_t*    fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t stats;
    uint8_t       request[MAX_FRAME];
    uint8_t       frame[MAX_FRAME];
    uint32_t      requestLength;
    uint32_t      length;

    Start(fixture);
    LearnPeer(fixture);
    fixture->Now += 60 * SECOND;
    Drain(fixture);
    CHECK(fixture->SentCount == 0);

    requestLength = MakeEcho(request, 1, 16);
    Offer(fixture, request, requestLength);
    CHECK(fixture->SentCount == 2);
    CheckArp(&fixture->Sent[0], g_peerLink, 1, g_ourAddress, (uint8_t[6]) { 0 }, g_peerAddress);
    CheckEchoReply(&fixture->Sent[1], request, 20);

    // Another packet during the check sends no request of its own.
    Offer(fixture, request, requestLength);
    CHECK(fixture->SentCount == 3);
    CheckEchoReply(&fixture->Sent[2], request, 20);
    FinishTransmits(fixture);

    // After the answer the address is used without a check again.
    length = MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress);
    Offer(fixture, frame, length);
    fixture->Now += 59 * SECOND;
    Drain(fixture);
    Offer(fixture, request, requestLength);
    CHECK(fixture->SentCount == 4);
    CheckEchoReply(&fixture->Sent[3], request, 20);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.RequestsSent == 1 && stats.Unanswered == 0 && stats.Neighbors == 1);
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

// Reports a change of the carrier to the stack.
static void
SetLink(Fixture_t* fixture, bool up)
{
    struct ctt_netadapter_link link = {
        .status = up ? CTT_NETADAPTER_LINK_STATUS_UP : CTT_NETADAPTER_LINK_STATUS_DOWN
    };

    NetTestOnLink(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &link);
    Drain(fixture);
}

// The neighbors are dropped when the link goes down as well, since the cable may
// go to another network next. An address is then asked for again. A packet that
// waits for a neighbor fails with the link, as it does when the adapter goes.
static void
TestArpDropsNeighborsWithLink(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetArpStats_t  stats;
    NetIcmpStats_t icmp;
    uint8_t        request[MAX_FRAME];
    uint32_t       length;

    Start(fixture);
    LearnPeer(fixture);
    SetLink(fixture, false);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 0);

    // The reply waits for the link address of the peer.
    SetLink(fixture, true);
    length = MakeEcho(request, 1, 16);
    Offer(fixture, request, length);
    CHECK(fixture->SentCount == 1);
    CheckArp(&fixture->Sent[0], g_broadcastLink, 1, g_ourAddress, (uint8_t[6]) { 0 }, g_peerAddress);
    FinishTransmits(fixture);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    CHECK(stats.Neighbors == 1);

    SetLink(fixture, false);
    NetArpGetStats(fixture->Modules.Arp, &stats);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(stats.Neighbors == 0 && fixture->SentCount == 1);
    CHECK(icmp.RepliesAccepted == 1 && icmp.RepliesFailed == 1);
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

// Checks how many data frames of each sender the bridge counts for the only
// interface.
static void
CheckPlaces(Fixture_t* fixture, uint32_t icmp, uint32_t udp, uint32_t tcp)
{
    NetBridge_t*      bridge = NetCoreGetBridge(fixture->Core);
    NetInterfaceRef_t interface;
    const uint32_t*   inUse;

    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, &interface));
    inUse = bridge->TxDataInUse[interface.Slot];
    CHECK(inUse[NET_FRAME_SENDER_NONE] == 0 && inUse[NET_FRAME_SENDER_ICMP] == icmp);
    CHECK(inUse[NET_FRAME_SENDER_UDP] == udp && inUse[NET_FRAME_SENDER_TCP] == tcp);
}

static void
IgnoreDatagram(void* context, uint64_t now, NetPacketContext_t* packets, NetPacketRef_t* payload,
               const NetUdpDatagram_t* datagram)
{
    CHECK_OK(NetPacketRelease(packets, payload));
}

static void
IgnoreSendCompleted(void* context, oserr_t status)
{
    CHECK(status == OS_EOK);
}

// Each protocol names itself as the sender of its data frames, so the bridge
// counts them apart. The reply of ARP is a control frame and counts for none.
static void
TestProtocolsNameTheirFrames(void)
{
    const NetUdpHandlers_t handlers = { .Receive = IgnoreDatagram, .SendCompleted = IgnoreSendCompleted };
    Fixture_t*             fixture = calloc(1, sizeof(Fixture_t));
    NetPacketRef_t         payload = NET_PACKET_REF_INVALID;
    NetUdpSocketRef_t      socket;
    NetAddress_t           peer;
    // The IPv4 pseudo-header, and a SYN for a port that nobody listens on.
    uint8_t                segment[12 + 20] = { 0 };
    uint8_t                frame[MAX_FRAME];
    uint32_t               length;
    uint16_t               sum;

    Start(fixture);
    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 1);
    CheckPlaces(fixture, 0, 0, 0);

    Offer(fixture, frame, MakeEcho(frame, 1, 56));
    CHECK(fixture->SentCount == 2);
    CheckPlaces(fixture, 1, 0, 0);

    NetAddressFromIpv4(g_peerAddress, &peer);
    CHECK_OK(NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &socket));
    CHECK_OK(NetPacketCreate(NetCoreGetPackets(fixture->Core), 0, &payload));
    CHECK_OK(NetPacketAppendCopy(NetCoreGetPackets(fixture->Core), &payload, "data", 4));
    CHECK_OK(NetPacketSeal(NetCoreGetPackets(fixture->Core), &payload));
    CHECK_OK(NetUdpSocketSend(fixture->Modules.Udp, &socket, &peer, 7000, &payload, fixture->Now));
    CHECK(fixture->SentCount == 3);
    CheckPlaces(fixture, 1, 1, 0);

    // The answer of TCP is a reset.
    memcpy(&segment[0], g_peerAddress, 4);
    memcpy(&segment[4], g_ourAddress, 4);
    segment[9] = 6;
    segment[11] = 20;
    segment[12 + 0] = 0x9C;
    segment[12 + 3] = 81;
    segment[12 + 12] = 0x50;
    segment[12 + 13] = 0x02;
    sum = Checksum(segment, sizeof(segment));
    segment[12 + 16] = (uint8_t)(sum >> 8);
    segment[12 + 17] = (uint8_t)(sum & 0xFF);
    Offer(fixture, frame, MakeIpv4(frame, g_peerAddress, g_ourAddress, 6, 0, &segment[12], 20));
    CHECK(fixture->SentCount == 4);
    CheckPlaces(fixture, 1, 1, 1);

    FinishTransmits(fixture);
    CheckPlaces(fixture, 0, 0, 0);
    CHECK_OK(NetUdpSocketClose(fixture->Modules.Udp, &socket));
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
    CHECK(output.PacketsQueued == 1 && output.PacketsSent == 0);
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
    CHECK(output.WaitingSent == 1);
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
    CHECK(icmp.RepliesFailed == 1);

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
    Fixture_t*       fixture = calloc(1, sizeof(Fixture_t));
    NetIcmpStats_t   icmp;
    NetPacketStats_t packets;
    uint8_t          request[MAX_FRAME];
    uint8_t          frame[MAX_FRAME];
    uint32_t         length;
    uint32_t         i;

    Start(fixture);

    // Five requests arrive while the link address of the sender is unknown.
    // Four replies may wait, so the fifth takes the place of the first. One ARP
    // request is sent for all of them.
    for (i = 0; i < 5; i++) {
        length = MakeEcho(request, (uint16_t)(20 + i), 16);
        Offer(fixture, request, length);
    }
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.EchoRequests == 5 && icmp.RepliesAccepted == 5 && icmp.RepliesFailed == 1);
    CHECK(fixture->SentCount == 1 && BuffersInFlight(fixture) == 0);

    // The waiting frames leave through the four control places of the bridge, and
    // the ARP request has one of them until it ends.
    FinishTransmits(fixture);

    // The four that waited are sent once the peer answers.
    length = MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 5);
    FinishTransmits(fixture);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.RepliesSent == 4);

    // Now the address is known. The bridge has eight data places and keeps one
    // for UDP and one for TCP, so the seventh reply is refused.
    for (i = 0; i < 7; i++) {
        length = MakeEcho(request, (uint16_t)(40 + i), 16);
        Offer(fixture, request, length);
    }
    CHECK(fixture->SentCount == 11);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.RepliesAccepted == 11 && icmp.RepliesRefused == 1);
    NetPacketGetStats(NetCoreGetPackets(fixture->Core), &packets);
    CHECK(packets.PacketsInUse == 0);
    FinishTransmits(fixture);
    Stop(fixture);
    free(fixture);
}

/**
 * Packets sent with NetOutputSend, through the real IPv4 builder, ARP and bridge.
 */

// What the completions of the packets reported, by cookie.
typedef struct SentPackets {
    uint32_t Ended[16];
    oserr_t  Status[16];
} SentPackets_t;

static void
PacketEnded(void* context, uint64_t cookie, oserr_t status)
{
    SentPackets_t* packets = context;

    CHECK(cookie < 16);
    packets->Ended[cookie]++;
    packets->Status[cookie] = status;
}

// Appends the 8 bytes of the segment, which are at context.
static oserr_t
WriteEight(void* context, uint64_t now, NetPacketContext_t* packets, const NetOutputFrameInput_t* input,
           NetFrame_t* frame)
{
    return NetFrameAppend(frame, context, input->SegmentLength);
}

// Sends one packet of protocol 99 whose segment is 8 times the cookie.
static oserr_t
SendPacket(Fixture_t* fixture, SentPackets_t* packets, const uint8_t* destination, uint8_t cookie)
{
    uint8_t           segment[8];
    NetOutputPacket_t packet = {
        .Protocol = 99, .Ip = { .HopLimit = 64 },
        .WriteSegment = WriteEight, .WriteSegmentContext = segment, .SegmentLength = sizeof(segment),
        .Sender = NET_FRAME_SENDER_UDP,
        .Completion = { .Function = PacketEnded, .Context = packets, .Cookie = cookie }
    };

    memset(segment, cookie, sizeof(segment));
    NetAddressFromIpv4(destination, &packet.Target.Destination);
    return NetOutputSend(NetCoreGetOutput(fixture->Core), &packet, fixture->Now);
}

static void
CheckPacket(const SentFrame_t* sent, const uint8_t* link, const uint8_t* destination, uint8_t cookie)
{
    const uint8_t* ip = &sent->Bytes[14];
    uint32_t       i;

    CHECK(sent->Length == 14 + 20 + 8);
    CHECK(memcmp(&sent->Bytes[0], link, 6) == 0 && memcmp(&sent->Bytes[6], g_ourLink, 6) == 0);
    CHECK(sent->Bytes[12] == 0x08 && sent->Bytes[13] == 0x00);
    CHECK(ip[0] == 0x45 && ip[3] == 28 && ip[8] == 64 && ip[9] == 99 && Checksum(ip, 20) == 0);
    CHECK(memcmp(&ip[12], g_ourAddress, 4) == 0 && memcmp(&ip[16], destination, 4) == 0);
    for (i = 0; i < 8; i++) {
        CHECK(ip[20 + i] == cookie);
    }
}

// The peer is not known, so two packets wait for ARP. Meanwhile the packets to
// a known host fill the data places of the interface. The answer of the peer
// still lets the two go, through the control places. Every completion gets the
// result of the adapter once.
static void
TestSendWaitsForArp(void)
{
    static const uint8_t otherLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 9 };
    Fixture_t*           fixture = calloc(1, sizeof(Fixture_t));
    SentPackets_t        packets = { 0 };
    NetOutputStats_t     output;
    uint8_t              frame[MAX_FRAME];
    uint32_t             length;
    uint8_t              cookie;

    Start(fixture);
    length = MakeArp(frame, g_broadcastLink, 1, otherLink, g_otherAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    FinishTransmits(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;

    CHECK_STATUS(OS_EINPROGRESS, SendPacket(fixture, &packets, g_peerAddress, 1));
    CHECK_STATUS(OS_EINPROGRESS, SendPacket(fixture, &packets, g_peerAddress, 2));
    CHECK(fixture->SentCount == 1);
    CheckArp(&fixture->Sent[0], g_broadcastLink, 1, g_ourAddress, (uint8_t[6]) { 0 }, g_peerAddress);

    // One sender alone gets 6 of the 8 data places.
    for (cookie = 3; cookie < 9; cookie++) {
        CHECK_OK(SendPacket(fixture, &packets, g_otherAddress, cookie));
        CheckPacket(&fixture->Sent[cookie - 2], otherLink, g_otherAddress, cookie);
    }
    CHECK_STATUS(OS_EBUSY, SendPacket(fixture, &packets, g_otherAddress, 9));
    CHECK(fixture->SentCount == 7);

    length = MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress);
    Offer(fixture, frame, length);
    CHECK(fixture->SentCount == 9 && packets.Ended[1] == 0 && packets.Ended[2] == 0);
    CheckPacket(&fixture->Sent[7], g_peerLink, g_peerAddress, 1);
    CheckPacket(&fixture->Sent[8], g_peerLink, g_peerAddress, 2);

    FinishTransmits(fixture);
    for (cookie = 1; cookie < 9; cookie++) {
        CHECK(packets.Ended[cookie] == 1 && packets.Status[cookie] == OS_EOK);
    }
    CHECK(packets.Ended[9] == 0);
    NetOutputGetStats(NetCoreGetOutput(fixture->Core), &output);
    CHECK(output.PacketsSent == 6 && output.PacketsQueued == 2 && output.PacketsRefused == 1);
    CHECK(output.WaitingSent == 2 && output.WaitingNoRoom == 0);
    Stop(fixture);
    free(fixture);
}

// A packet to a broadcast address gets the Ethernet broadcast address, and ARP
// asks the link nothing.
static void
TestSendToBroadcast(void)
{
    static const uint8_t destinations[2][4] = { { 255, 255, 255, 255 }, { 10, 0, 0, 255 } };
    Fixture_t*           fixture = calloc(1, sizeof(Fixture_t));
    SentPackets_t        packets = { 0 };
    NetOutputPacket_t    packet = {
        .Target = { .Broadcast = NET_OUTPUT_BROADCAST_ALLOWED }, .Protocol = 99, .Ip = { .HopLimit = 64 },
        .WriteSegment = WriteEight, .SegmentLength = 8, .Sender = NET_FRAME_SENDER_UDP,
        .Completion = { .Function = PacketEnded, .Context = &packets }
    };
    NetArpStats_t        arp;
    uint8_t              segment[8];
    uint32_t             i;

    Start(fixture);
    packet.WriteSegmentContext = segment;
    for (i = 0; i < 2; i++) {
        memset(segment, (int)i, sizeof(segment));
        NetAddressFromIpv4(destinations[i], &packet.Target.Destination);
        packet.Completion.Cookie = i;
        CHECK_OK(NetOutputSend(NetCoreGetOutput(fixture->Core), &packet, fixture->Now));
        CHECK(fixture->SentCount == i + 1);
        CheckPacket(&fixture->Sent[i], g_broadcastLink, destinations[i], (uint8_t)i);
    }
    FinishTransmits(fixture);
    CHECK(packets.Ended[0] == 1 && packets.Status[0] == OS_EOK);
    CHECK(packets.Ended[1] == 1 && packets.Status[1] == OS_EOK);
    NetArpGetStats(fixture->Modules.Arp, &arp);
    CHECK(arp.RequestsSent == 0 && arp.Neighbors == 0);
    Stop(fixture);
    free(fixture);
}

// A waiting packet ends when the link goes down, when nobody answers and when
// the stack shuts down.
static void
TestSendEndsWithLink(void)
{
    Fixture_t*    fixture = calloc(1, sizeof(Fixture_t));
    SentPackets_t packets = { 0 };
    uint32_t      i;

    Start(fixture);
    CHECK_STATUS(OS_EINPROGRESS, SendPacket(fixture, &packets, g_peerAddress, 1));
    SetLink(fixture, false);
    CHECK(packets.Ended[1] == 1 && packets.Status[1] == OS_EHOSTUNREACHABLE);
    CHECK_STATUS(OS_EHOSTUNREACHABLE, SendPacket(fixture, &packets, g_peerAddress, 2));
    SetLink(fixture, true);

    CHECK_STATUS(OS_EINPROGRESS, SendPacket(fixture, &packets, g_peerAddress, 3));
    for (i = 0; i < 3; i++) {
        CHECK(packets.Ended[3] == 0);
        fixture->Now += SECOND;
        Drain(fixture);
    }
    CHECK(packets.Ended[3] == 1 && packets.Status[3] == OS_EHOSTUNREACHABLE);

    CHECK_STATUS(OS_EINPROGRESS, SendPacket(fixture, &packets, g_otherAddress, 4));
    Stop(fixture);
    CHECK(packets.Ended[4] == 1 && packets.Status[4] == OS_ECANCELLED);
    CHECK(packets.Ended[1] == 1 && packets.Ended[2] == 0 && packets.Ended[3] == 1);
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
    NetIcmpStats_t icmp;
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

    // For another host, and for a multicast group nobody joined.
    length = MakeIpv4(frame, g_peerAddress, g_otherAddress, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    length = MakeIpv4(frame, g_peerAddress, group, 1, 0, message, messageLength);
    Offer(fixture, frame, length);

    // For everyone on the link: IPv4 hands it to ICMP, which answers no echo
    // request to a broadcast (RFC 1122 section 3.2.2.6).
    length = MakeIpv4(frame, g_peerAddress, (uint8_t[4]) { 255, 255, 255, 255 }, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(icmp.EchoRequests == 1 && icmp.EchoToBroadcast == 1 && icmp.RepliesAccepted == 0);

    // TCP gets it, and drops it without an answer since it is no TCP segment.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_TCP, 0, message, messageLength);
    Offer(fixture, frame, length);

    // SCTP (132) has no handler.
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, 132, 0, message, messageLength);
    Offer(fixture, frame, length);

    NetIpv4GetStats(fixture->Modules.Ipv4, &stats);
    CHECK(stats.Received == 16 && stats.Delivered == 2);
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
    .ReachableNanoseconds = 60 * SECOND, .StaleNanoseconds = 600 * SECOND, .UnreachableNanoseconds = 3 * SECOND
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
    const NetIcmpConfig_t config = { .HopLimit = 64, .ErrorsPerSecond = 1, .ErrorBurst = 1 };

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

static NetIcmpStats_t
IcmpStatsOf(NetIcmp_t* icmp)
{
    NetIcmpStats_t stats;

    NetIcmpGetStats(icmp, &stats);
    return stats;
}

// The directed broadcast 10.0.0.255 of 10.0.0.1/24 reaches IPv4, which
// marks it as a broadcast, and ICMP answers no echo request to it. The
// broadcast of another subnet is not for this host, and neither is
// 10.0.0.255 once the address is a /31, which has no broadcast.
static void
TestDirectedBroadcastReceive(void)
{
    Fixture_t*            fixture = calloc(1, sizeof(Fixture_t));
    NetIpv4Stats_t        ipv4;
    NetIcmpStats_t        icmp;
    NetAddress_t          ours = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 1 } };
    NetAddressEntry_t     entry;
    NetInterfaceAddress_t narrow;
    NetAddressRef_t       ref;
    uint8_t               frame[MAX_FRAME];
    uint8_t               message[MAX_FRAME];
    uint32_t              messageLength = MakeEchoMessage(message, 1, 32);
    uint32_t              length;

    Start(fixture);
    LearnPeer(fixture);
    length = MakeIpv4(frame, g_peerAddress, (uint8_t[4]) { 10, 0, 0, 255 }, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    length = MakeIpv4(frame, g_peerAddress, (uint8_t[4]) { 10, 0, 1, 255 }, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    NetIpv4GetStats(fixture->Modules.Ipv4, &ipv4);
    NetIcmpGetStats(fixture->Modules.Icmp, &icmp);
    CHECK(ipv4.Delivered == 1 && ipv4.Dropped[NET_IPV4_DROP_NOT_LOCAL] == 1);
    CHECK(icmp.EchoRequests == 1 && icmp.EchoToBroadcast == 1 && icmp.RepliesAccepted == 0);
    CHECK(fixture->SentCount == 0);

    // The same address as a /31.
    CHECK_OK(NetAddressTableFindLocal(NetCoreGetAddresses(fixture->Core), &ours, &entry));
    narrow = entry.Value;
    narrow.PrefixLength = 31;
    CHECK_OK(NetAddressTableRemove(NetCoreGetAddresses(fixture->Core), &entry.Self));
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(fixture->Core), &narrow, &ref));
    length = MakeIpv4(frame, g_peerAddress, (uint8_t[4]) { 10, 0, 0, 255 }, 1, 0, message, messageLength);
    Offer(fixture, frame, length);
    NetIpv4GetStats(fixture->Modules.Ipv4, &ipv4);
    CHECK(ipv4.Delivered == 1 && ipv4.Dropped[NET_IPV4_DROP_NOT_LOCAL] == 2);
    CHECK(BuffersInFlight(fixture) == 0);
    Stop(fixture);
    free(fixture);
}

/**
 * Destination unreachable. The tests call NetIcmpSendUnreachable the way a
 * transport does, with datagrams of their own, since IPv4 hands a transport
 * no fragment, no datagram from a bad source and no broadcast to a subnet.
 */

// Sends destination unreachable for a datagram from source to destination,
// built with MakeIpv4. fragment is written into the fragment field. The
// datagram stays with the caller, so it is released here afterwards.
static oserr_t
SendUnreachable(Fixture_t* fixture, NetIcmp_t* icmp, const uint8_t* source, const uint8_t* destination,
                uint8_t protocol, uint32_t optionBytes, const uint8_t* payload, uint32_t payloadLength,
                uint16_t fragment, uint8_t code)
{
    NetPacketContext_t* packets = NetCoreGetPackets(fixture->Core);
    NetIpv4Header_t     header;
    NetPacketRef_t      packet;
    uint8_t             frame[MAX_FRAME];
    uint32_t            headerSize = 20 + optionBytes;
    uint32_t            length;
    oserr_t             oserr;

    length = MakeIpv4(frame, source, destination, protocol, optionBytes, payload, payloadLength);
    frame[14 + 6] = (uint8_t)(fragment >> 8);
    frame[14 + 7] = (uint8_t)(fragment & 0xFF);
    packet = MakePacket(packets, frame, length);
    CHECK_OK(NetPacketSetLayer(packets, &packet, NET_PACKET_LAYER_NETWORK, 14, headerSize + payloadLength));

    memset(&header, 0, sizeof(header));
    NetAddressFromIpv4(source, &header.Source);
    NetAddressFromIpv4(destination, &header.Destination);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, &header.Interface));
    header.Protocol = protocol;
    header.HopLimit = 50;
    header.PayloadOffset = 14 + headerSize;
    header.PayloadLength = payloadLength;

    oserr = NetIcmpSendUnreachable(icmp, fixture->Now, &packet, &header, code);
    CHECK(NetPacketRefIsValid(&packet));
    CHECK_OK(NetPacketRelease(packets, &packet));
    return oserr;
}

// SendUnreachable for a UDP datagram without options, with code 3.
static oserr_t
UnreachableForUdp(Fixture_t* fixture, NetIcmp_t* icmp, const uint8_t* source, const uint8_t* destination,
                  const uint8_t* payload, uint32_t payloadLength, uint16_t fragment)
{
    return SendUnreachable(fixture, icmp, source, destination, NET_IP_PROTOCOL_UDP, 0, payload, payloadLength,
                           fragment, NET_ICMP_UNREACHABLE_PORT);
}

// SendUnreachable for an ICMP message from the peer, with code 3.
static oserr_t
UnreachableForIcmp(Fixture_t* fixture, NetIcmp_t* icmp, const uint8_t* destination, const uint8_t* message,
                   uint32_t length)
{
    return SendUnreachable(fixture, icmp, g_peerAddress, destination, NET_IP_PROTOCOL_ICMP, 0, message, length, 0,
                           NET_ICMP_UNREACHABLE_PORT);
}

// Reports the end of the frames that were sent, and forgets them.
static void
Settle(Fixture_t* fixture)
{
    FinishTransmits(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;
}

static void
AddOurAddress(Fixture_t* fixture, const uint8_t* bytes)
{
    NetInterfaceAddress_t address = {
        .Address = { .Family = NET_FAMILY_IPV4 }, .PrefixLength = 24,
        .State = NET_ADDRESS_PREFERRED, .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    NetAddressRef_t ref;

    memcpy(address.Address.Bytes, bytes, 4);
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, &address.Interface));
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(fixture->Core), &address, &ref));
}

// Checks that a sent frame is destination unreachable with a code, from one
// of our addresses to the peer, that quotes quoteLength bytes of a datagram
// frame from its IPv4 header on.
static void
CheckUnreachable(const SentFrame_t* sent, const uint8_t* source, uint8_t code, const uint8_t* datagram,
                 uint32_t quoteLength)
{
    const uint8_t* ip = &sent->Bytes[14];
    const uint8_t* message = &ip[20];

    CHECK(sent->Length == 14 + 20 + 8 + quoteLength);
    CHECK(memcmp(&sent->Bytes[0], g_peerLink, 6) == 0 && memcmp(&sent->Bytes[6], g_ourLink, 6) == 0);
    CHECK(ip[9] == NET_IP_PROTOCOL_ICMP && ip[8] == 64 && (uint32_t)((ip[2] << 8) | ip[3]) == 20 + 8 + quoteLength);
    CHECK(memcmp(&ip[12], source, 4) == 0 && memcmp(&ip[16], g_peerAddress, 4) == 0);
    CHECK(message[0] == 3 && message[1] == code && Checksum(message, 8 + quoteLength) == 0);
    CHECK(message[4] == 0 && message[5] == 0 && message[6] == 0 && message[7] == 0);
    CHECK(memcmp(&message[8], &datagram[14], quoteLength) == 0);
}

// The message quotes the IPv4 header with its options and the first eight
// bytes of the payload, or fewer when the payload is shorter.
static void
TestUnreachableMessage(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetIcmp_t*     icmp;
    NetIcmpStats_t stats;
    uint8_t        datagram[MAX_FRAME];
    uint8_t        payload[20];
    uint32_t       i;

    for (i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(0x40 + i);
    }
    Start(fixture);
    LearnPeer(fixture);
    icmp = fixture->Modules.Icmp;

    CHECK_OK(SendUnreachable(fixture, icmp, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 4, payload, 20, 0, 3));
    MakeIpv4(datagram, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 4, payload, 20);
    CHECK(fixture->SentCount == 1);
    CheckUnreachable(&fixture->Sent[0], g_ourAddress, 3, datagram, 24 + 8);
    Settle(fixture);

    CHECK_OK(SendUnreachable(fixture, icmp, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 0, payload, 3, 0, 2));
    MakeIpv4(datagram, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 0, payload, 3);
    CheckUnreachable(&fixture->Sent[0], g_ourAddress, 2, datagram, 20 + 3);
    Settle(fixture);

    CHECK_OK(SendUnreachable(fixture, icmp, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 0, payload, 8, 0, 15));
    MakeIpv4(datagram, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 0, payload, 8);
    CheckUnreachable(&fixture->Sent[0], g_ourAddress, 15, datagram, 20 + 8);
    Settle(fixture);

    // A link header of 18 bytes, as with a VLAN tag. The quote starts where
    // IPv4 recorded the start of the datagram.
    {
        NetPacketContext_t* packets = NetCoreGetPackets(fixture->Core);
        NetIpv4Header_t     header;
        NetPacketRef_t      packet;
        uint8_t             tagged[MAX_FRAME];
        uint32_t            length;

        length = MakeIpv4(datagram, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 0, payload, 12);
        memcpy(tagged, datagram, 14);
        memset(&tagged[14], 0xEE, 4);
        memcpy(&tagged[18], &datagram[14], length - 14);
        packet = MakePacket(packets, tagged, length + 4);
        CHECK_OK(NetPacketSetLayer(packets, &packet, NET_PACKET_LAYER_NETWORK, 18, 20 + 12));
        memset(&header, 0, sizeof(header));
        NetAddressFromIpv4(g_peerAddress, &header.Source);
        NetAddressFromIpv4(g_ourAddress, &header.Destination);
        CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, &header.Interface));
        header.Protocol = NET_IP_PROTOCOL_UDP;
        header.PayloadOffset = 18 + 20;
        header.PayloadLength = 12;
        CHECK_OK(NetIcmpSendUnreachable(icmp, fixture->Now, &packet, &header, 3));
        CHECK_OK(NetPacketRelease(packets, &packet));
        CheckUnreachable(&fixture->Sent[0], g_ourAddress, 3, datagram, 20 + 8);
        Settle(fixture);
    }

    stats = IcmpStatsOf(icmp);
    CHECK(stats.ErrorsAccepted == 4 && stats.ErrorsSent == 4 && stats.ErrorsFailed == 0);
    CHECK(stats.RepliesAccepted == 0 && stats.RepliesSent == 0);
    Stop(fixture);
    free(fixture);
}

// An error that waits for the link address of its destination when the stack
// shuts down ends as failed.
static void
TestUnreachableFails(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetIcmpStats_t stats;
    uint8_t        payload[8] = { 0 };

    Start(fixture);
    CHECK_OK(UnreachableForUdp(fixture, fixture->Modules.Icmp, g_otherAddress, g_ourAddress, payload, 8, 0));
    FinishTransmits(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    stats = IcmpStatsOf(fixture->Modules.Icmp);
    CHECK(stats.ErrorsAccepted == 1 && stats.ErrorsFailed == 1 && stats.ErrorsSent == 0);
    CHECK(stats.RepliesFailed == 0);
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// The error leaves from the address the datagram was sent to, when that is
// an address of the interface.
static void
TestUnreachableSource(void)
{
    Fixture_t* fixture = calloc(1, sizeof(Fixture_t));
    uint8_t    datagram[MAX_FRAME];
    uint8_t    payload[8] = { 0 };
    uint8_t    second[4] = { 10, 0, 0, 5 };

    Start(fixture);
    AddOurAddress(fixture, second);
    LearnPeer(fixture);

    CHECK_OK(UnreachableForUdp(fixture, fixture->Modules.Icmp, g_peerAddress, second, payload, 8, 0));
    MakeIpv4(datagram, g_peerAddress, second, NET_IP_PROTOCOL_UDP, 0, payload, 8);
    CheckUnreachable(&fixture->Sent[0], second, 3, datagram, 28);
    Settle(fixture);

    // An address of nobody here cannot be the source, so the output engine
    // picks one.
    CHECK_OK(UnreachableForUdp(fixture, fixture->Modules.Icmp, g_peerAddress, g_otherAddress, payload, 8, 0));
    MakeIpv4(datagram, g_peerAddress, g_otherAddress, NET_IP_PROTOCOL_UDP, 0, payload, 8);
    CheckUnreachable(&fixture->Sent[0], g_ourAddress, 3, datagram, 28);
    Stop(fixture);
    free(fixture);
}

static void
TestUnreachableChecks(void)
{
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetPacketContext_t* packets;
    NetIcmp_t*          icmp;
    NetIcmpStats_t      stats;
    NetIpv4Header_t     header;
    NetPacketRef_t      packet;
    uint8_t             frame[MAX_FRAME];
    uint8_t             payload[8] = { 0 };
    uint32_t            length;
    uint32_t            i;

    Start(fixture);
    LearnPeer(fixture);
    icmp = fixture->Modules.Icmp;
    packets = NetCoreGetPackets(fixture->Core);

    CHECK_STATUS(OS_EINVALPARAMS, SendUnreachable(fixture, icmp, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 0,
                                                  payload, 8, 0, NET_ICMP_UNREACHABLE_MAX_CODE + 1));
    length = MakeIpv4(frame, g_peerAddress, g_ourAddress, NET_IP_PROTOCOL_UDP, 0, payload, 8);
    packet = MakePacket(packets, frame, length);
    memset(&header, 0, sizeof(header));
    NetAddressFromIpv4(g_peerAddress, &header.Source);
    NetAddressFromIpv4(g_ourAddress, &header.Destination);
    header.Protocol = NET_IP_PROTOCOL_UDP;
    header.PayloadOffset = 34;
    header.PayloadLength = 8;
    CHECK_STATUS(OS_EINVALPARAMS, NetIcmpSendUnreachable(NULL, fixture->Now, &packet, &header, 3));
    CHECK_STATUS(OS_EINVALPARAMS, NetIcmpSendUnreachable(icmp, fixture->Now, NULL, &header, 3));
    CHECK_STATUS(OS_EINVALPARAMS, NetIcmpSendUnreachable(icmp, fixture->Now, &packet, NULL, 3));
    // A datagram whose IPv4 range was never recorded.
    CHECK_STATUS(OS_EINVALPARAMS, NetIcmpSendUnreachable(icmp, fixture->Now, &packet, &header, 3));
    CHECK_OK(NetPacketRelease(packets, &packet));

    stats = IcmpStatsOf(icmp);
    CHECK(stats.ErrorsAccepted == 0 && stats.ErrorsRefused == 0 && fixture->SentCount == 0);
    for (i = 0; i < NET_ICMP_SUPPRESS_COUNT; i++) {
        CHECK(stats.ErrorsSuppressed[i] == 0);
    }
    Stop(fixture);
    free(fixture);
}

// No error answers an ICMP error, a broadcast or multicast datagram, a
// fragment other than the first, or a source that is not one host. Each is
// counted for its first reason.
static void
TestUnreachableRules(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetIcmp_t*     icmp;
    NetIcmpStats_t stats;
    uint8_t        message[8] = { 0 };
    uint8_t        errorTypes[] = { 3, 4, 5, 11, 12 };
    uint8_t        broadcast[4] = { 255, 255, 255, 255 };
    uint8_t        group[4] = { 224, 0, 0, 1 };
    uint32_t       i;

    Start(fixture);
    LearnPeer(fixture);
    icmp = fixture->Modules.Icmp;

    for (i = 0; i < sizeof(errorTypes); i++) {
        message[0] = errorTypes[i];
        CHECK_STATUS(OS_ECANCELLED, UnreachableForIcmp(fixture, icmp, g_ourAddress, message, 8));
    }
    // An ICMP message without a type byte, and an error to a broadcast
    // address, which is counted as an answer to an error only.
    CHECK_STATUS(OS_ECANCELLED, UnreachableForIcmp(fixture, icmp, g_ourAddress, message, 0));
    message[0] = 3;
    CHECK_STATUS(OS_ECANCELLED, UnreachableForIcmp(fixture, icmp, broadcast, message, 8));

    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, g_peerAddress, broadcast, message, 8, 0));
    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, g_peerAddress, group, message, 8, 0));

    // Fragments other than the first, with the lowest and the highest bit of
    // the offset.
    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, g_peerAddress, g_ourAddress, message, 8, 0x0001));
    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, g_peerAddress, g_ourAddress, message, 8, 0x1000));

    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, (uint8_t[4]) { 0 }, g_ourAddress, message, 8, 0));
    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, broadcast, g_ourAddress, message, 8, 0));
    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, group, g_ourAddress, message, 8, 0));
    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, (uint8_t[4]) { 127, 0, 0, 1 }, g_ourAddress, message,
                                                  8, 0));

    stats = IcmpStatsOf(icmp);
    CHECK(stats.ErrorsSuppressed[NET_ICMP_SUPPRESS_ICMP_ERROR] == 7);
    CHECK(stats.ErrorsSuppressed[NET_ICMP_SUPPRESS_DESTINATION] == 2);
    CHECK(stats.ErrorsSuppressed[NET_ICMP_SUPPRESS_FRAGMENT] == 2);
    CHECK(stats.ErrorsSuppressed[NET_ICMP_SUPPRESS_SOURCE] == 4);
    CHECK(stats.ErrorsSuppressed[NET_ICMP_SUPPRESS_RATE] == 0);
    CHECK(stats.ErrorsAccepted == 0 && fixture->SentCount == 0);

    // These are answered: ICMP queries, a first fragment with more to come, a
    // datagram that must not be fragmented, and a datagram of another
    // protocol whose first byte looks like an ICMP error.
    message[0] = 8;
    CHECK_OK(UnreachableForIcmp(fixture, icmp, g_ourAddress, message, 8));
    Settle(fixture);
    message[0] = 0;
    CHECK_OK(UnreachableForIcmp(fixture, icmp, g_ourAddress, message, 8));
    Settle(fixture);
    CHECK_OK(UnreachableForUdp(fixture, icmp, g_peerAddress, g_ourAddress, message, 8, 0x2000));
    Settle(fixture);
    CHECK_OK(UnreachableForUdp(fixture, icmp, g_peerAddress, g_ourAddress, message, 8, 0x4000));
    Settle(fixture);
    message[0] = 3;
    CHECK_OK(UnreachableForUdp(fixture, icmp, g_peerAddress, g_ourAddress, message, 8, 0));
    Settle(fixture);
    CHECK(IcmpStatsOf(icmp).ErrorsSent == 5);
    Stop(fixture);
    free(fixture);
}

// Makes a stack with ARP, IPv4 and an ICMP module with its own settings, and
// one adapter with the peer learned.
static NetIcmp_t*
StartWithIcmp(Fixture_t* fixture, const NetIcmpConfig_t* config)
{
    NetModuleServices_t services;
    NetIcmp_t*          icmp = NULL;

    CreateStack(fixture);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetArpAdd(&services, &g_arpConfig, &fixture->Modules.Arp));
    CHECK_OK(NetIpv4Add(&services, &fixture->Modules.Ipv4));
    CHECK_OK(NetIcmpAdd(&services, fixture->Modules.Ipv4, config, &icmp));
    fixture->Modules.Icmp = icmp;
    AttachAdapter(fixture);
    LearnPeer(fixture);
    return icmp;
}

// Two errors per second with a burst of two. A token comes back every half
// second, and datagrams that a rule keeps back take none.
static void
TestUnreachableRateLimit(void)
{
    Fixture_t*            fixture = calloc(1, sizeof(Fixture_t));
    const NetIcmpConfig_t config = { .HopLimit = 64, .ErrorsPerSecond = 2, .ErrorBurst = 2 };
    uint8_t               broadcast[4] = { 255, 255, 255, 255 };
    uint8_t               payload[8] = { 0 };
    NetIcmp_t*            icmp = StartWithIcmp(fixture, &config);
    uint64_t              start = fixture->Now;

#define SEND_ERROR() UnreachableForUdp(fixture, icmp, g_peerAddress, g_ourAddress, payload, 8, 0)

    CHECK_OK(SEND_ERROR());
    Settle(fixture);
    CHECK_OK(SEND_ERROR());
    Settle(fixture);
    CHECK_STATUS(OS_ECANCELLED, SEND_ERROR());

    fixture->Now = start + SECOND / 2 - 1;
    CHECK_STATUS(OS_ECANCELLED, SEND_ERROR());
    fixture->Now = start + SECOND / 2;
    CHECK_OK(SEND_ERROR());
    Settle(fixture);

    fixture->Now = start + SECOND;
    CHECK_STATUS(OS_ECANCELLED, UnreachableForUdp(fixture, icmp, g_peerAddress, broadcast, payload, 8, 0));
    CHECK_OK(SEND_ERROR());
    Settle(fixture);
    CHECK_STATUS(OS_ECANCELLED, SEND_ERROR());

    // A long pause fills the bucket up to its burst and no further.
    fixture->Now = start + 10 * SECOND;
    CHECK_OK(SEND_ERROR());
    Settle(fixture);
    CHECK_OK(SEND_ERROR());
    Settle(fixture);
    CHECK_STATUS(OS_ECANCELLED, SEND_ERROR());

#undef SEND_ERROR

    CHECK(IcmpStatsOf(icmp).ErrorsSuppressed[NET_ICMP_SUPPRESS_RATE] == 4);
    CHECK(IcmpStatsOf(icmp).ErrorsSuppressed[NET_ICMP_SUPPRESS_DESTINATION] == 1);
    CHECK(IcmpStatsOf(icmp).ErrorsSent == 6);
    Stop(fixture);
    free(fixture);
}

// The rate limit must lie within its range. The module is never handed to
// the stack here, so an accepted one is freed by the test.
static void
TestIcmpConfigChecks(void)
{
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    NetModuleServices_t capturing;
    CapturedModule_t    captured;
    NetIcmpConfig_t     config = { .HopLimit = 64, .ErrorsPerSecond = 1, .ErrorBurst = 1 };
    NetIcmp_t*          icmp = NULL;

    CreateStack(fixture);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetIpv4Add(&services, &fixture->Modules.Ipv4));
    CapturingServices(fixture, &captured, &capturing);

    config.HopLimit = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetIcmpAdd(&capturing, fixture->Modules.Ipv4, &config, &icmp));
    config.HopLimit = 64;
    config.ErrorsPerSecond = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetIcmpAdd(&capturing, fixture->Modules.Ipv4, &config, &icmp));
    config.ErrorsPerSecond = 1000000001;
    CHECK_STATUS(OS_EINVALPARAMS, NetIcmpAdd(&capturing, fixture->Modules.Ipv4, &config, &icmp));
    config.ErrorsPerSecond = 1;
    config.ErrorBurst = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetIcmpAdd(&capturing, fixture->Modules.Ipv4, &config, &icmp));
    CHECK(captured.Count == 0 && icmp == NULL);

    config.ErrorsPerSecond = 1000000000;
    config.ErrorBurst = 1;
    CHECK_OK(NetIcmpAdd(&capturing, fixture->Modules.Ipv4, &config, &icmp));
    CHECK(captured.Count == 1);
    captured.Module.Destroy(captured.Module.Context);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

int
main(void)
{
    TestArpAnswersRequest();
    TestArpIgnoresOthers();
    TestArpMalformed();
    TestArpForgetsNeighbor();
    TestArpChecksNeighbor();
    TestArpDropsNeighborsWithAdapter();
    TestArpDropsNeighborsWithLink();
    TestEchoToKnownNeighbor();
    TestProtocolsNameTheirFrames();
    TestEchoSizes();
    TestEchoResolvesNeighbor();
    TestEchoToSilentNeighbor();
    TestEchoFloodIsLimited();
    TestSendWaitsForArp();
    TestSendToBroadcast();
    TestSendEndsWithLink();
    TestIpv4Drops();
    TestDirectedBroadcastReceive();
    TestIcmpChecks();
    TestInterfaceDown();
    TestIpv4CountsInternalErrors();
    TestArpCountsFramesAfterQuiesce();
    TestIcmpIsIdleWithoutPendingReplies();
    TestUnreachableMessage();
    TestUnreachableSource();
    TestUnreachableFails();
    TestUnreachableChecks();
    TestUnreachableRules();
    TestUnreachableRateLimit();
    TestIcmpConfigChecks();
    printf("ipv4_test: ok\n");
    return 0;
}
