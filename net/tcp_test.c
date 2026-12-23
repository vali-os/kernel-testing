/**
 * Host tests for TCP over IPv4 (tcp/tcp.h): records, ports, first sequence
 * numbers, both handshakes, resets, close and timers (stage T2), and text
 * received into the receive buffer of a socket (stage T3, receive side).
 *
 * The tests build the stack with ARP, IPv4 and TCP. Frames go in the way an
 * adapter delivers them, and the tests check the frames the stack hands to the
 * adapter byte by byte. The adapter is a model that records every transmit
 * with its checksum request, and the clock is set by the test. The sockets
 * are plain records behind the seven functions of NetTcpHandlers_t. A few
 * checks read the private record (tcp-private.h) for values that cannot be
 * seen on the wire, such as the MSS of the peer.
 *
 * The receive buffer of a test socket is a ring of Space bytes. ReceiveSpans
 * hands out newly allocated blocks of exactly the length asked for, and the
 * blocks are copied into the ring and freed at the next call of a function
 * of the same socket. AddressSanitizer therefore catches a write past a span
 * and a write after the spans stopped being valid. The ring counts the
 * writes of each place, so a byte written twice is seen, and a commit checks
 * that every byte it makes readable was written. Each byte the peer sends is
 * a function of its sequence number (PeerByte), so the bytes the client
 * reads are checked against their place in the stream.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core_access.h"
#include "protocols/ipv4/arp.h"
#include "protocols/ipv4/ipv4.h"
#include "protocols/tcp/tcp-private.h"
#include <ds/hash_sip.h>

#define DEVICE   1
#define PORT     0
#define INSTANCE 1

#define MILLISECOND 1000000ULL
#define SECOND      1000000000ULL

#define MAX_FRAME   1600
#define RX_BUFFERS  16
#define SENT_FRAMES 64
#define MAX_EVENTS  16
// The largest receive buffer of a test socket that takes text, and the most
// blocks of ReceiveSpans that wait to be copied into their buffers.
#define RING_SIZE   8192
#define MAX_PENDING 8
// The ring of the send buffer of a test socket. An odd size makes the bytes
// wrap at odd places.
#define SEND_RING_SIZE 16383

#define ETHERNET_SIZE 14
#define IPV4_SIZE     20
#define TCP_SIZE      20
#define TCP_START     (ETHERNET_SIZE + IPV4_SIZE)

// The flags of a TCP header, written out here so a mistake in the module is
// not repeated.
#define FIN 0x01
#define SYN 0x02
#define RST 0x04
#define PSH 0x08
#define ACK 0x10

// The settings of the module in most tests. The hop limit is an unusual value,
// so a frame of this module is told from others.
#define TEST_HOP_LIMIT   33
#define TEST_SOCKETS     6
#define TEST_SEGMENTS    4
#define TEST_BACKLOG     2
#define TEST_DATA_RETRIES 3
#define TEST_FIN_WAIT_2  (30 * SECOND)
#define TEST_TIME_WAIT   (60 * SECOND)
#define TEST_INCOMING    (10 * SECOND)
#define TEST_REPLY_BURST 3
#define TEST_REPLY_RATE  10
#define EPHEMERAL_FIRST  40000
#define EPHEMERAL_LAST   40003

// The window a test socket reports, the window and MSS of the peer, and its
// ports and first sequence number.
#define SOCKET_SPACE 4000
#define PEER_WINDOW  5000
#define PEER_MSS     1200
#define PEER_PORT    7000
#define LISTEN_PORT  80
#define PEER_ISN     0x10000000U
// The MTU of the adapter less 40 bytes of IPv4 and TCP header.
#define OUR_MSS      1460
// What the random source returns while the module draws its sequence key.
#define KEY_RANDOM   0x01020304U

static const uint8_t g_ourLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 1 };
static const uint8_t g_peerLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 2 };
static const uint8_t g_broadcastLink[NET_MAC_SIZE] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t g_ourAddress[4] = { 10, 0, 0, 1 };
static const uint8_t g_peerAddress[4] = { 10, 0, 0, 2 };
static const uint8_t g_otherPeerAddress[4] = { 10, 0, 0, 3 };
// A host on the link that answers no ARP request.
static const uint8_t g_silentAddress[4] = { 10, 0, 0, 9 };
static const uint8_t g_broadcastAddress[4] = { 255, 255, 255, 255 };
static const uint8_t g_directedAddress[4] = { 10, 0, 0, 255 };

typedef struct TestSocket TestSocket_t;

/**
 * Which buffer a block of a span call belongs to.
 */
enum PendingKind {
    // A block of ReceiveSpans, copied into the receive ring when it goes.
    PENDING_RECEIVE = 0,
    // A block of SendSpans, a copy of bytes of the send ring. It is only
    // freed when it goes.
    PENDING_SEND
};

/**
 * A block that ReceiveSpans or SendSpans handed out. It goes at the next call
 * of a function of the socket, or when the test ends, where a receive block
 * is freed without a copy.
 */
typedef struct PendingSpan {
    TestSocket_t*    Socket;
    enum PendingKind Kind;
    uint32_t         Place;
    uint32_t         Length;
    uint8_t*         Data;
} PendingSpan_t;

typedef struct SentFrame {
    uint8_t                Bytes[MAX_FRAME];
    uint32_t               Length;
    uint64_t               Cookie;
    NetAdapterTxChecksum_t Checksum;
} SentFrame_t;

typedef struct Fixture {
    NetCore_t*        Core;
    NetArp_t*         Arp;
    NetIpv4_t*        Ipv4;
    NetTcp_t*         Tcp;
    uint64_t          Now;
    NetInterfaceRef_t Interface;
    // What the random source returns: the offset into the ephemeral range,
    // and each 32 bits of the sequence key.
    uint32_t          Random;

    uint8_t           Rx[RX_BUFFERS][MAX_FRAME];
    bool              InFlight[RX_BUFFERS];

    uint8_t           TxBuffer[MAX_FRAME];
    SentFrame_t       Sent[SENT_FRAMES];
    uint32_t          SentCount;
    uint32_t          Finished;
    // While set, the adapter has no transmit slot, so a send finds no room.
    bool              TxBusy;

    PendingSpan_t     Pending[MAX_PENDING];
    uint32_t          PendingCount;
} Fixture_t;

/**
 * What a test socket does when its listener reports INCOMING.
 */
enum IncomingAction {
    INCOMING_LEAVE = 0,
    // Take the connection with NetTcpIncomingNext from inside the event.
    INCOMING_TAKE,
    // Take it and refuse it from inside the event.
    INCOMING_REFUSE
};

struct TestSocket {
    Fixture_t*          Fixture;
    NetTcpSocketRef_t   Ref;
    // The size of the receive buffer. A test that sends text keeps it at
    // most RING_SIZE.
    uint32_t            Space;
    oserr_t             SpaceStatus;
    uint32_t            SpaceCalls;
    // Calls of the four functions that move bytes: SendSpans, SendConsume,
    // ReceiveSpans and ReceiveCommit.
    uint32_t            DataCalls;
    // The send buffer: SendHeld bytes from SendHead on in a ring of
    // SEND_RING_SIZE bytes. The first of them is the byte of the stream at
    // SendAcked, which the peer has not acknowledged yet. SendReported is the
    // last answer of SendLength, and SendLengthLie is taken off it.
    uint8_t             SendRing[SEND_RING_SIZE];
    uint32_t            SendHead;
    uint32_t            SendHeld;
    uint32_t            SendAcked;
    uint32_t            SendReported;
    uint32_t            SendLengthLie;
    // The calls of the send functions, the bytes SendSpans handed out, and
    // the errors the three return.
    uint32_t            SendLengthCalls;
    uint32_t            SendSpansCalls;
    uint32_t            SendSpansBytes;
    uint32_t            ConsumeCalls;
    oserr_t             SendLengthStatus;
    oserr_t             SendSpansStatus;
    oserr_t             ConsumeStatus;
    // When nonzero, SendSpans claims this many spans and hands out none, and
    // SendSpanShort makes the first span shorter, like a broken buffer.
    uint32_t            SendSpanCountLie;
    uint32_t            SendSpanShort;
    // While set, SendSpans and ReceiveSpans hand out an empty span first.
    bool                EmptySpans;
    // The receive buffer: Readable bytes from Head on, then free room. Writes
    // counts the writes of each place since it was last read, and Rewrites
    // the writes into a place that held a written byte already.
    uint8_t             Ring[RING_SIZE];
    uint8_t             Writes[RING_SIZE];
    uint32_t            Head;
    uint32_t            Readable;
    uint32_t            Rewrites;
    // The sequence number of the first byte of the stream of the peer, and
    // the bytes the client read.
    uint32_t            ReceiveBase;
    uint32_t            ReadTotal;
    // The calls of ReceiveSpans and ReceiveCommit, the bytes committed, and
    // the errors the two return.
    uint32_t            SpansCalls;
    uint32_t            CommitCalls;
    uint32_t            Committed;
    oserr_t             SpansStatus;
    oserr_t             CommitStatus;
    // When nonzero, ReceiveSpans claims this many spans and hands out none,
    // like a broken buffer would. SpanLengthLie makes the first span this
    // much shorter than the block behind it.
    uint32_t            SpanCountLie;
    uint32_t            SpanLengthLie;
    NetTcpEvent_t       Events[MAX_EVENTS];
    uint64_t            EventTimes[MAX_EVENTS];
    // The bytes committed when each event came.
    uint32_t            EventCommitted[MAX_EVENTS];
    uint32_t            EventCount;
    enum IncomingAction OnIncoming;
    NetTcpIncoming_t    Incoming[MAX_EVENTS];
    uint32_t            IncomingCount;
};

/**
 * One connection as the peer sees it.
 */
typedef struct Connection {
    uint16_t LocalPort;
    uint16_t RemotePort;
    // The first sequence number of this host, and the next one of each side.
    uint32_t Iss;
    uint32_t OurNext;
    uint32_t PeerNext;
} Connection_t;

/**
 * A segment from the peer. Mss 0 sends no option. Options, when set, replace
 * the options.
 */
typedef struct PeerSegment {
    const uint8_t* Source;
    const uint8_t* Destination;
    uint16_t       SourcePort;
    uint16_t       DestinationPort;
    uint32_t       Sequence;
    uint32_t       Acknowledgment;
    uint8_t        Flags;
    uint16_t       Window;
    uint16_t       Mss;
    uint32_t       TextLength;
    const uint8_t* Options;
    uint32_t       OptionLength;
} PeerSegment_t;

/**
 * A segment that the stack is expected to send to the peer.
 */
typedef struct Expected {
    uint16_t SourcePort;
    uint16_t DestinationPort;
    uint32_t Sequence;
    uint32_t Acknowledgment;
    uint8_t  Flags;
    uint16_t Window;
    uint16_t Mss;
} Expected_t;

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

    CHECK(id < RX_BUFFERS && fixture->InFlight[id]);
    fixture->InFlight[id] = false;
    return OS_EOK;
}

static oserr_t
TxAcquire(void* context, uuid_t device, uint32_t port, uint64_t instance, NetAdapterTxPacket_t* packet)
{
    Fixture_t* fixture = context;

    if (fixture->TxBusy) {
        return OS_EBUSY;
    }
    // An adapter slot is not cleared between uses.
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
}

static void
Drain(Fixture_t* fixture)
{
    uint32_t passes = 0;

    while (NetCoreRunPass(fixture->Core)) {
        CHECK(++passes < 200);
    }
}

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

static void
ClearSent(Fixture_t* fixture)
{
    FinishTransmits(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;
}

// Copies a frame into a free receive buffer and hands it to the bridge,
// without running the stack.
static void
Queue(Fixture_t* fixture, const uint8_t* frame, uint32_t length, uint32_t flags, uint16_t sum)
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
}

static void
Offer(Fixture_t* fixture, const uint8_t* frame, uint32_t length)
{
    Queue(fixture, frame, length, 0, 0);
    Drain(fixture);
}

// Moves the clock and runs what came due.
static void
Advance(Fixture_t* fixture, uint64_t nanoseconds)
{
    fixture->Now += nanoseconds;
    Drain(fixture);
}

// Moves the clock in steps of 100 ms and reports every transmit at once.
static void
RunFor(Fixture_t* fixture, uint64_t nanoseconds)
{
    uint64_t end = fixture->Now + nanoseconds;

    while (fixture->Now < end) {
        Advance(fixture, end - fixture->Now < 100 * MILLISECOND ? end - fixture->Now : 100 * MILLISECOND);
        FinishTransmits(fixture);
    }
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

static uint32_t
FixedRandom(void* context)
{
    return ((Fixture_t*)context)->Random;
}

static NetTcpConfig_t
TestConfig(void)
{
    NetTcpConfig_t config = {
        .MaxSockets = TEST_SOCKETS,
        .MaxSegmentsPerConnection = TEST_SEGMENTS,
        .EphemeralFirst = EPHEMERAL_FIRST,
        .EphemeralLast = EPHEMERAL_LAST,
        .HopLimit = TEST_HOP_LIMIT,
        .MaxBacklog = TEST_BACKLOG,
        .RetransmitFirstNanoseconds = SECOND,
        .RetransmitMinNanoseconds = 200 * MILLISECOND,
        .RetransmitMaxNanoseconds = 120 * SECOND,
        .RetransmitFallbackNanoseconds = 3 * SECOND,
        .DelayedAckNanoseconds = 40 * MILLISECOND,
        .SynRetries = 6,
        .SynAckRetries = 5,
        .DataRetries = TEST_DATA_RETRIES,
        .TimeWaitNanoseconds = TEST_TIME_WAIT,
        .FinWait2Nanoseconds = TEST_FIN_WAIT_2,
        .IncomingNanoseconds = TEST_INCOMING,
        .InitialWindowSegments = 10,
        .MinSendMss = 48,
        .RepliesPerSecond = TEST_REPLY_RATE,
        .ReplyBurst = TEST_REPLY_BURST
    };
    return config;
}

// The data places of the interface in the bridge, and the MTU of the adapter. A
// test that changes them sets them back with ResetStackSettings. The bridge
// keeps one place for each of the two other senders (ICMP and UDP), so TCP gets
// two less than g_dataPlaces.
static uint32_t g_dataPlaces = 16;
static uint32_t g_adapterMtu = 1500;

static void
ResetStackSettings(void)
{
    g_dataPlaces = 16;
    g_adapterMtu = 1500;
}

static void
CreateStack(Fixture_t* fixture)
{
    NetCoreConfig_t config = {
        .Bridge = {
            .RxRecords = RX_BUFFERS, .TxRecords = 32, .TxPerInterface = g_dataPlaces, .TxControlReserve = 4,
            .MaxPorts = 1, .RetryNanoseconds = 1000,
            .Backend = { .Context = fixture, .RxRelease = RxRelease, .TxAcquire = TxAcquire,
                         .TxSubmit = TxSubmit, .TxCancel = UnexpectedCancel }
        },
        .MaxInterfaces = 1, .MaxRoutes = 4, .MaxAddresses = 4, .MaxTimers = 32, .MaxCommands = 2,
        .SourceQuota = 16, .MaxItemsPerPass = 64, .MaxPassNanoseconds = SECOND,
        .Now = Clock, .ClockContext = fixture,
        .Random = FixedRandom, .RandomContext = fixture,
        .LinkFrameResult = LinkFrameCompleted, .LinkFrameResultContext = fixture
    };

    memset(fixture, 0, sizeof(*fixture));
    fixture->Now = 1000 * SECOND;
    fixture->Random = KEY_RANDOM;
    NetPacketConfigDefault(&config.Packets);
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
}

// Gives the stack one running adapter with the address 10.0.0.1/24 and a
// route to its network.
static void
AttachAdapter(Fixture_t* fixture)
{
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = g_adapterMtu, .Mac = { 2, 0, 0, 0, 0, 1 } };
    struct ctt_netadapter_link link = { .status = CTT_NETADAPTER_LINK_STATUS_UP };
    NetRoute_t route = {
        .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 0 } }, .PrefixLength = 24
    };
    NetInterfaceAddress_t address = {
        .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 1 } }, .PrefixLength = 24,
        .State = NET_ADDRESS_PREFERRED, .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    NetAddressRef_t addressRef;

    NetTestOnState(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &status);
    NetTestOnLink(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &link);
    Drain(fixture);
    CHECK_OK(NetCoreSetAdminState(fixture->Core, DEVICE, PORT, INSTANCE, true));
    CHECK_OK(NetInterfaceTableFind(NetCoreGetInterfaces(fixture->Core), DEVICE, PORT, &fixture->Interface));
    route.Interface = fixture->Interface;
    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(fixture->Core), &route));
    address.Interface = fixture->Interface;
    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(fixture->Core), &address, &addressRef));
}

/**
 * Frames. The tests build and check them with code of their own.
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
Checksum(const uint8_t* bytes, uint32_t length)
{
    return (uint16_t)~AddWords(0, bytes, length);
}

static uint32_t
PseudoSum(const uint8_t* source, const uint8_t* destination, uint32_t length)
{
    uint8_t pseudo[12] = { 0 };

    memcpy(&pseudo[0], source, 4);
    memcpy(&pseudo[4], destination, 4);
    pseudo[9] = 6;
    pseudo[10] = (uint8_t)(length >> 8);
    pseudo[11] = (uint8_t)(length & 0xFF);
    return AddWords(0, pseudo, sizeof(pseudo));
}

// The TCP checksum of a segment, with its checksum field taken as zero.
static uint16_t
TcpChecksum(const uint8_t* source, const uint8_t* destination, const uint8_t* segment, uint32_t length)
{
    uint8_t copy[MAX_FRAME];

    memcpy(copy, segment, length);
    copy[16] = copy[17] = 0;
    return (uint16_t)~AddWords(PseudoSum(source, destination, length), copy, length);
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
    bytes[1] = (uint8_t)(value & 0xFF);
}

static void
WriteBe32(uint8_t* bytes, uint32_t value)
{
    WriteBe16(&bytes[0], (uint16_t)(value >> 16));
    WriteBe16(&bytes[2], (uint16_t)(value & 0xFFFF));
}

// The byte the peer sends at a sequence number.
static uint8_t
PeerByte(uint32_t sequence)
{
    return (uint8_t)((sequence * 7) ^ (sequence >> 8) ^ (sequence >> 16) ^ 0x5A);
}

// Builds the frame of a segment from the peer and returns its length. Short
// frames are filled up to 60 bytes, as on Ethernet.
static uint32_t
MakeFrame(uint8_t* frame, const PeerSegment_t* segment)
{
    const uint8_t* source = segment->Source != NULL ? segment->Source : g_peerAddress;
    const uint8_t* destination = segment->Destination != NULL ? segment->Destination : g_ourAddress;
    uint8_t*       ip = &frame[ETHERNET_SIZE];
    uint8_t*       tcp = &frame[TCP_START];
    uint32_t       optionLength = segment->Options != NULL ? segment->OptionLength : (segment->Mss != 0 ? 4 : 0);
    uint32_t       headerLength = TCP_SIZE + ((optionLength + 3) & ~3U);
    uint32_t       tcpLength = headerLength + segment->TextLength;
    uint32_t       total = IPV4_SIZE + tcpLength;
    uint32_t       i;

    memset(frame, 0, MAX_FRAME);
    memcpy(&frame[0], g_ourLink, NET_MAC_SIZE);
    memcpy(&frame[6], g_peerLink, NET_MAC_SIZE);
    WriteBe16(&frame[12], 0x0800);
    ip[0] = 0x45;
    WriteBe16(&ip[2], (uint16_t)total);
    ip[8] = 50;
    ip[9] = 6;
    memcpy(&ip[12], source, 4);
    memcpy(&ip[16], destination, 4);
    WriteBe16(&ip[10], Checksum(ip, IPV4_SIZE));

    WriteBe16(&tcp[0], segment->SourcePort);
    WriteBe16(&tcp[2], segment->DestinationPort);
    WriteBe32(&tcp[4], segment->Sequence);
    WriteBe32(&tcp[8], segment->Acknowledgment);
    tcp[12] = (uint8_t)((headerLength / 4) << 4);
    tcp[13] = segment->Flags;
    WriteBe16(&tcp[14], segment->Window);
    if (segment->Options != NULL) {
        memcpy(&tcp[TCP_SIZE], segment->Options, segment->OptionLength);
    } else if (segment->Mss != 0) {
        tcp[20] = 2;
        tcp[21] = 4;
        WriteBe16(&tcp[22], segment->Mss);
    }
    // The text starts after the SYN, which takes one sequence number.
    for (i = 0; i < segment->TextLength; i++) {
        tcp[headerLength + i] = PeerByte(segment->Sequence + ((segment->Flags & SYN) != 0 ? 1 : 0) + i);
    }
    WriteBe16(&tcp[16], TcpChecksum(source, destination, tcp, tcpLength));
    return ETHERNET_SIZE + total < 60 ? 60 : ETHERNET_SIZE + total;
}

static void
Send(Fixture_t* fixture, const PeerSegment_t* segment)
{
    uint8_t  frame[MAX_FRAME];
    uint32_t length = MakeFrame(frame, segment);

    Offer(fixture, frame, length);
}

// A segment of the peer on a connection.
static PeerSegment_t
On(const Connection_t* connection, uint32_t sequence, uint32_t acknowledgment, uint8_t flags)
{
    PeerSegment_t segment = {
        .SourcePort = connection->RemotePort, .DestinationPort = connection->LocalPort,
        .Sequence = sequence, .Acknowledgment = acknowledgment, .Flags = flags, .Window = PEER_WINDOW
    };
    return segment;
}

static void
SendOn(Fixture_t* fixture, const Connection_t* connection, uint32_t sequence, uint32_t acknowledgment,
       uint8_t flags)
{
    PeerSegment_t segment = On(connection, sequence, acknowledgment, flags);

    Send(fixture, &segment);
}

// Fills in the checksum that a sent frame asks for, the way an adapter does.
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

// Checks every byte of a sent segment: Ethernet to the peer, IPv4 from
// source to destination with the hop limit of the module, and the TCP header
// with its option and checksum request.
static void
CheckSentFrom(Fixture_t* fixture, uint32_t index, const uint8_t* source, const uint8_t* destination,
              const Expected_t* expected)
{
    SentFrame_t*   sent = &fixture->Sent[index];
    const uint8_t* ip = &sent->Bytes[ETHERNET_SIZE];
    const uint8_t* tcp = &sent->Bytes[TCP_START];
    uint32_t       headerLength = expected->Mss != 0 ? 24 : 20;

    CHECK(index < fixture->SentCount);
    CHECK(sent->Length == TCP_START + headerLength);
    CHECK(memcmp(&sent->Bytes[0], g_peerLink, 6) == 0 && memcmp(&sent->Bytes[6], g_ourLink, 6) == 0);
    CHECK(ReadBe16(&sent->Bytes[12]) == 0x0800);
    CHECK(ip[0] == 0x45 && ip[1] == 0 && ReadBe16(&ip[2]) == IPV4_SIZE + headerLength);
    CHECK(ip[8] == TEST_HOP_LIMIT && ip[9] == 6 && Checksum(ip, IPV4_SIZE) == 0);
    CHECK(memcmp(&ip[12], source, 4) == 0 && memcmp(&ip[16], destination, 4) == 0);

    CHECK(ReadBe16(&tcp[0]) == expected->SourcePort);
    CHECK(ReadBe16(&tcp[2]) == expected->DestinationPort);
    CHECK(ReadBe32(&tcp[4]) == expected->Sequence);
    CHECK(ReadBe32(&tcp[8]) == expected->Acknowledgment);
    CHECK(tcp[12] == (uint8_t)((headerLength / 4) << 4));
    CHECK(tcp[13] == expected->Flags);
    CHECK(ReadBe16(&tcp[14]) == expected->Window);
    CHECK(ReadBe16(&tcp[18]) == 0);
    if (expected->Mss != 0) {
        CHECK(tcp[20] == 2 && tcp[21] == 4 && ReadBe16(&tcp[22]) == expected->Mss);
    }

    // The field holds the pseudo-header sum and the adapter finishes it.
    CHECK(ReadBe16(&tcp[16]) == PseudoSum(source, destination, headerLength));
    CHECK(sent->Checksum.Start == TCP_START && sent->Checksum.Offset == 16 && !sent->Checksum.Udp);
    CHECK(FillChecksum(sent) == TcpChecksum(source, destination, tcp, headerLength));
}

static void
CheckSent(Fixture_t* fixture, uint32_t index, const Expected_t* expected)
{
    CheckSentFrom(fixture, index, g_ourAddress, g_peerAddress, expected);
}

// Checks that the only new frame is a plain acknowledgment on a connection.
static void
CheckAck(Fixture_t* fixture, const Connection_t* connection, uint16_t window)
{
    Expected_t expected = {
        .SourcePort = connection->LocalPort, .DestinationPort = connection->RemotePort,
        .Sequence = connection->OurNext, .Acknowledgment = connection->PeerNext, .Flags = ACK, .Window = window
    };

    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
}

static uint32_t
MakeArp(uint8_t* frame, const uint8_t* frameDestination, uint16_t operation, const uint8_t* senderLink,
        const uint8_t* senderAddress, const uint8_t* targetLink, const uint8_t* targetAddress)
{
    uint8_t* arp = &frame[ETHERNET_SIZE];

    memset(frame, 0, 60);
    memcpy(&frame[0], frameDestination, 6);
    memcpy(&frame[6], senderLink, 6);
    WriteBe16(&frame[12], 0x0806);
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

// Makes the stack learn the link address of the peer. Its ARP reply is
// taken out of the record.
static void
LearnPeer(Fixture_t* fixture)
{
    uint8_t frame[MAX_FRAME];

    Offer(fixture, frame, MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 },
                                  g_ourAddress));
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
}

static void
AnswerArp(Fixture_t* fixture)
{
    uint8_t frame[MAX_FRAME];

    Offer(fixture, frame, MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress));
}

static bool
IsArpRequest(const SentFrame_t* sent)
{
    return ReadBe16(&sent->Bytes[12]) == 0x0806;
}

// Makes the peer reachable only through a gateway whose link address is not
// known. The next segment to the peer waits for that address.
static void
UseUnknownGateway(Fixture_t* fixture)
{
    NetRoute_t route = {
        .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 2 } }, .PrefixLength = 32,
        .Interface = fixture->Interface, .HasNextHop = true,
        .NextHop = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 9 } }
    };

    CHECK_OK(NetRouteTableAdd(NetCoreGetRoutes(fixture->Core), &route));
}

// Checks that the only new frame asks for the gateway, and reports it as sent.
static void
TakeGatewayRequest(Fixture_t* fixture)
{
    CHECK(fixture->SentCount == 1 && IsArpRequest(&fixture->Sent[0]));
    ClearSent(fixture);
}

// The gateway answers with the link address of the peer, which the checks of
// sent segments expect.
static void
AnswerGateway(Fixture_t* fixture)
{
    uint8_t frame[MAX_FRAME];

    Offer(fixture, frame, MakeArp(frame, g_ourLink, 2, g_peerLink, g_silentAddress, g_ourLink, g_ourAddress));
}

/**
 * The stack.
 */

static void
StartWithConfig(Fixture_t* fixture, const NetTcpConfig_t* config, bool learnPeer)
{
    static const NetArpConfig_t arpConfig = {
        .MaxNeighbors = 4, .MaxRequests = 2, .RetryNanoseconds = SECOND,
        .ReachableNanoseconds = 600 * SECOND, .UnreachableNanoseconds = 3 * SECOND
    };
    NetModuleServices_t services;

    CreateStack(fixture);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetArpAdd(&services, &arpConfig, &fixture->Arp));
    CHECK_OK(NetIpv4Add(&services, &fixture->Ipv4));
    CHECK_OK(NetTcpAdd(&services, fixture->Ipv4, config, &fixture->Tcp));
    AttachAdapter(fixture);
    if (learnPeer) {
        LearnPeer(fixture);
    }
}

static Fixture_t*
Start(void)
{
    Fixture_t*     fixture = calloc(1, sizeof(Fixture_t));
    NetTcpConfig_t config = TestConfig();

    CHECK(fixture != NULL);
    StartWithConfig(fixture, &config, true);
    return fixture;
}

static Fixture_t*
StartWith(const NetTcpConfig_t* config, bool learnPeer)
{
    Fixture_t* fixture = calloc(1, sizeof(Fixture_t));

    CHECK(fixture != NULL);
    StartWithConfig(fixture, config, learnPeer);
    return fixture;
}

static NetTcpStats_t
Stats(Fixture_t* fixture)
{
    NetTcpStats_t stats;

    NetTcpGetStats(fixture->Tcp, &stats);
    return stats;
}

static uint64_t
DroppedTotal(const NetTcpStats_t* stats)
{
    uint64_t total = 0;
    uint32_t i;

    for (i = 0; i < NET_TCP_DROP_COUNT; i++) {
        total += stats->Dropped[i];
    }
    return total;
}

static uint32_t
TimerCount(Fixture_t* fixture)
{
    NetModuleServices_t services;

    NetCoreGetServices(fixture->Core, &services);
    return NetTimerGetCount(services.Timers);
}

// Shuts the stack down and checks that nothing is left behind, and that every
// received segment was counted once.
static void
Stop(Fixture_t* fixture)
{
    NetTcpStats_t stats;

    // A report can lead to more frames, for example a data segment that
    // follows the end of an earlier one.
    FinishTransmits(fixture);
    while (fixture->Finished < fixture->SentCount) {
        FinishTransmits(fixture);
    }
    // Blocks of ReceiveSpans that no later call copied. Their sockets may be
    // gone, so they are only freed.
    while (fixture->PendingCount > 0) {
        free(fixture->Pending[--fixture->PendingCount].Data);
    }
    stats = Stats(fixture);
    CHECK(stats.Received == stats.Accepted + DroppedTotal(&stats));
    CHECK(stats.SegmentsAccepted == stats.SegmentsCompleted + stats.SegmentsFailed + stats.SegmentsInFlight);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(Stats(fixture).SegmentsInFlight == 0);
    CHECK(BuffersInFlight(fixture) == 0);
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

/**
 * Test sockets.
 */

// Copies the blocks of ReceiveSpans of a socket into its ring and frees them.
// Runs at the start of every function of the socket, since the spans are only
// valid until then.
static void
FlushSpans(TestSocket_t* socket)
{
    Fixture_t* fixture = socket->Fixture;
    uint32_t   index = 0;
    uint32_t   i;

    while (index < fixture->PendingCount) {
        PendingSpan_t* pending = &fixture->Pending[index];
        if (pending->Socket != socket) {
            index++;
            continue;
        }
        for (i = 0; i < pending->Length && pending->Kind == PENDING_RECEIVE; i++) {
            uint32_t place = pending->Place + i;
            if (socket->Writes[place] != 0) {
                socket->Rewrites++;
            }
            socket->Writes[place]++;
            socket->Ring[place] = pending->Data[i];
        }
        free(pending->Data);
        *pending = fixture->Pending[--fixture->PendingCount];
    }
}

// The byte the client writes at a place of its stream.
static uint8_t
OurByte(uint32_t position)
{
    return (uint8_t)((position * 11) ^ (position >> 8) ^ 0x33);
}

// The client writes count bytes into the send buffer.
static void
WriteBytes(TestSocket_t* socket, uint32_t count)
{
    uint32_t i;

    CHECK(socket->SendHeld + count <= SEND_RING_SIZE);
    for (i = 0; i < count; i++) {
        uint32_t position = socket->SendAcked + socket->SendHeld + i;
        socket->SendRing[(socket->SendHead + socket->SendHeld + i) % SEND_RING_SIZE] = OurByte(position);
    }
    socket->SendHeld += count;
}

static oserr_t
SocketSendLength(void* context, uint32_t* lengthOut)
{
    TestSocket_t* socket = context;

    FlushSpans(socket);
    socket->SendLengthCalls++;
    if (socket->SendLengthStatus != OS_EOK) {
        return socket->SendLengthStatus;
    }
    CHECK(socket->SendLengthLie <= socket->SendHeld);
    socket->SendReported = socket->SendHeld - socket->SendLengthLie;
    *lengthOut = socket->SendReported;
    return OS_EOK;
}

// Hands out bytes of the send buffer as one or two new blocks, split where
// the ring wraps. The module may only ask for bytes that SendLength
// reported.
static oserr_t
SocketSendSpans(void* context, uint32_t offset, uint32_t length, NetTcpSpan_t* spansOut, uint32_t* spanCountOut)
{
    TestSocket_t* socket = context;
    Fixture_t*    fixture = socket->Fixture;
    uint32_t      place;
    uint32_t      part;
    uint32_t      count = 0;

    FlushSpans(socket);
    socket->DataCalls++;
    socket->SendSpansCalls++;
    if (socket->SendSpansStatus != OS_EOK) {
        return socket->SendSpansStatus;
    }
    if (socket->SendSpanCountLie != 0) {
        *spanCountOut = socket->SendSpanCountLie;
        return OS_EOK;
    }
    CHECK(length > 0 && socket->SendLengthCalls > 0);
    CHECK((uint64_t)offset + length <= socket->SendReported && socket->SendReported <= socket->SendHeld);
    socket->SendSpansBytes += length;
    if (socket->EmptySpans) {
        spansOut[count++] = (NetTcpSpan_t) { 0 };
    }
    place = (socket->SendHead + offset) % SEND_RING_SIZE;
    while (length > 0) {
        PendingSpan_t* pending;

        part = SEND_RING_SIZE - place < length ? SEND_RING_SIZE - place : length;
        CHECK(count < NET_TCP_MAX_SPANS && fixture->PendingCount < MAX_PENDING);
        pending = &fixture->Pending[fixture->PendingCount++];
        pending->Socket = socket;
        pending->Kind = PENDING_SEND;
        pending->Place = place;
        pending->Length = part;
        pending->Data = malloc(part);
        CHECK(pending->Data != NULL);
        memcpy(pending->Data, &socket->SendRing[place], part);
        spansOut[count].Data = pending->Data;
        spansOut[count].Length = part;
        count++;
        length -= part;
        place = 0;
    }
    spansOut[0].Length -= socket->SendSpanShort;
    *spanCountOut = count;
    return OS_EOK;
}

// The peer acknowledged the oldest bytes, which leave the send buffer.
static oserr_t
SocketSendConsume(void* context, uint32_t length)
{
    TestSocket_t* socket = context;

    FlushSpans(socket);
    socket->DataCalls++;
    socket->ConsumeCalls++;
    if (socket->ConsumeStatus != OS_EOK) {
        return socket->ConsumeStatus;
    }
    CHECK(length > 0 && length <= socket->SendHeld);
    socket->SendHead = (socket->SendHead + length) % SEND_RING_SIZE;
    socket->SendHeld -= length;
    socket->SendAcked += length;
    return OS_EOK;
}

static oserr_t
SocketReceiveSpace(void* context, uint32_t* spaceOut)
{
    TestSocket_t* socket = context;

    FlushSpans(socket);
    socket->SpaceCalls++;
    *spaceOut = socket->Space > socket->Readable ? socket->Space - socket->Readable : 0;
    return socket->SpaceStatus;
}

// Hands out the free room from offset on as one or two new blocks, split
// where the ring wraps. The module may only ask inside the free room, and
// only after it read the free room once.
static oserr_t
SocketReceiveSpans(void* context, uint32_t offset, uint32_t length, NetTcpSpan_t* spansOut, uint32_t* spanCountOut)
{
    TestSocket_t* socket = context;
    Fixture_t*    fixture = socket->Fixture;
    uint32_t      place;
    uint32_t      part;
    uint32_t      count = 0;

    FlushSpans(socket);
    socket->DataCalls++;
    socket->SpansCalls++;
    if (socket->SpansStatus != OS_EOK) {
        return socket->SpansStatus;
    }
    if (socket->SpanCountLie != 0) {
        *spanCountOut = socket->SpanCountLie;
        return OS_EOK;
    }
    CHECK(length > 0 && socket->SpaceCalls > 0 && socket->Space <= RING_SIZE);
    CHECK((uint64_t)offset + length <= socket->Space - socket->Readable);
    if (socket->EmptySpans) {
        spansOut[count++] = (NetTcpSpan_t) { 0 };
    }
    place = (socket->Head + socket->Readable + offset) % socket->Space;
    while (length > 0) {
        PendingSpan_t* pending;

        part = socket->Space - place < length ? socket->Space - place : length;
        CHECK(count < NET_TCP_MAX_SPANS && fixture->PendingCount < MAX_PENDING);
        pending = &fixture->Pending[fixture->PendingCount++];
        pending->Socket = socket;
        pending->Kind = PENDING_RECEIVE;
        pending->Place = place;
        pending->Length = part;
        pending->Data = malloc(part);
        CHECK(pending->Data != NULL);
        memset(pending->Data, 0xEE, part);
        spansOut[count].Data = pending->Data;
        spansOut[count].Length = part;
        count++;
        length -= part;
        place = 0;
    }
    spansOut[0].Length -= socket->SpanLengthLie;
    *spanCountOut = count;
    return OS_EOK;
}

// Makes bytes readable. Each of them must have been written.
static oserr_t
SocketReceiveCommit(void* context, uint32_t length)
{
    TestSocket_t* socket = context;
    uint32_t      i;

    FlushSpans(socket);
    socket->DataCalls++;
    socket->CommitCalls++;
    if (socket->CommitStatus != OS_EOK) {
        return socket->CommitStatus;
    }
    CHECK(length > 0 && length <= socket->Space - socket->Readable);
    for (i = 0; i < length; i++) {
        CHECK(socket->Writes[(socket->Head + socket->Readable + i) % socket->Space] != 0);
    }
    socket->Readable += length;
    socket->Committed += length;
    return OS_EOK;
}

// The client reads count bytes: each must be the byte of the peer at its
// place in the stream. Their places become free room.
static void
ReadBytes(TestSocket_t* socket, uint32_t count)
{
    uint32_t i;

    FlushSpans(socket);
    CHECK(count <= socket->Readable);
    for (i = 0; i < count; i++) {
        uint32_t place = (socket->Head + i) % socket->Space;
        CHECK(socket->Ring[place] == PeerByte(socket->ReceiveBase + socket->ReadTotal + i));
        socket->Writes[place] = 0;
    }
    socket->Head = (socket->Head + count) % socket->Space;
    socket->Readable -= count;
    socket->ReadTotal += count;
}

static void
SocketEvent(void* context, uint64_t now, const NetTcpEvent_t* event)
{
    TestSocket_t* socket = context;
    NetTcp_t*     tcp = socket->Fixture->Tcp;

    CHECK(socket->EventCount < MAX_EVENTS);
    CHECK(now == socket->Fixture->Now);
    socket->Events[socket->EventCount] = *event;
    socket->EventTimes[socket->EventCount] = now;
    socket->EventCommitted[socket->EventCount] = socket->Committed;
    socket->EventCount++;
    if (event->Kind != NET_TCP_EVENT_INCOMING || socket->OnIncoming == INCOMING_LEAVE) {
        return;
    }

    // An event may take the waiting connection and refuse it (NetTcpOnEvent_t).
    CHECK(socket->IncomingCount < MAX_EVENTS);
    CHECK_OK(NetTcpIncomingNext(tcp, &socket->Ref, &socket->Incoming[socket->IncomingCount]));
    if (socket->OnIncoming == INCOMING_REFUSE) {
        CHECK_OK(NetTcpIncomingRefuse(tcp, &socket->Incoming[socket->IncomingCount].Ref));
    }
    socket->IncomingCount++;
}

static NetTcpHandlers_t
Handlers(TestSocket_t* socket)
{
    NetTcpHandlers_t handlers = {
        .Context = socket,
        .SendLength = SocketSendLength,
        .SendSpans = SocketSendSpans,
        .SendConsume = SocketSendConsume,
        .ReceiveSpace = SocketReceiveSpace,
        .ReceiveSpans = SocketReceiveSpans,
        .ReceiveCommit = SocketReceiveCommit,
        .Event = SocketEvent
    };
    return handlers;
}

static void
InitSocket(Fixture_t* fixture, TestSocket_t* socket)
{
    memset(socket, 0, sizeof(*socket));
    socket->Fixture = fixture;
    socket->Space = SOCKET_SPACE;
}

static void
OpenSocket(Fixture_t* fixture, TestSocket_t* socket)
{
    NetTcpHandlers_t handlers;

    InitSocket(fixture, socket);
    handlers = Handlers(socket);
    CHECK_OK(NetTcpSocketOpen(fixture->Tcp, &handlers, &socket->Ref));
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

static enum NetTcpState
State(Fixture_t* fixture, const TestSocket_t* socket)
{
    enum NetTcpState state;
    oserr_t          error;

    CHECK_OK(NetTcpSocketGetStatus(fixture->Tcp, &socket->Ref, &state, &error));
    return state;
}

static oserr_t
LastError(Fixture_t* fixture, const TestSocket_t* socket)
{
    enum NetTcpState state;
    oserr_t          error;

    CHECK_OK(NetTcpSocketGetStatus(fixture->Tcp, &socket->Ref, &state, &error));
    return error;
}

static void
CheckEvent(const TestSocket_t* socket, uint32_t index, enum NetTcpEventKind kind, oserr_t status)
{
    CHECK(index < socket->EventCount);
    CHECK(socket->Events[index].Kind == kind && socket->Events[index].Status == status);
}

static NetTcpRecord_t*
Record(Fixture_t* fixture, const NetTcpSocketRef_t* ref)
{
    return &fixture->Tcp->Records[ref->Slot];
}

// The first sequence number of RFC 6528, computed here from the key the
// random source of the fixture gave.
static uint32_t
ExpectedIss(Fixture_t* fixture, uint32_t random, uint16_t localPort, const uint8_t* remote, uint16_t remotePort,
            uint64_t now)
{
    uint8_t  key[16];
    uint8_t  data[12];
    uint32_t i;

    for (i = 0; i < 16; i += 4) {
        memcpy(&key[i], &random, 4);
    }
    memcpy(&data[0], g_ourAddress, 4);
    memcpy(&data[4], remote, 4);
    WriteBe16(&data[8], localPort);
    WriteBe16(&data[10], remotePort);
    return (uint32_t)(now / 4000) + (uint32_t)siphash_64(data, sizeof(data), key);
}

// Connects a socket to the peer and checks the SYN.
static void
ActiveOpen(Fixture_t* fixture, TestSocket_t* socket, Connection_t* connection)
{
    NetAddress_t peer = V4(g_peerAddress);
    NetPortTuple_t tuple;
    Expected_t   expected;

    OpenSocket(fixture, socket);
    ClearSent(fixture);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket->Ref, &peer, PEER_PORT, fixture->Now));
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket->Ref, &tuple));
    memset(connection, 0, sizeof(*connection));
    connection->LocalPort = tuple.LocalPort;
    connection->RemotePort = PEER_PORT;
    connection->Iss = ExpectedIss(fixture, KEY_RANDOM, tuple.LocalPort, g_peerAddress, PEER_PORT, fixture->Now);
    connection->OurNext = connection->Iss + 1;
    connection->PeerNext = PEER_ISN + 1;

    expected = (Expected_t) {
        .SourcePort = connection->LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection->Iss,
        .Acknowledgment = 0, .Flags = SYN, .Window = SOCKET_SPACE, .Mss = OUR_MSS
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CHECK(State(fixture, socket) == NET_TCP_STATE_SYN_SENT);
    ClearSent(fixture);
}

// Answers the SYN of an active open and checks the acknowledgment.
static void
CompleteActive(Fixture_t* fixture, TestSocket_t* socket, Connection_t* connection)
{
    PeerSegment_t segment = On(connection, PEER_ISN, connection->Iss + 1, SYN | ACK);

    segment.Mss = PEER_MSS;
    Send(fixture, &segment);
    CheckAck(fixture, connection, SOCKET_SPACE);
    CHECK(State(fixture, socket) == NET_TCP_STATE_ESTABLISHED);
    CheckEvent(socket, socket->EventCount - 1, NET_TCP_EVENT_CONNECTED, OS_EOK);
    socket->ReceiveBase = connection->PeerNext;
    ClearSent(fixture);
}

static void
Established(Fixture_t* fixture, TestSocket_t* socket, Connection_t* connection)
{
    ActiveOpen(fixture, socket, connection);
    CompleteActive(fixture, socket, connection);
}

static void
Listen(Fixture_t* fixture, TestSocket_t* listener, uint32_t backlog)
{
    NetAddress_t any = Any4();

    OpenSocket(fixture, listener);
    CHECK_OK(NetTcpSocketBind(fixture->Tcp, &listener->Ref, &any, LISTEN_PORT));
    CHECK_OK(NetTcpSocketListen(fixture->Tcp, &listener->Ref, backlog));
}

// A SYN of the peer to the listener, from a port of its own.
static void
SendSyn(Fixture_t* fixture, uint16_t peerPort, uint32_t sequence)
{
    PeerSegment_t segment = {
        .SourcePort = peerPort, .DestinationPort = LISTEN_PORT, .Sequence = sequence, .Flags = SYN,
        .Window = PEER_WINDOW, .Mss = PEER_MSS
    };

    Send(fixture, &segment);
}

// Takes the waiting connection of a listener, opens it and checks the SYN-ACK.
static void
OpenIncoming(Fixture_t* fixture, TestSocket_t* listener, TestSocket_t* child, uint16_t peerPort,
             uint32_t peerIsn, Connection_t* connection)
{
    NetTcpIncoming_t incoming;
    NetTcpHandlers_t handlers;
    Expected_t       expected;

    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener->Ref, &incoming));
    CHECK(incoming.Tuple.LocalPort == LISTEN_PORT && incoming.Tuple.RemotePort == peerPort);
    CHECK(memcmp(incoming.Tuple.LocalAddress.Bytes, g_ourAddress, 4) == 0);
    CHECK(memcmp(incoming.Tuple.RemoteAddress.Bytes, g_peerAddress, 4) == 0);

    InitSocket(fixture, child);
    child->Ref = incoming.Ref;
    handlers = Handlers(child);
    ClearSent(fixture);
    CHECK_OK(NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));

    memset(connection, 0, sizeof(*connection));
    connection->LocalPort = LISTEN_PORT;
    connection->RemotePort = peerPort;
    connection->Iss = ExpectedIss(fixture, KEY_RANDOM, LISTEN_PORT, g_peerAddress, peerPort, fixture->Now);
    connection->OurNext = connection->Iss + 1;
    connection->PeerNext = peerIsn + 1;
    expected = (Expected_t) {
        .SourcePort = LISTEN_PORT, .DestinationPort = peerPort, .Sequence = connection->Iss,
        .Acknowledgment = peerIsn + 1, .Flags = SYN | ACK, .Window = SOCKET_SPACE, .Mss = OUR_MSS
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CHECK(State(fixture, child) == NET_TCP_STATE_SYN_RECEIVED);
    ClearSent(fixture);
}

// A listener, a SYN, the open, and the final acknowledgment.
static void
Accepted(Fixture_t* fixture, TestSocket_t* listener, TestSocket_t* child, Connection_t* connection)
{
    Listen(fixture, listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, listener, child, PEER_PORT, PEER_ISN, connection);
    SendOn(fixture, connection, connection->PeerNext, connection->OurNext, ACK);
    CHECK(fixture->SentCount == 0);
    CHECK(State(fixture, child) == NET_TCP_STATE_ESTABLISHED);
    CheckEvent(child, 0, NET_TCP_EVENT_ACCEPTABLE, OS_EOK);
    child->ReceiveBase = connection->PeerNext;
}

// A segment of text from the peer: length bytes from sequence on, with ACK
// and the flags given.
static PeerSegment_t
Text(const Connection_t* connection, uint32_t sequence, uint32_t length, uint8_t flags)
{
    PeerSegment_t segment = On(connection, sequence, connection->OurNext, ACK | flags);

    segment.TextLength = length;
    return segment;
}

static void
SendText(Fixture_t* fixture, const Connection_t* connection, uint32_t sequence, uint32_t length, uint8_t flags)
{
    PeerSegment_t segment = Text(connection, sequence, length, flags);

    Send(fixture, &segment);
}

// Hands a segment of text to the bridge without running the stack, so
// several of them reach TCP in one pass.
static void
QueueText(Fixture_t* fixture, const Connection_t* connection, uint32_t sequence, uint32_t length, uint8_t flags)
{
    uint8_t       frame[MAX_FRAME];
    PeerSegment_t segment = Text(connection, sequence, length, flags);

    Queue(fixture, frame, MakeFrame(frame, &segment), 0, 0);
}

// Fills the receive window of an established connection with text in one
// pass, and checks the acknowledgment with a window of zero.
static void
FillWindow(Fixture_t* fixture, TestSocket_t* socket, Connection_t* connection)
{
    uint32_t window = Record(fixture, &socket->Ref)->ReceiveWindow;
    uint32_t part;

    while (window > 0) {
        part = window < 1000 ? window : 1000;
        QueueText(fixture, connection, connection->PeerNext, part, 0);
        connection->PeerNext += part;
        window -= part;
    }
    Drain(fixture);
    CheckAck(fixture, connection, 0);
    ClearSent(fixture);
}

// Runs the end of a pass after a call of the layer, as the worker does after
// the work item that made the call.
static void
EndPass(Fixture_t* fixture)
{
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
}

/**
 * Module and sockets.
 */

static void
TestAddChecks(void)
{
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    NetTcpConfig_t      config;
    NetIpv4_t*          ipv4;
    NetTcp_t*           tcp = NULL;
    uint32_t            i;

    CreateStack(fixture);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetIpv4Add(&services, &ipv4));

    config = TestConfig();
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpAdd(NULL, ipv4, &config, &tcp));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpAdd(&services, NULL, &config, &tcp));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpAdd(&services, ipv4, NULL, &tcp));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpAdd(&services, ipv4, &config, NULL));
    // Each setting out of its range.
    for (i = 0; i < 19; i++) {
        config = TestConfig();
        switch (i) {
            case 0: config.HopLimit = 0; break;
            case 1: config.MaxBacklog = 0; break;
            case 2: config.RetransmitMinNanoseconds = 0; break;
            case 3: config.RetransmitMinNanoseconds = 2 * SECOND; break;
            case 4: config.RetransmitMaxNanoseconds = SECOND / 2; break;
            case 5: config.DelayedAckNanoseconds = 0; break;
            case 6: config.TimeWaitNanoseconds = 0; break;
            case 7: config.FinWait2Nanoseconds = 0; break;
            case 8: config.IncomingNanoseconds = 0; break;
            case 9: config.InitialWindowSegments = 0; break;
            case 10: config.RepliesPerSecond = 0; break;
            case 11: config.RepliesPerSecond = 1000000001; break;
            case 12: config.ReplyBurst = 0; break;
            case 13: config.MaxSockets = 0; break;
            case 14: config.MaxSegmentsPerConnection = 0; break;
            case 15: config.MinSendMss = 0; break;
            case 16: config.RetransmitFallbackNanoseconds = config.RetransmitMinNanoseconds - 1; break;
            case 17: config.RetransmitFallbackNanoseconds = config.RetransmitMaxNanoseconds + 1; break;
            default: config.EphemeralFirst = 0; break;
        }
        CHECK_STATUS(OS_EINVALPARAMS, NetTcpAdd(&services, ipv4, &config, &tcp));
    }
    {
        NetModuleServices_t noRandom = services;
        config = TestConfig();
        noRandom.Random = NULL;
        CHECK_STATUS(OS_EINVALPARAMS, NetTcpAdd(&noRandom, ipv4, &config, &tcp));
    }
    CHECK(tcp == NULL);

    // TCP is registered once with IPv4.
    config = TestConfig();
    CHECK_OK(NetTcpAdd(&services, ipv4, &config, &tcp));
    CHECK(tcp != NULL);
    CHECK_STATUS(OS_EEXISTS, NetTcpAdd(&services, ipv4, &config, &tcp));

    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

static void
TestOpen(void)
{
    Fixture_t*        fixture = Start();
    TestSocket_t      sockets[TEST_SOCKETS + 1];
    NetTcpHandlers_t  handlers;
    NetTcpSocketRef_t ref;
    NetPortTuple_t    tuple;
    uint32_t          timers = TimerCount(fixture);
    uint32_t          i;

    InitSocket(fixture, &sockets[0]);
    handlers = Handlers(&sockets[0]);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketOpen(NULL, &handlers, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketOpen(fixture->Tcp, NULL, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketOpen(fixture->Tcp, &handlers, NULL));
    // Every one of the seven functions is required.
    for (i = 0; i < 7; i++) {
        handlers = Handlers(&sockets[0]);
        switch (i) {
            case 0: handlers.SendLength = NULL; break;
            case 1: handlers.SendSpans = NULL; break;
            case 2: handlers.SendConsume = NULL; break;
            case 3: handlers.ReceiveSpace = NULL; break;
            case 4: handlers.ReceiveSpans = NULL; break;
            case 5: handlers.ReceiveCommit = NULL; break;
            default: handlers.Event = NULL; break;
        }
        CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketOpen(fixture->Tcp, &handlers, &ref));
    }

    // A new socket is CLOSED and unbound, and each record has its timer entry.
    for (i = 0; i < TEST_SOCKETS; i++) {
        OpenSocket(fixture, &sockets[i]);
        CHECK(State(fixture, &sockets[i]) == NET_TCP_STATE_CLOSED);
        CHECK(LastError(fixture, &sockets[i]) == OS_EOK);
    }
    CHECK(TimerCount(fixture) == timers + TEST_SOCKETS);
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &sockets[0].Ref, &tuple));
    CHECK(tuple.LocalAddress.Family == NET_FAMILY_NONE && tuple.LocalPort == 0);
    CHECK(Stats(fixture).Sockets == TEST_SOCKETS);

    // The pool is full and no record is in TIME-WAIT.
    handlers = Handlers(&sockets[TEST_SOCKETS]);
    CHECK_STATUS(OS_EBUSY, NetTcpSocketOpen(fixture->Tcp, &handlers, &ref));
    CHECK(Stats(fixture).TimeWaitReclaimed == 0);

    // Closing gives the record and the timer entry back.
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &sockets[0].Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(TimerCount(fixture) == timers + TEST_SOCKETS - 1);
    CHECK_OK(NetTcpSocketOpen(fixture->Tcp, &handlers, &ref));
    CHECK(sockets[0].DataCalls == 0);
    Stop(fixture);
}

static void
TestStaleReferences(void)
{
    Fixture_t*        fixture = Start();
    TestSocket_t      socket;
    TestSocket_t      other;
    NetTcpSocketRef_t stale;
    NetTcpHandlers_t  handlers;
    NetTcpIncoming_t  incoming;
    NetAddress_t      any = Any4();
    NetAddress_t      peer = V4(g_peerAddress);
    NetPortTuple_t    tuple;
    enum NetTcpState  state;
    oserr_t           error;

    OpenSocket(fixture, &socket);
    stale = socket.Ref;
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    // The slot gets a new record with a new generation.
    OpenSocket(fixture, &other);
    CHECK(other.Ref.Slot == stale.Slot && other.Ref.Generation != stale.Generation);

    handlers = Handlers(&socket);
    CHECK_STATUS(OS_ENOENT, NetTcpSocketBind(fixture->Tcp, &stale, &any, 1000));
    CHECK_STATUS(OS_ENOENT, NetTcpSocketListen(fixture->Tcp, &stale, 1));
    CHECK_STATUS(OS_ENOENT, NetTcpSocketConnect(fixture->Tcp, &stale, &peer, 1, fixture->Now));
    CHECK_STATUS(OS_ENOENT, NetTcpSocketShutdown(fixture->Tcp, &stale, fixture->Now));
    CHECK_STATUS(OS_ENOENT, NetTcpSocketClose(fixture->Tcp, &stale, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    CHECK_STATUS(OS_ENOENT, NetTcpSocketGetTuple(fixture->Tcp, &stale, &tuple));
    CHECK_STATUS(OS_ENOENT, NetTcpSocketGetStatus(fixture->Tcp, &stale, &state, &error));
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingNext(fixture->Tcp, &stale, &incoming));
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingOpen(fixture->Tcp, &stale, &handlers, fixture->Now));
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingRefuse(fixture->Tcp, &stale));
    // A zero generation names nothing.
    stale.Generation = 0;
    CHECK_STATUS(OS_ENOENT, NetTcpSocketGetTuple(fixture->Tcp, &stale, &tuple));
    // The new socket is untouched.
    CHECK(State(fixture, &other) == NET_TCP_STATE_CLOSED);
    Stop(fixture);
}

static void
TestBind(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    TestSocket_t   other;
    NetAddress_t   any = Any4();
    NetAddress_t   ours = V4(g_ourAddress);
    NetAddress_t   foreign = V4(g_peerAddress);
    NetAddress_t   v6 = { .Family = NET_FAMILY_IPV6 };
    NetPortTuple_t tuple;

    OpenSocket(fixture, &socket);
    OpenSocket(fixture, &other);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketBind(fixture->Tcp, &socket.Ref, NULL, 80));
    CHECK_STATUS(OS_EAFNOSUPPORT, NetTcpSocketBind(fixture->Tcp, &socket.Ref, &v6, 80));
    CHECK_STATUS(OS_EADDRNOTAVAIL, NetTcpSocketBind(fixture->Tcp, &socket.Ref, &foreign, 80));
    CHECK_OK(NetTcpSocketBind(fixture->Tcp, &socket.Ref, &ours, 80));
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    CHECK(tuple.LocalPort == 80 && NetAddressEquals(&tuple.LocalAddress, &ours));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketBind(fixture->Tcp, &socket.Ref, &ours, 81));
    CHECK_STATUS(OS_EADDRINUSE, NetTcpSocketBind(fixture->Tcp, &other.Ref, &any, 80));
    // Port 0 asks for an ephemeral port.
    fixture->Random = 2;
    CHECK_OK(NetTcpSocketBind(fixture->Tcp, &other.Ref, &any, 0));
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &other.Ref, &tuple));
    CHECK(tuple.LocalPort == EPHEMERAL_FIRST + 2);
    Stop(fixture);
}

static void
TestListen(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    listener;
    TestSocket_t    connected;
    NetAddress_t    peer = V4(g_peerAddress);
    NetPortTuple_t  tuple;
    Connection_t    connection;

    // A socket that listens without a bind gets the wildcard and an ephemeral
    // port.
    OpenSocket(fixture, &listener);
    fixture->Random = 1;
    CHECK_OK(NetTcpSocketListen(fixture->Tcp, &listener.Ref, 0));
    CHECK(State(fixture, &listener) == NET_TCP_STATE_LISTEN);
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &listener.Ref, &tuple));
    CHECK(tuple.LocalPort == EPHEMERAL_FIRST + 1 && NetAddressIsUnspecified(&tuple.LocalAddress));
    CHECK(tuple.LocalAddress.Family == NET_FAMILY_IPV4);
    // A backlog of 0 counts as 1, a larger one is lowered, and listen again
    // changes the backlog.
    CHECK(Record(fixture, &listener.Ref)->Backlog == 1);
    CHECK_OK(NetTcpSocketListen(fixture->Tcp, &listener.Ref, 100));
    CHECK(Record(fixture, &listener.Ref)->Backlog == TEST_BACKLOG);
    CHECK(State(fixture, &listener) == NET_TCP_STATE_LISTEN);
    // A listener cannot connect or bind.
    CHECK_STATUS(OS_EISCONNECTED, NetTcpSocketConnect(fixture->Tcp, &listener.Ref, &peer, 1, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketBind(fixture->Tcp, &listener.Ref, &peer, 1));
    // A socket that connected cannot listen.
    ActiveOpen(fixture, &connected, &connection);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketListen(fixture->Tcp, &connected.Ref, 1));
    CHECK(State(fixture, &connected) == NET_TCP_STATE_SYN_SENT);
    Stop(fixture);
}

/**
 * Active open.
 */

static void
TestConnectSyn(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    Connection_t   connection;
    NetPortTuple_t tuple;
    NetTcpStats_t  stats;

    // ActiveOpen checks the SYN byte by byte, with the first sequence number
    // of RFC 6528 and the MSS of the path.
    fixture->Random = 3;
    ActiveOpen(fixture, &socket, &connection);
    CHECK(connection.LocalPort == EPHEMERAL_FIRST + 3);
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    CHECK(memcmp(tuple.LocalAddress.Bytes, g_ourAddress, 4) == 0 && tuple.LocalAddress.Family == NET_FAMILY_IPV4);
    CHECK(memcmp(tuple.RemoteAddress.Bytes, g_peerAddress, 4) == 0 && tuple.RemotePort == PEER_PORT);
    CHECK(socket.SpaceCalls == 1 && socket.DataCalls == 0 && socket.EventCount == 0);
    stats = Stats(fixture);
    CHECK(stats.ActiveOpens == 1 && stats.SegmentsAccepted == 1);
    CHECK(Record(fixture, &socket.Ref)->LocalMss == OUR_MSS);
    CHECK(Record(fixture, &socket.Ref)->SendMss == 536);

    // The window is capped at 65535 without window scaling.
    {
        TestSocket_t   large;
        NetAddress_t   peer = V4(g_otherPeerAddress);
        uint8_t*       tcp;

        OpenSocket(fixture, &large);
        large.Space = 100000;
        CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &large.Ref, &peer, PEER_PORT, fixture->Now));
        // 10.0.0.3 is not known, so the SYN waits for ARP and only an ARP
        // request leaves.
        CHECK(fixture->SentCount == 1 && IsArpRequest(&fixture->Sent[0]));
        CHECK(Record(fixture, &large.Ref)->ReceiveWindow == 65535);
        (void)tcp;
    }
    Stop(fixture);
}

static void
TestConnectErrors(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    TestSocket_t   other;
    NetAddress_t   peer = V4(g_peerAddress);
    NetAddress_t   any = Any4();
    NetAddress_t   ours = V4(g_ourAddress);
    NetAddress_t   broadcast = V4(g_broadcastAddress);
    NetAddress_t   directed = V4(g_directedAddress);
    NetAddress_t   faraway = V4((uint8_t[4]) { 192, 168, 1, 1 });
    NetAddress_t   v6 = { .Family = NET_FAMILY_IPV6, .Bytes = { 0x20, 1 } };
    NetPortTuple_t tuple;

    OpenSocket(fixture, &socket);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, NULL, 1, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, 0, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &any, 1, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &broadcast, 1, fixture->Now));
    CHECK_STATUS(OS_EAFNOSUPPORT, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &v6, 1, fixture->Now));
    CHECK_STATUS(OS_EPERMISSIONS, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &directed, 1, fixture->Now));
    CHECK_STATUS(OS_ENETUNREACH, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &faraway, 1, fixture->Now));
    // A broken receive buffer fails the connect.
    socket.SpaceStatus = OS_EPROTOCOL;
    CHECK_STATUS(OS_EPROTOCOL, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, 1, fixture->Now));
    socket.SpaceStatus = OS_EOK;
    // Nothing changed and nothing was sent.
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && fixture->SentCount == 0);
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    CHECK(tuple.LocalPort == 0);

    // A connect keeps the port of a bind, and its entry stops another bind.
    CHECK_OK(NetTcpSocketBind(fixture->Tcp, &socket.Ref, &ours, 5000));
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK_STATUS(OS_EISCONNECTED, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    OpenSocket(fixture, &other);
    CHECK_STATUS(OS_EADDRINUSE, NetTcpSocketBind(fixture->Tcp, &other.Ref, &ours, 5000));
    CHECK_STATUS(OS_EADDRINUSE, NetTcpSocketBind(fixture->Tcp, &other.Ref, &any, 5000));
    Stop(fixture);
}

static void
TestConnectBoundWildcard(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetAddress_t   any = Any4();
    NetAddress_t   peer = V4(g_peerAddress);
    NetPortTuple_t tuple;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketBind(fixture->Tcp, &socket.Ref, &any, 6000));
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    CHECK(tuple.LocalPort == 6000 && memcmp(tuple.LocalAddress.Bytes, g_ourAddress, 4) == 0);
    CHECK(fixture->SentCount == 1 && ReadBe16(&fixture->Sent[0].Bytes[TCP_START]) == 6000);
    ClearSent(fixture);

    // A socket bound to its second address keeps it as the source.
    {
        static const uint8_t second[4] = { 10, 0, 0, 5 };
        NetInterfaceAddress_t address = {
            .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 5 } }, .PrefixLength = 24,
            .Interface = fixture->Interface, .State = NET_ADDRESS_PREFERRED, .PreferredUntil = NET_TIME_NONE,
            .ValidUntil = NET_TIME_NONE
        };
        NetAddressRef_t addressRef;
        NetAddress_t    bound = V4(second);
        TestSocket_t    other;
        Expected_t      expected;

        CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(fixture->Core), &address, &addressRef));
        OpenSocket(fixture, &other);
        CHECK_OK(NetTcpSocketBind(fixture->Tcp, &other.Ref, &bound, 6001));
        CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &other.Ref, &peer, PEER_PORT, fixture->Now));
        CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &other.Ref, &tuple));
        CHECK(memcmp(tuple.LocalAddress.Bytes, second, 4) == 0);
        expected = (Expected_t) {
            .SourcePort = 6001, .DestinationPort = PEER_PORT, .Flags = SYN, .Window = SOCKET_SPACE,
            .Mss = OUR_MSS
        };
        CHECK(fixture->SentCount == 1);
        // The first sequence number hashes 10.0.0.5, which ExpectedIss does
        // not know, so it is read from the frame.
        expected.Sequence = ReadBe32(&fixture->Sent[0].Bytes[TCP_START + 4]);
        CheckSentFrom(fixture, 0, second, g_peerAddress, &expected);
    }
    Stop(fixture);
}

static void
TestActiveHandshake(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    NetTcpStats_t stats;

    ActiveOpen(fixture, &socket, &connection);
    fixture->Now += 100 * MILLISECOND;
    CompleteActive(fixture, &socket, &connection);
    CHECK(socket.EventCount == 1);
    // The MSS of the peer, the window of the SYN-ACK and a round trip sample
    // of 100 ms: SRTT 100 ms, RTTVAR 50 ms, RTO 300 ms (RFC 6298 section 2.2).
    CHECK(Record(fixture, &socket.Ref)->SendMss == PEER_MSS);
    CHECK(Record(fixture, &socket.Ref)->SendWindow == PEER_WINDOW);
    CHECK(Record(fixture, &socket.Ref)->RetransmitTimeout == 300 * MILLISECOND);
    CHECK(Record(fixture, &socket.Ref)->RetransmitDeadline == NET_TIME_NONE);
    stats = Stats(fixture);
    CHECK(stats.Established == 1 && stats.Accepted == 1);
    // Nothing more is sent later.
    Advance(fixture, 200 * SECOND);
    CHECK(fixture->SentCount == 0);
    Stop(fixture);
}

static void
TestPeerMss(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    PeerSegment_t segment;

    // A larger MSS of the peer is lowered to the one this side announced.
    ActiveOpen(fixture, &socket, &connection);
    segment = On(&connection, PEER_ISN, connection.Iss + 1, SYN | ACK);
    segment.Mss = 9000;
    Send(fixture, &segment);
    CHECK(Record(fixture, &socket.Ref)->SendMss == OUR_MSS);
    ClearSent(fixture);

    // A FIN in the SYN-ACK closes the side of the peer at once.
    {
        TestSocket_t closing;
        Connection_t third;

        ActiveOpen(fixture, &closing, &third);
        segment = On(&third, PEER_ISN, third.Iss + 1, SYN | ACK | FIN);
        Send(fixture, &segment);
        third.PeerNext = PEER_ISN + 2;
        CheckAck(fixture, &third, SOCKET_SPACE);
        CHECK(State(fixture, &closing) == NET_TCP_STATE_CLOSE_WAIT);
        CheckEvent(&closing, 0, NET_TCP_EVENT_CONNECTED, OS_EOK);
        CheckEvent(&closing, 1, NET_TCP_EVENT_PEER_CLOSED, OS_EOK);
        ClearSent(fixture);
    }

    // Without an option the peer gets 536.
    {
        TestSocket_t other;
        Connection_t second;

        ActiveOpen(fixture, &other, &second);
        segment = On(&second, PEER_ISN, second.Iss + 1, SYN | ACK);
        Send(fixture, &segment);
        CHECK(Record(fixture, &other.Ref)->SendMss == 536);
    }
    Stop(fixture);
}

static void
TestSynSentBadAck(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    PeerSegment_t segment;
    Expected_t    expected;

    ActiveOpen(fixture, &socket, &connection);
    // SEG.ACK = ISS acknowledges nothing: <SEQ=SEG.ACK><CTL=RST>.
    SendOn(fixture, &connection, PEER_ISN, connection.Iss, SYN | ACK);
    expected = (Expected_t) {
        .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.Iss, .Flags = RST
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    // SEG.ACK beyond SND.NXT.
    SendOn(fixture, &connection, PEER_ISN, connection.Iss + 2, ACK);
    expected.Sequence = connection.Iss + 2;
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    // A reset with a bad ACK gets nothing.
    SendOn(fixture, &connection, PEER_ISN, connection.Iss + 2, RST | ACK);
    CHECK(fixture->SentCount == 0);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_ACKNOWLEDGMENT] == 3);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_SYN_SENT && socket.EventCount == 0);
    (void)segment;
    Stop(fixture);
}

static void
TestSynSentReset(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    ActiveOpen(fixture, &socket, &connection);
    // A reset without ACK is dropped.
    SendOn(fixture, &connection, 0, 0, RST);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_SYN_SENT);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_NO_ACK] == 1);
    // A segment with neither SYN nor RST is dropped.
    SendOn(fixture, &connection, 5, connection.Iss + 1, ACK);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_NO_ACK] == 2);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_SYN_SENT);
    // A reset with an acceptable ACK refuses the connection.
    SendOn(fixture, &connection, 0, connection.Iss + 1, RST | ACK);
    CHECK(fixture->SentCount == 0);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED);
    CHECK(socket.EventCount == 1);
    CheckEvent(&socket, 0, NET_TCP_EVENT_CONNECT_FAILED, OS_ECONNREFUSED);
    CHECK(LastError(fixture, &socket) == OS_ECONNREFUSED);
    CHECK(Stats(fixture).ResetsReceived == 1);
    // The port is free, and nothing is retransmitted.
    Advance(fixture, 10 * SECOND);
    CHECK(fixture->SentCount == 0);
    SendOn(fixture, &connection, PEER_ISN, connection.Iss + 1, SYN | ACK);
    CHECK(fixture->SentCount == 1 && Stats(fixture).Dropped[NET_TCP_DROP_NO_SOCKET] == 1);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(socket.EventCount == 1);
    Stop(fixture);
}

static void
TestSimultaneousOpen(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    Expected_t    expected;
    PeerSegment_t segment;

    ActiveOpen(fixture, &socket, &connection);
    // The peer sends its own SYN: SYN-RECEIVED and a SYN-ACK with the same ISS.
    segment = On(&connection, PEER_ISN, 0, SYN);
    segment.Mss = PEER_MSS;
    Send(fixture, &segment);
    expected = (Expected_t) {
        .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.Iss,
        .Acknowledgment = PEER_ISN + 1, .Flags = SYN | ACK, .Window = SOCKET_SPACE, .Mss = OUR_MSS
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_SYN_RECEIVED && socket.EventCount == 0);
    ClearSent(fixture);

    // The SYN-ACK of the peer ends the handshake. Its SYN sits one before
    // RCV.NXT and is taken off.
    SendOn(fixture, &connection, PEER_ISN, connection.Iss + 1, SYN | ACK);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
    CHECK(socket.EventCount == 1);
    CheckEvent(&socket, 0, NET_TCP_EVENT_CONNECTED, OS_EOK);
    CHECK(fixture->SentCount == 0);
    CHECK(Record(fixture, &socket.Ref)->SendWindow == PEER_WINDOW);
    Stop(fixture);
}

static void
TestSimultaneousOpenReset(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;

    ActiveOpen(fixture, &socket, &connection);
    SendOn(fixture, &connection, PEER_ISN, 0, SYN);
    ClearSent(fixture);
    // A reset at RCV.NXT in SYN-RECEIVED of an active open refuses it.
    SendOn(fixture, &connection, PEER_ISN + 1, 0, RST);
    CheckEvent(&socket, 0, NET_TCP_EVENT_CONNECT_FAILED, OS_ECONNREFUSED);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED);
    Stop(fixture);
}

static void
TestSynRetransmissions(void)
{
    static const uint64_t times[] = { 1, 3, 7, 15, 31, 63 };
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    Expected_t    expected;
    uint64_t      start = fixture->Now;
    uint32_t      i;

    ActiveOpen(fixture, &socket, &connection);
    expected = (Expected_t) {
        .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.Iss,
        .Flags = SYN, .Window = SOCKET_SPACE, .Mss = OUR_MSS
    };
    // RFC 6298 section 5.5: each retransmission doubles the time.
    for (i = 0; i < 6; i++) {
        Advance(fixture, start + times[i] * SECOND - 1 - fixture->Now);
        CHECK(fixture->SentCount == 0);
        Advance(fixture, 1);
        CHECK(fixture->SentCount == 1);
        CheckSent(fixture, 0, &expected);
        CHECK(Record(fixture, &socket.Ref)->TimedSince == NET_TIME_NONE);
        ClearSent(fixture);
    }
    CHECK(Stats(fixture).Retransmissions == 6);
    // After the sixth retry the connect fails at 127 s.
    Advance(fixture, start + 127 * SECOND - 1 - fixture->Now);
    CHECK(socket.EventCount == 0);
    Advance(fixture, 1);
    CHECK(fixture->SentCount == 0);
    CheckEvent(&socket, 0, NET_TCP_EVENT_CONNECT_FAILED, OS_ETIMEOUT);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && Stats(fixture).RetriesExhausted == 1);
    CHECK(LastError(fixture, &socket) == OS_ETIMEOUT);
    Stop(fixture);
}

static void
TestSynWaitsForArp(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture = StartWith(&config, false);
    TestSocket_t   socket;
    NetAddress_t   peer = V4(g_peerAddress);
    uint32_t       i;
    uint32_t       syns = 0;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK(fixture->SentCount == 1 && IsArpRequest(&fixture->Sent[0]));
    ClearSent(fixture);
    // The retransmission time passes while the SYN waits. The waiting SYN
    // stands in for a second one.
    Advance(fixture, SECOND);
    CHECK(Stats(fixture).SegmentsAccepted == 1 && Stats(fixture).Retransmissions == 1);
    ClearSent(fixture);
    AnswerArp(fixture);
    for (i = 0; i < fixture->SentCount; i++) {
        syns += IsArpRequest(&fixture->Sent[i]) ? 0 : 1;
    }
    CHECK(syns == 1 && Record(fixture, &socket.Ref)->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED);
    // Once it has left, the next deadline sends a second one.
    ClearSent(fixture);
    CHECK(Record(fixture, &socket.Ref)->NeighborWait == NET_TCP_NEIGHBOR_WAIT_NONE);
    Advance(fixture, 2 * SECOND);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == SYN);
    Stop(fixture);
}

static void
TestSynHostUnreachable(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture;
    TestSocket_t   socket;
    NetAddress_t   peer = V4(g_peerAddress);
    uint32_t       i;

    // Few retries, so the neighbor that never answers ends the connect.
    config.SynRetries = 2;
    fixture = StartWith(&config, false);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    for (i = 0; i < 60 && socket.EventCount == 0; i++) {
        Advance(fixture, SECOND);
        FinishTransmits(fixture);
    }
    CHECK(socket.EventCount == 1);
    CheckEvent(&socket, 0, NET_TCP_EVENT_CONNECT_FAILED, OS_EHOSTUNREACHABLE);
    Stop(fixture);
}

// A SYN that finds no room is not on its way. It counts as lost, and its
// deadline sends it again.
static void
TestSynRefused(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    NetAddress_t    peer = V4(g_peerAddress);
    NetTcpRecord_t* record;

    OpenSocket(fixture, &socket);
    record = Record(fixture, &socket.Ref);
    fixture->TxBusy = true;
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK(fixture->SentCount == 0 && Stats(fixture).SegmentsRefused == 1);
    CHECK(Stats(fixture).SegmentsAccepted == 0 && Stats(fixture).SegmentsInFlight == 0);
    CHECK(record->SegmentsInFlight == 0 && record->TimedSince == NET_TIME_NONE);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_SYN_SENT);
    fixture->TxBusy = false;
    Advance(fixture, SECOND);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == SYN);
    CHECK(Stats(fixture).SegmentsAccepted == 1 && record->SegmentsInFlight == 1);
    Stop(fixture);
}

static void
TestCloseSynSent(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture = StartWith(&config, false);
    TestSocket_t   socket;
    NetAddress_t   peer = V4(g_peerAddress);
    NetPortTuple_t tuple;
    PeerSegment_t  segment;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    ClearSent(fixture);
    // The record is free at once. The SYN that waits for ARP still leaves.
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(Stats(fixture).Sockets == 0 && Stats(fixture).SegmentsInFlight == 1);
    AnswerArp(fixture);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == SYN);
    ClearSent(fixture);
    CHECK(Stats(fixture).SegmentsInFlight == 0 && Stats(fixture).SegmentsCompleted == 1);
    CHECK(socket.EventCount == 0);
    // A late SYN-ACK finds no record and gets a reset.
    segment = (PeerSegment_t) {
        .SourcePort = PEER_PORT, .DestinationPort = tuple.LocalPort, .Sequence = PEER_ISN, .Acknowledgment = 77,
        .Flags = SYN | ACK, .Window = PEER_WINDOW
    };
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == RST);
    Stop(fixture);
}

/**
 * Passive open.
 */

static void
TestPassiveOpen(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  listener;
    TestSocket_t  child;
    Connection_t  connection;
    NetTcpStats_t stats;
    uint32_t      timers;

    Listen(fixture, &listener, TEST_BACKLOG);
    timers = TimerCount(fixture);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    // Nothing is answered yet. The listener hears of the connection.
    CHECK(fixture->SentCount == 0);
    CHECK(listener.EventCount == 1);
    CheckEvent(&listener, 0, NET_TCP_EVENT_INCOMING, OS_EOK);
    CHECK(TimerCount(fixture) == timers + 1);
    stats = Stats(fixture);
    CHECK(stats.PassiveOpens == 1 && stats.Sockets == 2);

    fixture->Now += 2 * SECOND;
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    CHECK(Record(fixture, &child.Ref)->SendMss == PEER_MSS);
    CHECK(Record(fixture, &child.Ref)->LifeDeadline == NET_TIME_NONE);
    CHECK(Record(fixture, &listener.Ref)->IncomingCount == 1);
    SendOn(fixture, &connection, PEER_ISN + 1, connection.OurNext, ACK);
    CHECK(fixture->SentCount == 0);
    CHECK(State(fixture, &child) == NET_TCP_STATE_ESTABLISHED);
    CHECK(child.EventCount == 1);
    CheckEvent(&child, 0, NET_TCP_EVENT_ACCEPTABLE, OS_EOK);
    // The handshake ended, so the backlog has room again.
    CHECK(Record(fixture, &listener.Ref)->IncomingCount == 0);
    CHECK(listener.EventCount == 1 && child.DataCalls == 0);
    // The incoming life time no longer applies.
    Advance(fixture, 3 * TEST_INCOMING);
    CHECK(State(fixture, &child) == NET_TCP_STATE_ESTABLISHED);
    Stop(fixture);
}

static void
TestRepeatedSynWhileWaiting(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  listener;
    TestSocket_t  child;
    Connection_t  connection;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    // The same SYN again, before and after the layer took it, changes
    // nothing and is answered by nothing.
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    CHECK(fixture->SentCount == 0 && listener.EventCount == 1 && Stats(fixture).Sockets == 2);
    {
        NetTcpIncoming_t incoming;
        CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
        SendSyn(fixture, PEER_PORT, PEER_ISN);
        CHECK(fixture->SentCount == 0);
        // Anything else is dropped without an answer, also a reset away from
        // RCV.NXT and a SYN with another sequence number.
        SendSyn(fixture, PEER_PORT, PEER_ISN + 50);
        connection = (Connection_t) { .LocalPort = LISTEN_PORT, .RemotePort = PEER_PORT };
        SendOn(fixture, &connection, PEER_ISN + 1, 1, ACK);
        SendOn(fixture, &connection, PEER_ISN + 2, 0, RST);
        CHECK(fixture->SentCount == 0 && Stats(fixture).Dropped[NET_TCP_DROP_WAITING] == 3);
        // The peer gives up: a reset at RCV.NXT frees the record.
        SendOn(fixture, &connection, PEER_ISN + 1, 0, RST);
        CHECK(Stats(fixture).ResetsReceived == 1 && Stats(fixture).Sockets == 1);
        CHECK(Record(fixture, &listener.Ref)->IncomingCount == 0);
        InitSocket(fixture, &child);
        {
            NetTcpHandlers_t handlers = Handlers(&child);
            CHECK_STATUS(OS_ENOENT, NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
        }
    }
    Stop(fixture);
}

static void
TestBacklog(void)
{
    Fixture_t*       fixture = Start();
    TestSocket_t     listener;
    TestSocket_t     child;
    Connection_t     connection;
    NetTcpIncoming_t incoming;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, 7001, PEER_ISN);
    SendSyn(fixture, 7002, PEER_ISN);
    // The third is beyond the backlog and dropped silently.
    SendSyn(fixture, 7003, PEER_ISN);
    CHECK(fixture->SentCount == 0 && listener.EventCount == 2);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_BACKLOG] == 1);
    // A connection the layer opened still counts while its handshake runs.
    OpenIncoming(fixture, &listener, &child, 7001, PEER_ISN, &connection);
    SendSyn(fixture, 7003, PEER_ISN);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_BACKLOG] == 2);
    // A refused one frees its place.
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    CHECK_OK(NetTcpIncomingRefuse(fixture->Tcp, &incoming.Ref));
    SendSyn(fixture, 7003, PEER_ISN);
    CHECK(listener.EventCount == 3);
    // The end of a handshake frees a place too.
    SendOn(fixture, &connection, PEER_ISN + 1, connection.OurNext, ACK);
    SendSyn(fixture, 7004, PEER_ISN);
    CHECK(listener.EventCount == 4 && Stats(fixture).Dropped[NET_TCP_DROP_BACKLOG] == 2);
    Stop(fixture);
}

static void
TestNoRecordForSyn(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t listener;
    TestSocket_t sockets[TEST_SOCKETS - 1];
    uint32_t     i;

    Listen(fixture, &listener, TEST_BACKLOG);
    for (i = 0; i < TEST_SOCKETS - 1; i++) {
        OpenSocket(fixture, &sockets[i]);
    }
    SendSyn(fixture, 7001, PEER_ISN);
    CHECK(fixture->SentCount == 0 && listener.EventCount == 0);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_NO_RECORD] == 1);
    Stop(fixture);
}

static void
TestIncomingNext(void)
{
    Fixture_t*       fixture = Start();
    TestSocket_t     listener;
    TestSocket_t     plain;
    NetTcpIncoming_t first;
    NetTcpIncoming_t second;
    NetTcpConfig_t   config = TestConfig();

    Listen(fixture, &listener, TEST_BACKLOG);
    OpenSocket(fixture, &plain);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpIncomingNext(fixture->Tcp, &plain.Ref, &first));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpIncomingNext(fixture->Tcp, &listener.Ref, NULL));
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &first));
    // The oldest first.
    SendSyn(fixture, 7001, PEER_ISN);
    SendSyn(fixture, 7002, PEER_ISN);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &first));
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &second));
    CHECK(first.Tuple.RemotePort == 7001 && second.Tuple.RemotePort == 7002);
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &first));
    Stop(fixture);

    // Taken from inside the event.
    fixture = Start();
    Listen(fixture, &listener, TEST_BACKLOG);
    listener.OnIncoming = INCOMING_TAKE;
    SendSyn(fixture, 7001, PEER_ISN);
    CHECK(listener.IncomingCount == 1 && listener.Incoming[0].Tuple.RemotePort == 7001);
    CHECK(Record(fixture, &listener.Incoming[0].Ref)->SocketState == NET_TCP_SOCKET_OFFERED);
    // Refused from inside the event: nothing is left and nothing is sent.
    listener.OnIncoming = INCOMING_REFUSE;
    SendSyn(fixture, 7002, PEER_ISN);
    CHECK(Stats(fixture).Sockets == 2 && Stats(fixture).IncomingRefused == 1 && fixture->SentCount == 0);
    (void)config;
    Stop(fixture);
}

static void
TestIncomingRefuse(void)
{
    Fixture_t*       fixture = Start();
    TestSocket_t     listener;
    NetTcpIncoming_t incoming;
    TestSocket_t     child;
    NetTcpHandlers_t handlers;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, 7001, PEER_ISN);
    // A connection that was not handed out cannot be refused or opened.
    incoming.Ref.Slot = Record(fixture, &listener.Ref)->IncomingFirst;
    incoming.Ref.Generation = NetTcpGetGeneration(fixture->Tcp, incoming.Ref.Slot);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpIncomingRefuse(fixture->Tcp, &incoming.Ref));
    InitSocket(fixture, &child);
    handlers = Handlers(&child);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    // A listener is not an incoming connection.
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpIncomingRefuse(fixture->Tcp, &listener.Ref));

    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    CHECK_OK(NetTcpIncomingRefuse(fixture->Tcp, &incoming.Ref));
    CHECK(fixture->SentCount == 0 && Stats(fixture).IncomingRefused == 1 && Stats(fixture).Sockets == 1);
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    // The peer sends its SYN again and gets a new chance.
    SendSyn(fixture, 7001, PEER_ISN);
    CHECK(listener.EventCount == 2);
    Stop(fixture);
}

static void
TestIncomingExpiry(void)
{
    Fixture_t*       fixture = Start();
    TestSocket_t     listener;
    NetTcpIncoming_t offered;
    NetTcpHandlers_t handlers;
    TestSocket_t     child;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, 7001, PEER_ISN);
    Advance(fixture, SECOND);
    SendSyn(fixture, 7002, PEER_ISN);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &offered));
    // The first, WAITING then OFFERED, expires at 10 s after its SYN, the
    // second, WAITING, one second later.
    Advance(fixture, TEST_INCOMING - SECOND - 1);
    CHECK(Stats(fixture).IncomingExpired == 0);
    Advance(fixture, 1);
    CHECK(Stats(fixture).IncomingExpired == 1);
    InitSocket(fixture, &child);
    handlers = Handlers(&child);
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingOpen(fixture->Tcp, &offered.Ref, &handlers, fixture->Now));
    Advance(fixture, SECOND);
    CHECK(Stats(fixture).IncomingExpired == 2 && Stats(fixture).Sockets == 1);
    CHECK(Record(fixture, &listener.Ref)->IncomingCount == 0);
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &offered));
    CHECK(fixture->SentCount == 0);
    Stop(fixture);
}

static void
TestSynAckRetries(void)
{
    static const uint64_t times[] = { 1, 3, 7, 15, 31 };
    Fixture_t*   fixture = Start();
    TestSocket_t listener;
    TestSocket_t child;
    Connection_t connection;
    uint64_t     start;
    uint32_t     i;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    start = fixture->Now;
    for (i = 0; i < 5; i++) {
        Advance(fixture, start + times[i] * SECOND - fixture->Now);
        CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == (SYN | ACK));
        CHECK(ReadBe32(&fixture->Sent[0].Bytes[TCP_START + 4]) == connection.Iss);
        ClearSent(fixture);
    }
    Advance(fixture, start + 63 * SECOND - 1 - fixture->Now);
    CHECK(child.EventCount == 0);
    Advance(fixture, 1);
    CheckEvent(&child, 0, NET_TCP_EVENT_ABORTED, OS_ETIMEOUT);
    CHECK(State(fixture, &child) == NET_TCP_STATE_CLOSED);
    CHECK(Record(fixture, &listener.Ref)->IncomingCount == 0);
    Stop(fixture);
}

static void
TestRepeatedSynInSynReceived(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture = Start();
    TestSocket_t   listener;
    TestSocket_t   child;
    Connection_t   connection;
    Expected_t     expected;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    // The same SYN again: the SYN-ACK again, and no retry is counted.
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    expected = (Expected_t) {
        .SourcePort = LISTEN_PORT, .DestinationPort = PEER_PORT, .Sequence = connection.Iss,
        .Acknowledgment = PEER_ISN + 1, .Flags = SYN | ACK, .Window = SOCKET_SPACE, .Mss = OUR_MSS
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CHECK(Record(fixture, &child.Ref)->Retries == 0 && Stats(fixture).Retransmissions == 0);
    ClearSent(fixture);
    // Another SYN gets a challenge acknowledgment, and the connection stays.
    SendSyn(fixture, PEER_PORT, PEER_ISN + 1000);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == ACK);
    CHECK(ReadBe32(&fixture->Sent[0].Bytes[TCP_START + 8]) == PEER_ISN + 1);
    CHECK(State(fixture, &child) == NET_TCP_STATE_SYN_RECEIVED && Stats(fixture).ChallengeAcks == 1);
    Stop(fixture);

    // While the SYN-ACK waits for the link address, the same SYN adds no second
    // one.
    fixture = StartWith(&config, false);
    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    {
        NetTcpIncoming_t incoming;
        NetTcpHandlers_t handlers;

        CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
        InitSocket(fixture, &child);
        child.Ref = incoming.Ref;
        handlers = Handlers(&child);
        CHECK_OK(NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    }
    CHECK(Stats(fixture).SegmentsAccepted == 1);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    CHECK(Stats(fixture).SegmentsAccepted == 1);
    // Neither do acknowledgments. They wait for their deadline.
    connection = (Connection_t) { .LocalPort = LISTEN_PORT, .RemotePort = PEER_PORT };
    SendOn(fixture, &connection, PEER_ISN + 100000, 0, ACK);
    CHECK(Record(fixture, &child.Ref)->AckDeadline == fixture->Now + 40 * MILLISECOND);
    SendOn(fixture, &connection, PEER_ISN + 100000, 0, ACK);
    CHECK(Stats(fixture).SegmentsAccepted == 1 && Stats(fixture).Dropped[NET_TCP_DROP_SEQUENCE] == 2);
    Stop(fixture);
}

static void
TestDelayedAck(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    // Nothing in this stage asks for a delayed acknowledgment, so the record
    // is marked here the way received data will mark it.
    Established(fixture, &socket, &connection);
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_ACK_DELAYED);
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CHECK(fixture->SentCount == 0);
    CHECK(Record(fixture, &socket.Ref)->AckDeadline == fixture->Now + 40 * MILLISECOND);
    Advance(fixture, 40 * MILLISECOND - 1);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 1);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    // A record marked for both decides once, at once, and no delayed
    // acknowledgment follows.
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_ACK_DELAYED);
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_ACK_NOW);
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_ACK_DELAYED);
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    CHECK(Record(fixture, &socket.Ref)->AckDeadline == NET_TIME_NONE);
    // A second delayed mark keeps the first deadline.
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_ACK_DELAYED);
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    Advance(fixture, 30 * MILLISECOND);
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_ACK_DELAYED);
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    Advance(fixture, 10 * MILLISECOND);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    Stop(fixture);
}

static void
TestResetInSynReceived(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  listener;
    TestSocket_t  child;
    Connection_t  connection;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    SendOn(fixture, &connection, PEER_ISN + 1, 0, RST);
    CHECK(child.EventCount == 1);
    CheckEvent(&child, 0, NET_TCP_EVENT_ABORTED, OS_ECONNRESET);
    CHECK(State(fixture, &child) == NET_TCP_STATE_CLOSED && LastError(fixture, &child) == OS_ECONNRESET);
    CHECK(Record(fixture, &listener.Ref)->IncomingCount == 0 && fixture->SentCount == 0);
    Stop(fixture);
}

static void
TestBadAckInSynReceived(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t listener;
    TestSocket_t child;
    Connection_t connection;
    Expected_t   expected;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    // An ACK of ISS acknowledges nothing, one of ISS + 2 too much. Each gets
    // <SEQ=SEG.ACK><CTL=RST>.
    SendOn(fixture, &connection, PEER_ISN + 1, connection.Iss, ACK);
    SendOn(fixture, &connection, PEER_ISN + 1, connection.Iss + 2, ACK);
    CHECK(fixture->SentCount == 2);
    expected = (Expected_t) { .SourcePort = LISTEN_PORT, .DestinationPort = PEER_PORT, .Sequence = connection.Iss,
                              .Flags = RST };
    CheckSent(fixture, 0, &expected);
    expected.Sequence = connection.Iss + 2;
    CheckSent(fixture, 1, &expected);
    CHECK(State(fixture, &child) == NET_TCP_STATE_SYN_RECEIVED && child.EventCount == 0);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_ACKNOWLEDGMENT] == 2);
    Stop(fixture);
}

static void
TestListenerClose(void)
{
    NetTcpConfig_t   config = TestConfig();
    Fixture_t*       fixture;
    TestSocket_t     listener;
    TestSocket_t     child;
    TestSocket_t     next;
    Connection_t     connection;
    NetTcpIncoming_t offered;

    config.MaxBacklog = 3;
    fixture = StartWith(&config, true);
    Listen(fixture, &listener, 3);
    SendSyn(fixture, 7001, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, 7001, PEER_ISN, &connection);
    SendSyn(fixture, 7002, PEER_ISN);
    SendSyn(fixture, 7003, PEER_ISN);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &offered));
    CHECK(Stats(fixture).Sockets == 4);
    // The WAITING and OFFERED ones go with the listener. The opened one stays.
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &listener.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(Stats(fixture).Sockets == 1 && fixture->SentCount == 0);
    // A new listener reuses a slot. The handshake of the old connection ends
    // without touching its count.
    Listen(fixture, &next, TEST_BACKLOG);
    SendOn(fixture, &connection, PEER_ISN + 1, connection.OurNext, ACK);
    CHECK(State(fixture, &child) == NET_TCP_STATE_ESTABLISHED);
    CHECK(Record(fixture, &next.Ref)->IncomingCount == 0);
    // The SYN of a dropped one reaches the new listener on the same port.
    SendSyn(fixture, 7002, PEER_ISN);
    CHECK(next.EventCount == 1);
    Stop(fixture);
}

static void
TestListenerSegments(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  listener;
    PeerSegment_t segment = {
        .SourcePort = PEER_PORT, .DestinationPort = LISTEN_PORT, .Sequence = 5, .Acknowledgment = 0x1234,
        .Window = PEER_WINDOW
    };
    Expected_t    expected = { .SourcePort = LISTEN_PORT, .DestinationPort = PEER_PORT, .Sequence = 0x1234,
                               .Flags = RST };

    Listen(fixture, &listener, TEST_BACKLOG);
    segment.Flags = RST;
    Send(fixture, &segment);
    // A reset is ignored first, also with SYN.
    segment.Flags = RST | SYN;
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 0 && listener.EventCount == 0);
    segment.Flags = ACK;
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    segment.Flags = FIN;
    Send(fixture, &segment);
    // A SYN with ACK is an ACK first.
    segment.Flags = SYN | ACK;
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_LISTEN] == 5 && listener.EventCount == 0);
    Stop(fixture);
}

/**
 * Resets and the checks of RFC 9293 section 3.10.7.4 and RFC 5961.
 */

static void
TestClosedPort(void)
{
    Fixture_t*    fixture = Start();
    PeerSegment_t segment = {
        .SourcePort = PEER_PORT, .DestinationPort = 9, .Sequence = 100, .Acknowledgment = 0x55667788,
        .Window = PEER_WINDOW
    };
    Expected_t    expected = { .SourcePort = 9, .DestinationPort = PEER_PORT };

    // A SYN: <SEQ=0><ACK=SEG.SEQ+SEG.LEN><CTL=RST,ACK>.
    segment.Flags = SYN;
    Send(fixture, &segment);
    expected.Acknowledgment = 101;
    expected.Flags = RST | ACK;
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    // SEG.LEN counts the text, SYN and FIN.
    segment.Flags = SYN | FIN;
    segment.TextLength = 4;
    Send(fixture, &segment);
    expected.Acknowledgment = 106;
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    // With ACK: <SEQ=SEG.ACK><CTL=RST>.
    Advance(fixture, SECOND);
    segment.Flags = ACK;
    segment.TextLength = 0;
    Send(fixture, &segment);
    expected = (Expected_t) { .SourcePort = 9, .DestinationPort = PEER_PORT, .Sequence = 0x55667788, .Flags = RST };
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    // A reset is never answered.
    segment.Flags = RST;
    Send(fixture, &segment);
    segment.Flags = RST | ACK;
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 0);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_NO_SOCKET] == 5 && Stats(fixture).ResetsSent == 3);
    Stop(fixture);
}

static void
TestSequenceCheck(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    PeerSegment_t segment;

    Established(fixture, &socket, &connection);
    // Length 0 inside the window is acceptable: an ACK, nothing sent.
    SendOn(fixture, &connection, connection.PeerNext + SOCKET_SPACE - 1, connection.OurNext, ACK);
    CHECK(fixture->SentCount == 0 && Stats(fixture).Dropped[NET_TCP_DROP_SEQUENCE] == 0);
    // Length 0 at the right edge or before RCV.NXT is not: an ACK answers.
    SendOn(fixture, &connection, connection.PeerNext + SOCKET_SPACE, connection.OurNext, ACK);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    SendOn(fixture, &connection, connection.PeerNext - 1, connection.OurNext, ACK);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    // Text whose last byte is in the window is acceptable. The new byte is
    // taken and the bytes before RCV.NXT are cut off.
    segment = On(&connection, connection.PeerNext - 3, connection.OurNext, ACK);
    segment.TextLength = 4;
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 0 && socket.Committed == 1 && Stats(fixture).BytesTrimmed == 3);
    connection.PeerNext++;
    Advance(fixture, 40 * MILLISECOND);
    CheckAck(fixture, &connection, SOCKET_SPACE - 1);
    ClearSent(fixture);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_SEQUENCE] == 2 && Stats(fixture).TextNotTaken == 0);
    // Text whose last byte is before the window is not.
    segment.Sequence = connection.PeerNext - 5;
    Send(fixture, &segment);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_SEQUENCE] == 3);
    ClearSent(fixture);
    // A reset outside the window is dropped without an answer. The right
    // edge stayed where it was.
    SendOn(fixture, &connection, connection.PeerNext + SOCKET_SPACE - 1, 0, RST);
    CHECK(fixture->SentCount == 0 && Stats(fixture).Dropped[NET_TCP_DROP_SEQUENCE] == 4);

    // A zero window: only length 0 at RCV.NXT is acceptable.
    FillWindow(fixture, &socket, &connection);
    SendOn(fixture, &connection, connection.PeerNext - 1, connection.OurNext, ACK);
    CheckAck(fixture, &connection, 0);
    ClearSent(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, ACK);
    CHECK(fixture->SentCount == 0);
    SendOn(fixture, &connection, connection.PeerNext + 1, connection.OurNext, ACK);
    CheckAck(fixture, &connection, 0);
    ClearSent(fixture);
    segment = On(&connection, connection.PeerNext, connection.OurNext, ACK);
    segment.TextLength = 1;
    Send(fixture, &segment);
    CheckAck(fixture, &connection, 0);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_SEQUENCE] == 7);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
    Stop(fixture);
}

static void
TestResetRules(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    // Inside the window but not at RCV.NXT: a challenge acknowledgment.
    SendOn(fixture, &connection, connection.PeerNext + 1, 0, RST);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(Stats(fixture).ChallengeAcks == 1 && Stats(fixture).Dropped[NET_TCP_DROP_CHALLENGED] == 1);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
    ClearSent(fixture);
    // Exactly at RCV.NXT: the connection is reset.
    SendOn(fixture, &connection, connection.PeerNext, 0, RST);
    CHECK(fixture->SentCount == 0);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ECONNRESET);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && LastError(fixture, &socket) == OS_ECONNRESET);
    CHECK(Stats(fixture).ResetsReceived == 1);
    // The port entry is gone: a segment of the peer now gets a reset, and
    // another socket can bind the port.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, ACK);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == RST);
    {
        TestSocket_t other;
        NetAddress_t ours = V4(g_ourAddress);

        OpenSocket(fixture, &other);
        CHECK_OK(NetTcpSocketBind(fixture->Tcp, &other.Ref, &ours, connection.LocalPort));
    }
    Stop(fixture);
}

static void
TestSynChallenge(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    // A SYN in the window and one far outside it both get a challenge
    // acknowledgment (RFC 5961 section 4.2).
    SendOn(fixture, &connection, connection.PeerNext, 0, SYN);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    SendOn(fixture, &connection, connection.PeerNext + 100000, 0, SYN);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(Stats(fixture).ChallengeAcks == 2 && Stats(fixture).Dropped[NET_TCP_DROP_CHALLENGED] == 2);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED && socket.EventCount == 1);
    Stop(fixture);
}

static void
TestAckRules(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    NetTcpRecord_t* record;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    // Beyond SND.NXT: challenge acknowledgment, dropped.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, ACK);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    // Further back than SND.UNA - MAX.SND.WND: the same.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext - PEER_WINDOW - 1, ACK);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_ACKNOWLEDGMENT] == 2 && Stats(fixture).ChallengeAcks == 2);
    // Exactly at that edge, an old acknowledgment is taken and ignored.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext - PEER_WINDOW, ACK);
    CHECK(fixture->SentCount == 0 && Stats(fixture).Accepted == 2);
    CHECK(record->SendUnacknowledged == connection.OurNext);
    // The window is taken from a newer segment only.
    {
        PeerSegment_t segment = On(&connection, connection.PeerNext, connection.OurNext, ACK);
        segment.Window = 777;
        Send(fixture, &segment);
        CHECK(record->SendWindow == 777);
        // An old acknowledgment does not change it.
        segment = On(&connection, connection.PeerNext, connection.OurNext - 1, ACK);
        segment.Window = 888;
        Send(fixture, &segment);
        CHECK(record->SendWindow == 777);
        // A segment further ahead updates it, and one behind it then does not
        // (SND.WL1 < SEG.SEQ).
        segment = On(&connection, connection.PeerNext + 5, connection.OurNext, ACK);
        segment.Window = 999;
        Send(fixture, &segment);
        CHECK(record->SendWindow == 999 && record->SendWindowSequence == connection.PeerNext + 5);
        segment = On(&connection, connection.PeerNext, connection.OurNext, ACK);
        segment.Window = 111;
        Send(fixture, &segment);
        CHECK(record->SendWindow == 999);
        // An acknowledgment before SND.UNA does not either, even from a newer
        // segment.
        segment = On(&connection, connection.PeerNext + 9, connection.OurNext - 1, ACK);
        segment.Window = 222;
        Send(fixture, &segment);
        CHECK(record->SendWindow == 999);
    }
    Stop(fixture);
}

static void
TestNoAckFlag(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    SendOn(fixture, &connection, connection.PeerNext, 0, FIN);
    CHECK(fixture->SentCount == 0 && State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_NO_ACK] == 1);
    Stop(fixture);
}

/**
 * Closing.
 */

static void
TestPeerFin(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, FIN | ACK);
    connection.PeerNext++;
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT);
    CheckEvent(&socket, 1, NET_TCP_EVENT_PEER_CLOSED, OS_EOK);
    ClearSent(fixture);
    // The same FIN again is before RCV.NXT: an acknowledgment, no event.
    SendOn(fixture, &connection, connection.PeerNext - 1, connection.OurNext, FIN | ACK);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(socket.EventCount == 2 && State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT);
    Stop(fixture);
}

static void
TestShutdown(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    TestSocket_t listener;
    TestSocket_t child;
    Connection_t connection;
    Expected_t   expected;

    // CLOSED, LISTEN and SYN-SENT have no connection.
    OpenSocket(fixture, &socket);
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketShutdown(fixture->Tcp, NULL, fixture->Now));
    Listen(fixture, &listener, TEST_BACKLOG);
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketShutdown(fixture->Tcp, &listener.Ref, fixture->Now));
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    ActiveOpen(fixture, &socket, &connection);
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    CompleteActive(fixture, &socket, &connection);

    // ESTABLISHED: the FIN, FIN-WAIT-1. A second shutdown sends nothing.
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    expected = (Expected_t) {
        .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.OurNext,
        .Acknowledgment = connection.PeerNext, .Flags = FIN | ACK, .Window = SOCKET_SPACE
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_1);
    ClearSent(fixture);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 0 && State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_1);

    // SYN-RECEIVED keeps the FIN until the handshake ends.
    SendSyn(fixture, 7100, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, 7100, PEER_ISN, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &child.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 0 && State(fixture, &child) == NET_TCP_STATE_SYN_RECEIVED);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, ACK);
    expected = (Expected_t) {
        .SourcePort = LISTEN_PORT, .DestinationPort = 7100, .Sequence = connection.OurNext,
        .Acknowledgment = connection.PeerNext, .Flags = FIN | ACK, .Window = SOCKET_SPACE
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CHECK(State(fixture, &child) == NET_TCP_STATE_FIN_WAIT_1);
    CheckEvent(&child, 0, NET_TCP_EVENT_ACCEPTABLE, OS_EOK);
    Stop(fixture);
}

static void
TestShutdownInCloseWait(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    Expected_t   expected;

    Established(fixture, &socket, &connection);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, FIN | ACK);
    connection.PeerNext++;
    ClearSent(fixture);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    expected = (Expected_t) {
        .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.OurNext,
        .Acknowledgment = connection.PeerNext, .Flags = FIN | ACK, .Window = SOCKET_SPACE
    };
    CheckSent(fixture, 0, &expected);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_LAST_ACK);
    ClearSent(fixture);
    // An ACK that does not cover the FIN changes nothing.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, ACK);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_LAST_ACK);
    // The ACK of the FIN: CLOSED. The socket hears nothing and keeps OS_EOK.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, ACK);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && LastError(fixture, &socket) == OS_EOK);
    CHECK(socket.EventCount == 2 && fixture->SentCount == 0);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(Stats(fixture).Sockets == 0);
    Stop(fixture);
}

static void
TestActiveClose(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, ACK);
    connection.OurNext++;
    CHECK(fixture->SentCount == 0 && State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_2);
    // FIN-WAIT-2 with its socket has no limit.
    CHECK(Record(fixture, &socket.Ref)->LifeDeadline == NET_TIME_NONE);
    Advance(fixture, 10 * TEST_FIN_WAIT_2);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_2);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, FIN | ACK);
    connection.PeerNext++;
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_TIME_WAIT);
    CheckEvent(&socket, 1, NET_TCP_EVENT_PEER_CLOSED, OS_EOK);
    ClearSent(fixture);
    // TIME-WAIT ends after its time, and the socket reads CLOSED.
    Advance(fixture, TEST_TIME_WAIT - 1);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_TIME_WAIT);
    Advance(fixture, 1);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && socket.EventCount == 2);
    Stop(fixture);
}

static void
TestFinAckTogether(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    // The FIN of the peer acknowledges ours: TIME-WAIT at once.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, FIN | ACK);
    connection.OurNext++;
    connection.PeerNext++;
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_TIME_WAIT);
    Stop(fixture);
}

static void
TestSimultaneousClose(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    // The FIN of the peer does not cover ours: CLOSING.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, FIN | ACK);
    connection.PeerNext++;
    connection.OurNext++;
    {
        Expected_t expected = {
            .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.OurNext,
            .Acknowledgment = connection.PeerNext, .Flags = ACK, .Window = SOCKET_SPACE
        };
        CHECK(fixture->SentCount == 1);
        CheckSent(fixture, 0, &expected);
    }
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSING);
    CheckEvent(&socket, 1, NET_TCP_EVENT_PEER_CLOSED, OS_EOK);
    ClearSent(fixture);
    // An ACK that does not cover the FIN is ignored.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext - 1, ACK);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSING);
    // The ACK of our FIN: TIME-WAIT.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, ACK);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_TIME_WAIT && fixture->SentCount == 0);
    Stop(fixture);
}

static void
TestTimeWait(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint64_t     entered;

    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, FIN | ACK);
    connection.OurNext++;
    connection.PeerNext++;
    ClearSent(fixture);
    entered = fixture->Now;
    // The FIN again, half way through: acknowledged, and TIME-WAIT starts
    // again.
    Advance(fixture, TEST_TIME_WAIT / 2);
    SendOn(fixture, &connection, connection.PeerNext - 1, connection.OurNext, FIN | ACK);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    Advance(fixture, entered + TEST_TIME_WAIT - fixture->Now);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_TIME_WAIT);
    Advance(fixture, TEST_TIME_WAIT / 2);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED);
    Stop(fixture);

    // A SYN in TIME-WAIT gets a challenge acknowledgment, and a reset at
    // RCV.NXT closes the record.
    fixture = Start();
    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, FIN | ACK);
    connection.OurNext++;
    connection.PeerNext++;
    ClearSent(fixture);
    SendOn(fixture, &connection, connection.PeerNext + 10, 0, SYN);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(Stats(fixture).ChallengeAcks == 1 && State(fixture, &socket) == NET_TCP_STATE_TIME_WAIT);
    ClearSent(fixture);
    SendOn(fixture, &connection, connection.PeerNext, 0, RST);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && LastError(fixture, &socket) == OS_EOK);
    CHECK(socket.EventCount == 2 && fixture->SentCount == 0);
    Stop(fixture);
}

static void
TestCloseOrderly(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    Expected_t    expected;
    NetTcpSocketRef_t ref;

    Established(fixture, &socket, &connection);
    ref = socket.Ref;
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketClose(fixture->Tcp, &ref, (enum NetTcpCloseMode)7, fixture->Now));
    CHECK_STATUS(OS_EINPROGRESS, NetTcpSocketClose(fixture->Tcp, &ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    expected = (Expected_t) {
        .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.OurNext,
        .Acknowledgment = connection.PeerNext, .Flags = FIN | ACK, .Window = SOCKET_SPACE
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    // The reference is stale at once, and the record lives on.
    CHECK_STATUS(OS_ENOENT, NetTcpSocketClose(fixture->Tcp, &ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    CHECK(Stats(fixture).Sockets == 1);
    // The ACK of the FIN: RELEASED, then FIN-WAIT-2 alone.
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, ACK);
    CHECK(socket.EventCount == 2);
    CheckEvent(&socket, 1, NET_TCP_EVENT_RELEASED, OS_EOK);
    CHECK(Record(fixture, &ref)->SocketState == NET_TCP_SOCKET_DETACHED);
    CHECK(Record(fixture, &ref)->State == NET_TCP_STATE_FIN_WAIT_2);
    // FIN-WAIT-2 without a socket ends silently after its limit.
    Advance(fixture, TEST_FIN_WAIT_2 - 1);
    CHECK(Stats(fixture).Sockets == 1);
    Advance(fixture, 1);
    CHECK(Stats(fixture).Sockets == 0 && fixture->SentCount == 0 && socket.EventCount == 2);
    CHECK(socket.DataCalls == 0);
    Stop(fixture);
}

static void
TestCloseInCloseWait(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;

    Established(fixture, &socket, &connection);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, FIN | ACK);
    connection.PeerNext++;
    ClearSent(fixture);
    CHECK_STATUS(OS_EINPROGRESS, NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY,
                                                   fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == (FIN | ACK));
    ClearSent(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, ACK);
    CheckEvent(&socket, 2, NET_TCP_EVENT_RELEASED, OS_EOK);
    CHECK(Stats(fixture).Sockets == 0);
    Stop(fixture);
}

static void
TestCloseLate(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    // In FIN-WAIT-2 the close needs nothing more: OS_EOK, and the record
    // lives on with the limit of a record without a socket.
    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, ACK);
    ClearSent(fixture);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(Stats(fixture).Sockets == 1 && socket.EventCount == 1);
    Advance(fixture, TEST_FIN_WAIT_2);
    CHECK(Stats(fixture).Sockets == 0 && fixture->SentCount == 0);
    Stop(fixture);

    // In TIME-WAIT as well, and TIME-WAIT keeps its time.
    fixture = Start();
    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, FIN | ACK);
    ClearSent(fixture);
    Advance(fixture, SECOND);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(Stats(fixture).Sockets == 1);
    Advance(fixture, TEST_TIME_WAIT - SECOND);
    CHECK(Stats(fixture).Sockets == 0 && socket.EventCount == 2);
    Stop(fixture);
}

static void
TestCloseAfterAbort(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    SendOn(fixture, &connection, connection.PeerNext, 0, RST);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(Stats(fixture).Sockets == 0 && fixture->SentCount == 0 && socket.EventCount == 2);
    Stop(fixture);
}

static void
TestCloseReset(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture;
    TestSocket_t   socket;
    Connection_t   connection;
    Expected_t     expected;
    uint32_t       i;

    // The reset of a close is not limited by the bucket.
    config.ReplyBurst = 1;
    fixture = StartWith(&config, true);
    for (i = 0; i < 2; i++) {
        Established(fixture, &socket, &connection);
        CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_RESET, fixture->Now));
        expected = (Expected_t) {
            .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.OurNext,
            .Flags = RST
        };
        CHECK(fixture->SentCount == 1);
        CheckSent(fixture, 0, &expected);
        CHECK(Stats(fixture).Sockets == 0 && socket.EventCount == 1);
        ClearSent(fixture);
    }
    CHECK(Stats(fixture).ResetsSent == 2 && Stats(fixture).RepliesLimited == 0);
    Stop(fixture);
}

static void
TestFinRetransmissions(void)
{
    NetTcpConfig_t    config = TestConfig();
    NetTcpSocketRef_t ref;
    Fixture_t*     fixture;
    TestSocket_t   socket;
    Connection_t   connection;
    uint64_t       start;

    // A short longest time, to see the cap.
    config.RetransmitMaxNanoseconds = 3 * SECOND;
    fixture = StartWith(&config, true);
    ActiveOpen(fixture, &socket, &connection);
    CompleteActive(fixture, &socket, &connection);
    // No round trip was measured (the SYN-ACK came at once), so the time is
    // the sample of zero: the shortest time, 200 ms.
    CHECK(Record(fixture, &socket.Ref)->RetransmitTimeout == 200 * MILLISECOND);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    start = fixture->Now;
    // 200 ms, then 400 ms, then 800 ms: three retries, then the give-up
    // after the next time, 1.6 s.
    Advance(fixture, 200 * MILLISECOND - 1);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 1);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == (FIN | ACK));
    CHECK(ReadBe32(&fixture->Sent[0].Bytes[TCP_START + 4]) == connection.OurNext);
    ClearSent(fixture);
    Advance(fixture, start + 600 * MILLISECOND - fixture->Now);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    Advance(fixture, start + 1400 * MILLISECOND - fixture->Now);
    CHECK(fixture->SentCount == 1 && socket.EventCount == 1);
    ClearSent(fixture);
    Advance(fixture, start + 3000 * MILLISECOND - 1 - fixture->Now);
    CHECK(socket.EventCount == 1);
    Advance(fixture, 1);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ETIMEOUT);
    CHECK(fixture->SentCount == 0 && Stats(fixture).RetriesExhausted == 1);
    Stop(fixture);

    // The cap: with more retries the time stops at the longest one.
    config.DataRetries = 6;
    fixture = StartWith(&config, true);
    Established(fixture, &socket, &connection);
    ref = socket.Ref;
    CHECK_STATUS(OS_EINPROGRESS, NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY,
                                                   fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    RunFor(fixture, 4 * SECOND);
    CHECK(Record(fixture, &ref)->RetransmitTimeout == 3 * SECOND);
    // A CLOSING socket that gives up gets RELEASED with the error.
    RunFor(fixture, 20 * SECOND);
    CheckEvent(&socket, 1, NET_TCP_EVENT_RELEASED, OS_ETIMEOUT);
    CHECK(Stats(fixture).Sockets == 0);
    Stop(fixture);
}

static void
TestRoundTrip(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    ActiveOpen(fixture, &socket, &connection);
    fixture->Now += 400 * MILLISECOND;
    CompleteActive(fixture, &socket, &connection);
    // SRTT 400 ms, RTTVAR 200 ms: RTO 1.2 s.
    CHECK(Record(fixture, &socket.Ref)->RetransmitTimeout == 1200 * MILLISECOND);
    // The FIN gives a second sample of 100 ms: RTTVAR = 3/4 * 200 + 1/4 * 300
    // = 225 ms, SRTT = 7/8 * 400 + 1/8 * 100 = 362.5 ms, RTO = 1.2625 s.
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    fixture->Now += 100 * MILLISECOND;
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, ACK);
    CHECK(Record(fixture, &socket.Ref)->RoundTripVariance == 225 * MILLISECOND);
    CHECK(Record(fixture, &socket.Ref)->RoundTrip == 362500 * 1000ULL);
    CHECK(Record(fixture, &socket.Ref)->RetransmitTimeout == 1262500 * 1000ULL);
    Stop(fixture);

    // A long round trip is held at the longest time: 50 s + 4 * 25 s = 150 s,
    // kept to 120 s.
    {
        NetTcpConfig_t config = TestConfig();

        config.RetransmitFirstNanoseconds = 120 * SECOND;
        fixture = StartWith(&config, true);
        ActiveOpen(fixture, &socket, &connection);
        fixture->Now += 50 * SECOND;
        CompleteActive(fixture, &socket, &connection);
        CHECK(Record(fixture, &socket.Ref)->RetransmitTimeout == 120 * SECOND);
        Stop(fixture);
    }
}

static void
TestBrokenReceiveBuffer(void)
{
    Fixture_t*       fixture = Start();
    TestSocket_t     socket;
    TestSocket_t     listener;
    TestSocket_t     child;
    Connection_t     connection;
    NetTcpIncoming_t incoming;
    NetTcpHandlers_t handlers;
    Expected_t       expected;

    // An acknowledgment needs the window. A broken buffer resets the
    // connection with its error.
    Established(fixture, &socket, &connection);
    socket.SpaceStatus = OS_ELINKINVAL;
    SendOn(fixture, &connection, connection.PeerNext + 1, 0, RST);
    expected = (Expected_t) {
        .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.OurNext,
        .Flags = RST
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ELINKINVAL);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && LastError(fixture, &socket) == OS_ELINKINVAL);
    ClearSent(fixture);

    // An incoming connection whose buffer is broken is dropped.
    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, 7200, PEER_ISN);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    InitSocket(fixture, &child);
    child.SpaceStatus = OS_ELINKINVAL;
    handlers = Handlers(&child);
    CHECK_STATUS(OS_ELINKINVAL, NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    CHECK(fixture->SentCount == 0 && Record(fixture, &listener.Ref)->IncomingCount == 0);
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    Stop(fixture);
}

/**
 * Limits and numbers.
 */

static void
TestRateLimiter(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    PeerSegment_t segment = {
        .SourcePort = PEER_PORT, .DestinationPort = 9, .Sequence = 1, .Flags = SYN, .Window = PEER_WINDOW
    };
    uint32_t      i;

    // The bucket starts full with three tokens.
    for (i = 0; i < 4; i++) {
        Send(fixture, &segment);
    }
    CHECK(fixture->SentCount == 3 && Stats(fixture).RepliesLimited == 1);
    ClearSent(fixture);
    // One token comes every 100 ms.
    Advance(fixture, 100 * MILLISECOND - 1);
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 1);
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    // Challenge acknowledgments share the bucket.
    Advance(fixture, 10 * SECOND);
    Established(fixture, &socket, &connection);
    for (i = 0; i < 4; i++) {
        SendOn(fixture, &connection, connection.PeerNext + 1, 0, RST);
    }
    CHECK(Stats(fixture).ChallengeAcks == 3 && fixture->SentCount == 3);
    ClearSent(fixture);
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 0 && Stats(fixture).RepliesLimited == 4);
    Stop(fixture);
}

static void
TestFirstSequence(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t first;
    TestSocket_t second;
    TestSocket_t third;
    Connection_t a;
    Connection_t b;
    Connection_t c;

    // ActiveOpen checks each against the formula. Two tuples differ, and the
    // same tuple advances with the 4 microsecond clock.
    ActiveOpen(fixture, &first, &a);
    fixture->Random = 1;
    ActiveOpen(fixture, &second, &b);
    CHECK(a.LocalPort != b.LocalPort && a.Iss != b.Iss);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &first.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    fixture->Now += 4000 * 1000;
    fixture->Random = 0;
    ActiveOpen(fixture, &third, &c);
    CHECK(c.LocalPort == a.LocalPort && c.Iss == a.Iss + 1000);
    Stop(fixture);

    // Another key gives other numbers.
    fixture = calloc(1, sizeof(Fixture_t));
    {
        NetTcpConfig_t config = TestConfig();
        CreateStack(fixture);
        fixture->Random = 0x0A0B0C0D;
        {
            NetModuleServices_t services;
            static const NetArpConfig_t arpConfig = {
                .MaxNeighbors = 4, .MaxRequests = 2, .RetryNanoseconds = SECOND,
                .ReachableNanoseconds = 600 * SECOND, .UnreachableNanoseconds = 3 * SECOND
            };
            NetCoreGetServices(fixture->Core, &services);
            CHECK_OK(NetArpAdd(&services, &arpConfig, &fixture->Arp));
            CHECK_OK(NetIpv4Add(&services, &fixture->Ipv4));
            CHECK_OK(NetTcpAdd(&services, fixture->Ipv4, &config, &fixture->Tcp));
        }
        AttachAdapter(fixture);
        LearnPeer(fixture);
        fixture->Random = 0x0A0B0C0D & 3;
        {
            NetAddress_t peer = V4(g_peerAddress);
            uint8_t      key[16];
            uint32_t     value = 0x0A0B0C0D;
            uint32_t     i;
            uint8_t      data[12];
            uint32_t     expected;

            OpenSocket(fixture, &first);
            CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &first.Ref, &peer, PEER_PORT, fixture->Now));
            for (i = 0; i < 16; i += 4) {
                memcpy(&key[i], &value, 4);
            }
            memcpy(&data[0], g_ourAddress, 4);
            memcpy(&data[4], g_peerAddress, 4);
            WriteBe16(&data[8], (uint16_t)(EPHEMERAL_FIRST + (0x0A0B0C0D & 3)));
            WriteBe16(&data[10], PEER_PORT);
            expected = (uint32_t)(fixture->Now / 4000) + (uint32_t)siphash_64(data, sizeof(data), key);
            CHECK(ReadBe32(&fixture->Sent[0].Bytes[TCP_START + 4]) == expected);
            CHECK(expected != ExpectedIss(fixture, KEY_RANDOM, (uint16_t)(EPHEMERAL_FIRST + 1), g_peerAddress,
                                          PEER_PORT, fixture->Now));
        }
    }
    Stop(fixture);
}

static void
TestOptions(void)
{
    static const uint8_t nopAndMss[] = { 1, 1, 2, 4, 0x01, 0x00, 0, 0 };
    static const uint8_t unknownThenMss[] = { 8, 10, 0, 0, 0, 0, 0, 0, 0, 0, 2, 4, 0x02, 0x00, 0, 0 };
    static const uint8_t zeroLength[] = { 2, 4, 0x01, 0x10, 30, 0, 2, 4 };
    static const uint8_t oneLength[] = { 30, 1, 2, 4, 0x01, 0x00, 0, 0 };
    static const uint8_t pastEnd[] = { 2, 4, 0x01, 0x20, 30, 9, 0, 0 };
    static const uint8_t mssBadLength[] = { 2, 6, 0x01, 0x00, 0, 0, 0, 0 };
    static const uint8_t endFirst[] = { 0, 0, 0, 0, 2, 4, 0x01, 0x00 };
    // The kind of the last option is the last byte of the longest header.
    static const uint8_t noLength[40] = {
        2, 4, 0x01, 0x30, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
        1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 30
    };
    static const struct {
        const uint8_t* Options;
        uint32_t       Length;
        uint16_t       Mss;
        uint64_t       Bad;
    } cases[] = {
        { nopAndMss, sizeof(nopAndMss), 0x100, 0 },
        { unknownThenMss, sizeof(unknownThenMss), 0x200, 0 },
        { zeroLength, sizeof(zeroLength), 0x110, 1 },
        { oneLength, sizeof(oneLength), 536, 1 },
        { pastEnd, sizeof(pastEnd), 0x120, 1 },
        { mssBadLength, sizeof(mssBadLength), 536, 0 },
        { endFirst, sizeof(endFirst), 536, 0 },
        { noLength, sizeof(noLength), 0x130, 1 }
    };
    uint32_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Fixture_t*    fixture = Start();
        TestSocket_t  socket;
        Connection_t  connection;
        PeerSegment_t segment;

        ActiveOpen(fixture, &socket, &connection);
        segment = On(&connection, PEER_ISN, connection.Iss + 1, SYN | ACK);
        segment.Options = cases[i].Options;
        segment.OptionLength = cases[i].Length;
        Send(fixture, &segment);
        // The segment is processed whatever its options are.
        CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
        CHECK(Record(fixture, &socket.Ref)->SendMss == cases[i].Mss);
        CHECK(Stats(fixture).BadOptions == cases[i].Bad);
        Stop(fixture);
    }

    // An MSS option outside a SYN is ignored.
    {
        Fixture_t*    fixture = Start();
        TestSocket_t  socket;
        Connection_t  connection;
        PeerSegment_t segment;

        Established(fixture, &socket, &connection);
        segment = On(&connection, connection.PeerNext, connection.OurNext, ACK);
        segment.Mss = 100;
        Send(fixture, &segment);
        CHECK(Record(fixture, &socket.Ref)->SendMss == PEER_MSS);
        Stop(fixture);
    }
}

static void
TestLengthDrops(void)
{
    Fixture_t*    fixture = Start();
    uint8_t       frame[MAX_FRAME];
    uint32_t      length;
    PeerSegment_t segment = {
        .SourcePort = PEER_PORT, .DestinationPort = 9, .Sequence = 1, .Flags = SYN, .Window = PEER_WINDOW
    };
    uint8_t*      ip = &frame[ETHERNET_SIZE];

    // A data offset below 5 words.
    length = MakeFrame(frame, &segment);
    frame[TCP_START + 12] = 0x40;
    Offer(fixture, frame, length);
    // A data offset beyond the segment.
    length = MakeFrame(frame, &segment);
    frame[TCP_START + 12] = 0x60;
    Offer(fixture, frame, length);
    // Shorter than the header: an IPv4 payload of 19 bytes.
    length = MakeFrame(frame, &segment);
    WriteBe16(&ip[2], IPV4_SIZE + 19);
    WriteBe16(&ip[10], 0);
    WriteBe16(&ip[10], Checksum(ip, IPV4_SIZE));
    Offer(fixture, frame, length);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_LENGTH] == 3 && fixture->SentCount == 0);
    Stop(fixture);
}

static void
TestChecksum(void)
{
    Fixture_t*    fixture = Start();
    uint8_t       frame[MAX_FRAME];
    uint32_t      length;
    uint16_t      sum;
    PeerSegment_t segment = {
        .SourcePort = PEER_PORT, .DestinationPort = 9, .Sequence = 1, .Flags = SYN, .Window = PEER_WINDOW
    };

    length = MakeFrame(frame, &segment);
    frame[TCP_START + 17] ^= 1;
    Offer(fixture, frame, length);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_CHECKSUM] == 1 && fixture->SentCount == 0);
    // The device verified it, so a wrong checksum is not checked again.
    Queue(fixture, frame, length, CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_VERIFIED, 0);
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    // The sum of the adapter over everything after the Ethernet header.
    length = MakeFrame(frame, &segment);
    sum = (uint16_t)AddWords(0, &frame[ETHERNET_SIZE], length - ETHERNET_SIZE);
    Queue(fixture, frame, length, CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE, sum);
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    Queue(fixture, frame, length, CTT_NETADAPTER_COMPLETION_FLAG_RX_CHECKSUM_COMPLETE, (uint16_t)(sum + 1));
    Drain(fixture);
    CHECK(fixture->SentCount == 1 && Stats(fixture).Dropped[NET_TCP_DROP_CHECKSUM] == 2);
    Stop(fixture);
}

static void
TestBroadcast(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  listener;
    uint8_t       frame[MAX_FRAME];
    uint32_t      length;
    PeerSegment_t segment = {
        .SourcePort = PEER_PORT, .DestinationPort = LISTEN_PORT, .Sequence = 1, .Flags = SYN,
        .Window = PEER_WINDOW
    };

    Listen(fixture, &listener, TEST_BACKLOG);
    segment.Destination = g_broadcastAddress;
    length = MakeFrame(frame, &segment);
    memcpy(&frame[0], g_broadcastLink, 6);
    Offer(fixture, frame, length);
    segment.Destination = g_directedAddress;
    length = MakeFrame(frame, &segment);
    memcpy(&frame[0], g_broadcastLink, 6);
    Offer(fixture, frame, length);
    // To a closed port as well: no reset.
    segment.DestinationPort = 9;
    length = MakeFrame(frame, &segment);
    memcpy(&frame[0], g_broadcastLink, 6);
    Offer(fixture, frame, length);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_BROADCAST] == 3);
    CHECK(fixture->SentCount == 0 && listener.EventCount == 0);
    Stop(fixture);
}

static void
TestSequenceWrap(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    uint32_t      hash;

    // The clock is set so the first sequence number is 0xFFFFFFFF, and the
    // peer starts at 0xFFFFFFFE. Both sides then cross the wrap.
    hash = ExpectedIss(fixture, KEY_RANDOM, EPHEMERAL_FIRST, g_peerAddress, PEER_PORT, 0);
    fixture->Now = ((uint64_t)(0xFFFFFFFFU - hash) + 0x100000000ULL * 1000) * 4000;
    // The neighbor entry aged meanwhile, so the peer is learned again.
    Drain(fixture);
    ClearSent(fixture);
    LearnPeer(fixture);
    ActiveOpen(fixture, &socket, &connection);
    CHECK(connection.Iss == 0xFFFFFFFFU && connection.OurNext == 0);
    {
        PeerSegment_t segment = On(&connection, 0xFFFFFFFEU, 0, SYN | ACK);
        Send(fixture, &segment);
    }
    connection.PeerNext = 0xFFFFFFFFU;
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
    ClearSent(fixture);
    // The FIN of the peer at 0xFFFFFFFF, ours at 0.
    SendOn(fixture, &connection, 0xFFFFFFFFU, 0, FIN | ACK);
    connection.PeerNext = 0;
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    // Inside the window across the wrap, a reset that is not at RCV.NXT is
    // challenged.
    SendOn(fixture, &connection, 5, 0, RST);
    CHECK(Stats(fixture).ChallengeAcks == 1);
    ClearSent(fixture);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    SendOn(fixture, &connection, 0, 1, ACK);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED);
    Stop(fixture);
}

static void
TestSequenceFunctions(void)
{
    CHECK(NetTcpSequenceIsBefore(0xFFFFFFFFU, 0));
    CHECK(!NetTcpSequenceIsBefore(0, 0xFFFFFFFFU));
    CHECK(!NetTcpSequenceIsBefore(5, 5) && NetTcpSequenceIsBeforeOrAt(5, 5));
    CHECK(NetTcpSequenceIsAfter(1, 0xFFFFFFF0U) && !NetTcpSequenceIsAfter(5, 5));
    CHECK(NetTcpSequenceIsAtOrAfter(5, 5) && !NetTcpSequenceIsAtOrAfter(0xFFFFFFF0U, 1));
    CHECK(NetTcpSequenceIsInside(2, 0xFFFFFFFEU, 5) && !NetTcpSequenceIsInside(3, 0xFFFFFFFEU, 5));
    CHECK(!NetTcpSequenceIsInside(0xFFFFFFFDU, 0xFFFFFFFEU, 5) && !NetTcpSequenceIsInside(7, 7, 0));
    CHECK(NetTcpSequenceAdd(0xFFFFFFFFU, 2) == 1 && NetTcpSequenceDistance(0xFFFFFFFEU, 3) == 5);
}

static void
TestGenerations(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    TestSocket_t  other;
    Connection_t  connection;
    NetTimerEvent_t event;
    NetTcpSocketRef_t ref;
    uint32_t        timers;

    // A segment that ends after its record is gone and its slot reused finds
    // the new record untouched.
    Established(fixture, &socket, &connection);
    ref = socket.Ref;
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 1 && fixture->Finished == 0);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_RESET, fixture->Now));
    OpenSocket(fixture, &other);
    CHECK(other.Ref.Slot == ref.Slot);
    CHECK(Record(fixture, &other.Ref)->SegmentsInFlight == 0);
    FinishTransmits(fixture);
    CHECK(Record(fixture, &other.Ref)->SegmentsInFlight == 0);
    CHECK(Record(fixture, &other.Ref)->LastSegmentStatus == OS_EOK);
    CHECK(Stats(fixture).SegmentsInFlight == 0);

    // A timer event of the old record is ignored and adds no entry.
    timers = TimerCount(fixture);
    event = (NetTimerEvent_t) { .Kind = NET_TCP_TIMER_RECORD, .TargetId = ref.Slot,
                                .TargetGeneration = ref.Generation };
    NetTcpOnTimer(fixture->Tcp, fixture->Now, &event);
    CHECK(State(fixture, &other) == NET_TCP_STATE_CLOSED && TimerCount(fixture) == timers);
    Stop(fixture);
}

static void
TestOneTimerEntry(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    TestSocket_t listener;
    TestSocket_t child;
    Connection_t connection;
    Connection_t incoming;
    uint32_t     base = TimerCount(fixture);
    NetTcpRecord_t* record;

    ActiveOpen(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    CHECK(TimerCount(fixture) == base + 1);
    CHECK(record->TimerDeadline == record->RetransmitDeadline);
    Advance(fixture, SECOND);
    CHECK(TimerCount(fixture) == base + 1 && record->TimerDeadline == record->RetransmitDeadline);
    ClearSent(fixture);
    CompleteActive(fixture, &socket, &connection);
    // A deadline that goes away leaves the entry where it was. It fires,
    // finds nothing and parks.
    CHECK(TimerCount(fixture) == base + 1 && record->RetransmitDeadline == NET_TIME_NONE);
    CHECK(record->TimerDeadline != NET_TCP_TIMER_PARKED);
    Advance(fixture, 3 * SECOND);
    CHECK(record->TimerDeadline == NET_TCP_TIMER_PARKED && fixture->SentCount == 0);
    Accepted(fixture, &listener, &child, &incoming);
    CHECK(TimerCount(fixture) == base + 3);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(record->TimerDeadline == record->RetransmitDeadline && TimerCount(fixture) == base + 3);
    // TIME-WAIT is later than the stopped retransmission, so the entry stays
    // at the old time, fires there and moves on.
    {
        uint64_t old = record->TimerDeadline;

        SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, FIN | ACK);
        CHECK(State(fixture, &socket) == NET_TCP_STATE_TIME_WAIT && record->TimerDeadline == old);
        Advance(fixture, old - fixture->Now);
        CHECK(record->TimerDeadline == record->LifeDeadline);
    }
    CHECK(TimerCount(fixture) == base + 3);
    Stop(fixture);
}

static void
TestAckOncePerPass(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    uint8_t       frame[MAX_FRAME];
    PeerSegment_t segment;
    uint32_t      i;

    Established(fixture, &socket, &connection);
    // Two segments of text and a challenge in one pass: one acknowledgment
    // covers them all.
    for (i = 0; i < 2; i++) {
        segment = On(&connection, connection.PeerNext + 3 * i, connection.OurNext, ACK);
        segment.TextLength = 3;
        Queue(fixture, frame, MakeFrame(frame, &segment), 0, 0);
    }
    segment = On(&connection, connection.PeerNext + 10, 0, RST);
    Queue(fixture, frame, MakeFrame(frame, &segment), 0, 0);
    Drain(fixture);
    connection.PeerNext += 6;
    CheckAck(fixture, &connection, SOCKET_SPACE - 6);
    CHECK(Stats(fixture).BytesReceived == 6 && Stats(fixture).ChallengeAcks == 1);
    Stop(fixture);
}

static void
TestTimeWaitReclaim(void)
{
    NetTcpConfig_t    config = TestConfig();
    Fixture_t*        fixture;
    TestSocket_t      sockets[TEST_SOCKETS];
    TestSocket_t      extra;
    TestSocket_t      listener;
    Connection_t      connections[TEST_SOCKETS];
    NetTcpHandlers_t  handlers;
    NetTcpSocketRef_t ref;
    uint32_t          i;

    // Five connections need five ephemeral ports.
    config.EphemeralLast = EPHEMERAL_FIRST + 7;
    fixture = StartWith(&config, true);
    for (i = 0; i < 5; i++) {
        Established(fixture, &sockets[i], &connections[i]);
    }

    // The oldest TIME-WAIT record is still held by its socket, so it is never
    // taken. Then two TIME-WAIT records without a socket, the second younger,
    // one FIN-WAIT-2 record without a socket and one CLOSING socket.
    for (i = 0; i < 3; i++) {
        CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &sockets[i].Ref, fixture->Now));
        EndPass(fixture);
        SendOn(fixture, &connections[i], connections[i].PeerNext, connections[i].OurNext + 1, FIN | ACK);
        if (i != 0) {
            CHECK_OK(NetTcpSocketClose(fixture->Tcp, &sockets[i].Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
            EndPass(fixture);
        }
        ClearSent(fixture);
        Advance(fixture, SECOND);
    }
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &sockets[3].Ref, fixture->Now));
    EndPass(fixture);
    SendOn(fixture, &connections[3], connections[3].PeerNext, connections[3].OurNext + 1, ACK);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &sockets[3].Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK_STATUS(OS_EINPROGRESS, NetTcpSocketClose(fixture->Tcp, &sockets[4].Ref, NET_TCP_CLOSE_ORDERLY,
                                                   fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    Listen(fixture, &listener, TEST_BACKLOG);
    CHECK(Stats(fixture).Sockets == TEST_SOCKETS);

    // The open takes the older TIME-WAIT record without a socket, the SYN
    // the younger one.
    InitSocket(fixture, &extra);
    handlers = Handlers(&extra);
    CHECK_OK(NetTcpSocketOpen(fixture->Tcp, &handlers, &ref));
    CHECK(ref.Slot == sockets[1].Ref.Slot && Stats(fixture).TimeWaitReclaimed == 1);
    SendSyn(fixture, 7300, PEER_ISN);
    CHECK(listener.EventCount == 1 && Stats(fixture).TimeWaitReclaimed == 2);
    CHECK(Record(fixture, &listener.Ref)->IncomingFirst == sockets[2].Ref.Slot);
    // Nothing else is taken.
    SendSyn(fixture, 7301, PEER_ISN);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_NO_RECORD] == 1 && Stats(fixture).TimeWaitReclaimed == 2);
    CHECK_STATUS(OS_EBUSY, NetTcpSocketOpen(fixture->Tcp, &handlers, &ref));
    CHECK(State(fixture, &sockets[0]) == NET_TCP_STATE_TIME_WAIT);
    CHECK(fixture->SentCount == 0);
    Stop(fixture);
}

static void
TestQuiesce(void)
{
    Fixture_t*       fixture = Start();
    TestSocket_t     socket;
    TestSocket_t     listener;
    TestSocket_t     other;
    Connection_t     connection;
    NetTcpHandlers_t handlers;
    NetTcpSocketRef_t ref;
    NetAddress_t     peer = V4(g_peerAddress);

    Established(fixture, &socket, &connection);
    Listen(fixture, &listener, TEST_BACKLOG);
    OpenSocket(fixture, &other);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    // The FIN is in flight, so the module is not idle until it ends.
    CHECK(fixture->SentCount == 1);
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(fixture->Core));
    handlers = Handlers(&other);
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketOpen(fixture->Tcp, &handlers, &ref));
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketConnect(fixture->Tcp, &other.Ref, &peer, 1, fixture->Now));
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketListen(fixture->Tcp, &other.Ref, 1));
    // Every timer entry left the queue.
    CHECK(Record(fixture, &socket.Ref)->TimerDeadline == NET_TIME_NONE);
    // A close sends nothing any more, and an orderly close of a connection
    // frees its record at once.
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &listener.Ref, NET_TCP_CLOSE_RESET, fixture->Now));
    CHECK(fixture->SentCount == 1);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 1 && Stats(fixture).Sockets == 1 && socket.EventCount == 1);
    FinishTransmits(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

/**
 * Tests of the first review.
 */

// A socket that is only bound has no connection: segments to its port are
// answered as for a closed port, and the socket is untouched.
static void
TestBoundOnly(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetAddress_t   any = Any4();
    NetPortTuple_t tuple;
    PeerSegment_t  segment = {
        .SourcePort = PEER_PORT, .DestinationPort = 5555, .Sequence = 0, .Acknowledgment = 0x1234,
        .Window = PEER_WINDOW
    };
    Expected_t     expected = { .SourcePort = 5555, .DestinationPort = PEER_PORT };

    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketBind(fixture->Tcp, &socket.Ref, &any, 5555));
    segment.Flags = RST;
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 0);
    segment.Flags = SYN;
    segment.Sequence = 100;
    Send(fixture, &segment);
    expected.Acknowledgment = 101;
    expected.Flags = RST | ACK;
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    segment.Flags = ACK;
    Send(fixture, &segment);
    expected = (Expected_t) { .SourcePort = 5555, .DestinationPort = PEER_PORT, .Sequence = 0x1234, .Flags = RST };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    ClearSent(fixture);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_NO_SOCKET] == 3 && Stats(fixture).ResetsReceived == 0);
    CHECK(socket.EventCount == 0 && LastError(fixture, &socket) == OS_EOK);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED);
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    CHECK(tuple.LocalPort == 5555 && NetPortRefIsValid(&Record(fixture, &socket.Ref)->Port));
    // The port is still its own: a listen on it takes a SYN.
    CHECK_OK(NetTcpSocketListen(fixture->Tcp, &socket.Ref, 1));
    segment.Flags = SYN;
    Send(fixture, &segment);
    CHECK(socket.EventCount == 1 && fixture->SentCount == 0);
    CheckEvent(&socket, 0, NET_TCP_EVENT_INCOMING, OS_EOK);
    Stop(fixture);
}

// A SYN that waits for the link address while the SYN of the peer arrives
// leaves as it was built. The next deadline sends the SYN-ACK.
static void
TestSimultaneousWhileArp(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture = StartWith(&config, false);
    TestSocket_t   socket;
    NetAddress_t   peer = V4(g_peerAddress);
    NetPortTuple_t tuple;
    Connection_t   connection;
    PeerSegment_t  segment;
    Expected_t     expected;
    uint32_t       i;
    uint32_t       found = 0;

    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    ClearSent(fixture);
    connection = (Connection_t) { .LocalPort = tuple.LocalPort, .RemotePort = PEER_PORT };
    segment = On(&connection, PEER_ISN, 0, SYN);
    Send(fixture, &segment);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_SYN_RECEIVED);
    CHECK(Stats(fixture).SegmentsAccepted == 1);
    ClearSent(fixture);
    AnswerArp(fixture);
    expected = (Expected_t) {
        .SourcePort = tuple.LocalPort, .DestinationPort = PEER_PORT,
        .Sequence = ExpectedIss(fixture, KEY_RANDOM, tuple.LocalPort, g_peerAddress, PEER_PORT, fixture->Now),
        .Flags = SYN, .Window = SOCKET_SPACE, .Mss = OUR_MSS
    };
    for (i = 0; i < fixture->SentCount; i++) {
        if (!IsArpRequest(&fixture->Sent[i])) {
            CheckSent(fixture, i, &expected);
            found++;
        }
    }
    CHECK(found == 1);
    ClearSent(fixture);
    Advance(fixture, SECOND);
    expected.Acknowledgment = PEER_ISN + 1;
    expected.Flags = SYN | ACK;
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    Stop(fixture);
}

// The announced MSS is the effective MTU less 40, without a floor. A path
// that leaves no room for data fails the connect and the incoming open.
static void
TestSmallMtu(void)
{
    NetTcpConfig_t   config = TestConfig();
    Fixture_t*       fixture;
    TestSocket_t     socket;
    TestSocket_t     listener;
    TestSocket_t     child;
    NetAddress_t     peer = V4(g_peerAddress);
    NetPortTuple_t   tuple;
    NetTcpIncoming_t incoming;
    NetTcpHandlers_t handlers;

    g_adapterMtu = 300;
    fixture = StartWith(&config, true);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK(fixture->SentCount == 1 && ReadBe16(&fixture->Sent[0].Bytes[TCP_START + 22]) == 260);
    CHECK(Record(fixture, &socket.Ref)->LocalMss == 260 && Record(fixture, &socket.Ref)->SendMss == 260);
    Stop(fixture);

    g_adapterMtu = 41;
    fixture = StartWith(&config, false);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK(Record(fixture, &socket.Ref)->LocalMss == 1);
    Stop(fixture);

    g_adapterMtu = 40;
    fixture = StartWith(&config, false);
    OpenSocket(fixture, &socket);
    CHECK_STATUS(OS_EMSGSIZE, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && fixture->SentCount == 0);
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    CHECK(tuple.LocalPort == 0 && Stats(fixture).ActiveOpens == 0);
    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    InitSocket(fixture, &child);
    handlers = Handlers(&child);
    CHECK_STATUS(OS_EMSGSIZE, NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    CHECK(fixture->SentCount == 0 && Record(fixture, &listener.Ref)->IncomingCount == 0);
    Stop(fixture);
    ResetStackSettings();
}

// A connect to port 0 is refused before the socket is asked for anything.
static void
TestConnectPortZero(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    NetAddress_t peer = V4(g_peerAddress);

    OpenSocket(fixture, &socket);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, 0, fixture->Now));
    CHECK(socket.SpaceCalls == 0 && fixture->SentCount == 0);
    Stop(fixture);
}

// The MSS of the passive side: a larger one of the peer is lowered to ours,
// and a SYN without the option gives 536.
static void
TestPassiveMss(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  listener;
    TestSocket_t  first;
    TestSocket_t  second;
    Connection_t  connection;
    PeerSegment_t segment = {
        .SourcePort = 7001, .DestinationPort = LISTEN_PORT, .Sequence = PEER_ISN, .Flags = SYN,
        .Window = PEER_WINDOW, .Mss = 9000
    };

    Listen(fixture, &listener, TEST_BACKLOG);
    Send(fixture, &segment);
    OpenIncoming(fixture, &listener, &first, 7001, PEER_ISN, &connection);
    CHECK(Record(fixture, &first.Ref)->SendMss == OUR_MSS);
    segment.SourcePort = 7002;
    segment.Mss = 0;
    Send(fixture, &segment);
    OpenIncoming(fixture, &listener, &second, 7002, PEER_ISN, &connection);
    CHECK(Record(fixture, &second.Ref)->SendMss == 536);
    Stop(fixture);
}

// A reset with SYN at IRS in SYN-RECEIVED is no repeated SYN and gets nothing.
static void
TestResetSynInSynReceived(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t listener;
    TestSocket_t child;
    Connection_t connection;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    SendOn(fixture, &connection, PEER_ISN, 0, RST | SYN);
    CHECK(fixture->SentCount == 0 && child.EventCount == 0);
    CHECK(State(fixture, &child) == NET_TCP_STATE_SYN_RECEIVED);
    Stop(fixture);
}

// Only the FIN that ends at RCV.NXT restarts TIME-WAIT. Text in CLOSE-WAIT
// and TIME-WAIT is ignored without an acknowledgment.
static void
TestOldFinAndLateText(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    PeerSegment_t   segment;
    NetTcpRecord_t* record;
    uint64_t        deadline;

    Established(fixture, &socket, &connection);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, FIN | ACK);
    connection.PeerNext++;
    ClearSent(fixture);
    segment = On(&connection, connection.PeerNext, connection.OurNext, ACK);
    segment.TextLength = 5;
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 0 && State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT);
    CHECK(Stats(fixture).TextNotTaken == 1 && socket.DataCalls == 0);
    Stop(fixture);

    fixture = Start();
    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, FIN | ACK);
    connection.OurNext++;
    connection.PeerNext++;
    ClearSent(fixture);
    record = Record(fixture, &socket.Ref);
    deadline = record->LifeDeadline;
    Advance(fixture, SECOND);
    // A FIN further back than the one of the peer gets an acknowledgment and
    // leaves TIME-WAIT as it was.
    SendOn(fixture, &connection, connection.PeerNext - 5, connection.OurNext, FIN | ACK);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(record->LifeDeadline == deadline);
    ClearSent(fixture);
    segment = On(&connection, connection.PeerNext, connection.OurNext, ACK);
    segment.TextLength = 5;
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 0 && Stats(fixture).TextNotTaken == 1 && socket.DataCalls == 0);
    Stop(fixture);
}

// Text that starts in the window and ends past it is acceptable. The part
// in the window is held, since it lies ahead of RCV.NXT.
static void
TestTextPastWindow(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    PeerSegment_t segment;

    Established(fixture, &socket, &connection);
    segment = On(&connection, connection.PeerNext + SOCKET_SPACE - 2, connection.OurNext, ACK);
    segment.TextLength = 4;
    Send(fixture, &segment);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(Stats(fixture).BytesTrimmed == 2 && Stats(fixture).OutOfOrderHeld == 1);
    CHECK(Stats(fixture).TextNotTaken == 0 && Stats(fixture).Dropped[NET_TCP_DROP_SEQUENCE] == 0);
    Stop(fixture);
}

// The ACK that ends the handshake of a listener's connection stops the
// retransmission of the SYN-ACK, so a FIN right after gets its own time.
static void
TestHandshakeStopsRetransmit(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t listener;
    TestSocket_t child;
    Connection_t connection;
    uint64_t     opened;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    opened = fixture->Now;
    // A round trip of 500 ms: SRTT 500 ms, RTTVAR 250 ms, RTO 1.5 s.
    fixture->Now += 500 * MILLISECOND;
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, ACK);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &child.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    Advance(fixture, opened + 2 * SECOND - 1 - fixture->Now);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 1);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == (FIN | ACK));
    Stop(fixture);
}

// A SYN-ACK that failed while it waited for the neighbor no longer holds the
// connection back: the next acknowledgment and the next SYN-ACK are sent again.
static void
TestFailedSegmentsSubmitAgain(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture;
    TestSocket_t   listener;
    TestSocket_t   child;
    Connection_t   connection = { .LocalPort = LISTEN_PORT, .RemotePort = PEER_PORT };
    NetTcpIncoming_t incoming;
    NetTcpHandlers_t handlers;
    NetTcpStats_t  before;
    NetTcpStats_t  after;

    config.SynAckRetries = 20;
    config.RetransmitMaxNanoseconds = SECOND;
    config.RetransmitFallbackNanoseconds = SECOND;
    fixture = StartWith(&config, false);
    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    InitSocket(fixture, &child);
    child.Ref = incoming.Ref;
    handlers = Handlers(&child);
    CHECK_OK(NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    // An acknowledgment does not join the SYN-ACK on the neighbor entry.
    SendOn(fixture, &connection, PEER_ISN + 100000, 0, ACK);
    CHECK(Stats(fixture).SegmentsAccepted == 1);
    // The neighbor does not answer, and is no longer known to be unreachable
    // after that.
    RunFor(fixture, 8 * SECOND);
    before = Stats(fixture);
    CHECK(before.SegmentsFailed >= 1 && before.SegmentsRefused >= 1);
    SendOn(fixture, &connection, PEER_ISN + 100000, 0, ACK);
    RunFor(fixture, 2 * SECOND);
    after = Stats(fixture);
    // A new acknowledgment and a new SYN-ACK were tried.
    CHECK(after.SegmentsAccepted + after.SegmentsRefused >= before.SegmentsAccepted + before.SegmentsRefused + 2);
    Stop(fixture);
}

// A reset to a segment for the second address of the host leaves from it.
static void
TestResetFromSecondAddress(void)
{
    static const uint8_t second[4] = { 10, 0, 0, 5 };
    Fixture_t*            fixture = Start();
    NetInterfaceAddress_t address = {
        .Address = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 5 } }, .PrefixLength = 24,
        .Interface = fixture->Interface, .State = NET_ADDRESS_PREFERRED, .PreferredUntil = NET_TIME_NONE,
        .ValidUntil = NET_TIME_NONE
    };
    NetAddressRef_t       addressRef;
    PeerSegment_t         segment = {
        .Destination = second, .SourcePort = PEER_PORT, .DestinationPort = 9, .Sequence = 100, .Flags = SYN,
        .Window = PEER_WINDOW
    };
    Expected_t            expected = {
        .SourcePort = 9, .DestinationPort = PEER_PORT, .Acknowledgment = 101, .Flags = RST | ACK
    };

    CHECK_OK(NetAddressTableAdd(NetCoreGetAddresses(fixture->Core), &address, &addressRef));
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 1);
    CheckSentFrom(fixture, 0, second, g_peerAddress, &expected);
    Stop(fixture);
}

// The status of the last segment is kept over a segment that found no room,
// which says nothing about the peer. A connect to a host that does not answer
// so reports the host, also when its last SYN was pushed out of the queue of
// the neighbor.
static void
TestBusyKeepsStatus(void)
{
    NetTcpConfig_t  config = TestConfig();
    Fixture_t*      fixture;
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    NetAddress_t    peer = V4(g_peerAddress);
    PeerSegment_t   segment = {
        .SourcePort = PEER_PORT, .DestinationPort = 9, .Sequence = 1, .Acknowledgment = 1, .Flags = ACK,
        .Window = PEER_WINDOW
    };
    uint32_t        i;

    config.SynRetries = 3;
    config.ReplyBurst = 4;
    fixture = StartWith(&config, false);
    OpenSocket(fixture, &socket);
    record = Record(fixture, &socket.Ref);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    // The SYNs at 1 s and 3 s end with the first try of the neighbor. The one
    // at 7 s waits again.
    RunFor(fixture, 7 * SECOND);
    CHECK(record->LastSegmentStatus == OS_EHOSTUNREACHABLE);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED);
    for (i = 0; i < 4; i++) {
        Send(fixture, &segment);
    }
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_NONE && record->SegmentsInFlight == 0);
    CHECK(record->LastSegmentStatus == OS_EHOSTUNREACHABLE);
    RunFor(fixture, 8 * SECOND);
    CHECK(socket.EventCount == 1);
    CheckEvent(&socket, 0, NET_TCP_EVENT_CONNECT_FAILED, OS_EHOSTUNREACHABLE);
    Stop(fixture);

    // The same for a segment that is refused at once.
    fixture = Start();
    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    record->LastSegmentStatus = OS_EHOSTUNREACHABLE;
    fixture->TxBusy = true;
    SendText(fixture, &connection, connection.PeerNext + 10, 10, 0);
    CHECK(Stats(fixture).SegmentsRefused == 1 && record->LastSegmentStatus == OS_EHOSTUNREACHABLE);
    fixture->TxBusy = false;
    Stop(fixture);
}

// A FIN gets its full retries after a SYN that was sent again.
static void
TestRetriesAfterSynRetry(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint32_t     fins = 0;
    uint32_t     i;

    ActiveOpen(fixture, &socket, &connection);
    Advance(fixture, SECOND);
    ClearSent(fixture);
    CompleteActive(fixture, &socket, &connection);
    CHECK(Record(fixture, &socket.Ref)->Retries == 0);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    for (i = 0; i < 400 && socket.EventCount == 1; i++) {
        Advance(fixture, SECOND);
        fins += fixture->SentCount;
        ClearSent(fixture);
    }
    CHECK(fins == TEST_DATA_RETRIES);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ETIMEOUT);
    Stop(fixture);
}

// FIN retries that run out while the neighbor does not answer report
// OS_ETIMEOUT. Only a connect reports the neighbor.
static void
TestFinRetriesUnreachable(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture;
    TestSocket_t   socket;
    Connection_t   connection;
    uint32_t       i;

    config.DataRetries = 6;
    fixture = StartWith(&config, true);
    Established(fixture, &socket, &connection);
    // The entry of the peer ages, and nothing answers its ARP requests.
    Advance(fixture, 700 * SECOND);
    ClearSent(fixture);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    for (i = 0; i < 2000 && socket.EventCount == 1; i++) {
        RunFor(fixture, 100 * MILLISECOND);
        if (socket.EventCount == 1) {
            ClearSent(fixture);
        }
    }
    CHECK(Record(fixture, &socket.Ref)->LastSegmentStatus == OS_EHOSTUNREACHABLE);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ETIMEOUT);
    Stop(fixture);
}

/**
 * Received text (stage T3).
 */

// Text in order is copied once, made readable and acknowledged within the
// delayed acknowledgment time, and the window shrinks by it.
static void
TestReceiveInOrder(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    SendText(fixture, &connection, connection.PeerNext, 100, PSH);
    CHECK(fixture->SentCount == 0);
    CHECK(socket.SpansCalls == 1 && socket.CommitCalls == 1 && socket.Committed == 100);
    CHECK(record->ReceiveNext == connection.PeerNext + 100 && record->ReceiveWindow == SOCKET_SPACE - 100);
    CHECK(record->AckDeadline == fixture->Now + 40 * MILLISECOND);
    Advance(fixture, 40 * MILLISECOND - 1);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 1);
    connection.PeerNext += 100;
    CheckAck(fixture, &connection, SOCKET_SPACE - 100);
    ReadBytes(&socket, 100);
    CHECK(socket.Rewrites == 0 && Stats(fixture).BytesReceived == 100);
    CHECK(Stats(fixture).BytesReceivedOutOfOrder == 0 && Stats(fixture).BytesTrimmed == 0);
    Stop(fixture);
}

// More than one full segment that is not acknowledged makes the
// acknowledgment go at once, once per pass.
static void
TestReceiveFullSegments(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    QueueText(fixture, &connection, connection.PeerNext, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 1000, 1000, 0);
    Drain(fixture);
    connection.PeerNext += 2000;
    CheckAck(fixture, &connection, SOCKET_SPACE - 2000);
    ClearSent(fixture);
    CHECK(Record(fixture, &socket.Ref)->ReceiveMss == 1000);
    // One full segment more waits. One byte past it goes at once.
    SendText(fixture, &connection, connection.PeerNext, 1000, 0);
    connection.PeerNext += 1000;
    CHECK(fixture->SentCount == 0);
    SendText(fixture, &connection, connection.PeerNext, 1, 0);
    connection.PeerNext += 1;
    CheckAck(fixture, &connection, SOCKET_SPACE - 3001);
    ReadBytes(&socket, 3001);
    Stop(fixture);
}

// The size of a full segment starts at 536 bytes, or lower for a smaller
// MSS of this side, grows with larger segments and never passes LocalMss.
static void
TestReceiveMssEstimate(void)
{
    NetTcpConfig_t  config = TestConfig();
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    NetAddress_t    peer = V4(g_peerAddress);
    PeerSegment_t   segment;
    NetPortTuple_t  tuple;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    CHECK(record->ReceiveMss == 536);
    SendText(fixture, &connection, connection.PeerNext, 500, 0);
    CHECK(record->ReceiveMss == 536);
    SendText(fixture, &connection, connection.PeerNext + 500, 600, 0);
    CHECK(record->ReceiveMss == 600);
    record->LocalMss = 700;
    SendText(fixture, &connection, connection.PeerNext + 1100, 800, 0);
    CHECK(record->ReceiveMss == 700);
    ReadBytes(&socket, 1900);
    Stop(fixture);

    g_adapterMtu = 300;
    fixture = StartWith(&config, true);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    memset(&connection, 0, sizeof(connection));
    connection.LocalPort = tuple.LocalPort;
    connection.RemotePort = PEER_PORT;
    connection.OurNext = Record(fixture, &socket.Ref)->SendNext;
    segment = On(&connection, PEER_ISN, connection.OurNext, SYN | ACK);
    Send(fixture, &segment);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
    CHECK(Record(fixture, &socket.Ref)->ReceiveMss == 260);
    Stop(fixture);
    ResetStackSettings();
}

// Text before RCV.NXT is cut off, and only the new bytes are written.
static void
TestReceiveTrimFront(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    SendText(fixture, &connection, connection.PeerNext, 5, 0);
    SendText(fixture, &connection, connection.PeerNext + 2, 10, 0);
    CHECK(socket.Committed == 12 && socket.Rewrites == 0 && Stats(fixture).BytesTrimmed == 3);
    CHECK(Stats(fixture).BytesReceived == 15 - 3);
    ReadBytes(&socket, 12);
    Stop(fixture);
}

// Text past the right edge is cut off, with a FIN behind it. A FIN at the
// right edge or behind text that does not fit is not held either.
static void
TestReceiveTrimBack(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        edge;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    edge = connection.PeerNext + SOCKET_SPACE;
    // Ahead of RCV.NXT: the text up to the edge is held, the FIN is not.
    SendText(fixture, &connection, edge - 10, 20, FIN);
    CHECK(record->HeldCount == 1 && record->Held[0].End == edge && record->PeerFin == NET_TCP_PEER_FIN_NONE);
    CHECK(Stats(fixture).BytesTrimmed == 10 && Stats(fixture).OutOfOrderHeld == 1);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    // Text that ends at the edge is kept whole, but its FIN lies past the
    // window.
    SendText(fixture, &connection, edge - 30, 30, FIN);
    CHECK(record->HeldCount == 1 && record->Held[0].First == edge - 30 && record->PeerFin == NET_TCP_PEER_FIN_NONE);
    ClearSent(fixture);
    // The window filled in order joins the held range.
    FillWindow(fixture, &socket, &connection);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED && socket.Committed == SOCKET_SPACE);
    ReadBytes(&socket, SOCKET_SPACE);
    Stop(fixture);

    // In order: the bytes up to the edge are taken and the FIN is not.
    fixture = Start();
    Established(fixture, &socket, &connection);
    QueueText(fixture, &connection, connection.PeerNext, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 1000, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 2000, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 3000, 500, 0);
    Drain(fixture);
    SendText(fixture, &connection, connection.PeerNext + 3500, 520, FIN);
    CHECK(socket.Committed == SOCKET_SPACE && Stats(fixture).BytesTrimmed == 20);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED && socket.EventCount == 1);
    ReadBytes(&socket, SOCKET_SPACE);
    Stop(fixture);
}

// Three segments in each of the six orders: only text in order is
// readable, a segment out of order and a segment that closes a gap are
// acknowledged at once, and every byte is written once.
static void
RunOrder(const uint32_t order[3])
{
    static const uint32_t starts[3] = { 0, 300, 700 };
    static const uint32_t ends[3] = { 300, 700, 1000 };
    Fixture_t*            fixture = Start();
    TestSocket_t          socket;
    Connection_t          connection;
    uint32_t              base;
    uint32_t              next = 0;
    bool                  have[3] = { false, false, false };
    uint32_t              i;
    uint32_t              j;

    Established(fixture, &socket, &connection);
    base = connection.PeerNext;
    for (i = 0; i < 3; i++) {
        uint32_t piece = order[i];
        bool     ahead = starts[piece] != next;
        bool     closed;

        SendText(fixture, &connection, base + starts[piece], ends[piece] - starts[piece], 0);
        have[piece] = true;
        closed = false;
        for (j = 0; j < 3; j++) {
            if (have[j] && starts[j] == next && !ahead) {
                next = ends[j];
                closed = closed || j != piece;
            }
        }
        CHECK(socket.Committed == next);
        connection.PeerNext = base + next;
        if (ahead || closed) {
            CheckAck(fixture, &connection, SOCKET_SPACE - next);
        } else {
            // A piece in order without a gap behind it: the second of them
            // passes a full segment, the first waits.
            if (fixture->SentCount == 0) {
                Advance(fixture, 40 * MILLISECOND);
            }
            CheckAck(fixture, &connection, SOCKET_SPACE - next);
        }
        ClearSent(fixture);
    }
    CHECK(socket.Committed == 1000 && socket.Rewrites == 0);
    ReadBytes(&socket, 1000);
    CHECK(Record(fixture, &socket.Ref)->HeldCount == 0);
    Stop(fixture);
}

static void
TestReceiveOrders(void)
{
    static const uint32_t orders[6][3] = {
        { 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 }
    };
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint32_t     i;

    for (i = 0; i < 6; i++) {
        RunOrder(orders[i]);
    }

    // A segment out of order is acknowledged at once with the old RCV.NXT,
    // a duplicate acknowledgment, and counted.
    Established(fixture, &socket, &connection);
    SendText(fixture, &connection, connection.PeerNext + 100, 50, 0);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    CHECK(socket.Committed == 0 && Stats(fixture).OutOfOrderHeld == 1);
    CHECK(Stats(fixture).BytesReceivedOutOfOrder == 50 && Stats(fixture).BytesReceived == 50);
    Stop(fixture);
}

// Ranges that touch or overlap join. A range that is held already is not
// copied again.
static void
TestReceiveHeldJoin(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        base;
    uint32_t        calls;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    base = connection.PeerNext;
    SendText(fixture, &connection, base + 300, 100, 0);
    SendText(fixture, &connection, base + 100, 100, 0);
    CHECK(record->HeldCount == 2 && record->Held[0].First == base + 100 && record->Held[1].First == base + 300);
    // Touching both: one range.
    SendText(fixture, &connection, base + 200, 100, 0);
    CHECK(record->HeldCount == 1 && record->Held[0].First == base + 100 && record->Held[0].End == base + 400);
    // Covered: nothing is copied.
    calls = socket.SpansCalls;
    SendText(fixture, &connection, base + 150, 100, 0);
    CHECK(socket.SpansCalls == calls && Stats(fixture).OutOfOrderHeld == 3);
    // Overlapping at the start and the end: joined, and copied whole.
    SendText(fixture, &connection, base + 50, 400, 0);
    CHECK(record->HeldCount == 1 && record->Held[0].First == base + 50 && record->Held[0].End == base + 450);
    CHECK(socket.Rewrites == 300);
    ClearSent(fixture);
    // A second range past it, then the gap before both closes and the gap
    // between them stays.
    SendText(fixture, &connection, base + 500, 100, 0);
    ClearSent(fixture);
    SendText(fixture, &connection, base, 50, 0);
    connection.PeerNext = base + 450;
    CheckAck(fixture, &connection, SOCKET_SPACE - 450);
    CHECK(record->HeldCount == 1 && record->Held[0].First == base + 500 && socket.Committed == 450);
    ClearSent(fixture);
    // A segment in order that covers part of the held range joins all of
    // it.
    SendText(fixture, &connection, base + 450, 100, 0);
    connection.PeerNext = base + 600;
    CheckAck(fixture, &connection, SOCKET_SPACE - 600);
    CHECK(record->HeldCount == 0 && socket.Committed == 600);
    ReadBytes(&socket, 600);
    Stop(fixture);
}

// The list holds 8 ranges. A range past all of them is not kept. A range
// before the last one takes its place, and a FIN held at its end goes too.
static void
TestReceiveHeldFull(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        base;
    uint32_t        calls;
    uint32_t        i;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    base = connection.PeerNext;
    for (i = 1; i <= NET_TCP_MAX_HELD_RANGES; i++) {
        SendText(fixture, &connection, base + 200 * i, 100, i == NET_TCP_MAX_HELD_RANGES ? FIN : 0);
    }
    CHECK(record->HeldCount == NET_TCP_MAX_HELD_RANGES && record->PeerFin == NET_TCP_PEER_FIN_HELD);
    ClearSent(fixture);

    // Past all of them: not copied, not held, but acknowledged.
    calls = socket.SpansCalls;
    SendText(fixture, &connection, base + 1900, 100, 0);
    CHECK(socket.SpansCalls == calls && record->HeldCount == NET_TCP_MAX_HELD_RANGES);
    CHECK(Stats(fixture).OutOfOrderDropped == 1 && Stats(fixture).OutOfOrderHeld == NET_TCP_MAX_HELD_RANGES);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    // Joining a held range still works on a full list.
    SendText(fixture, &connection, base + 300, 50, 0);
    CHECK(record->HeldCount == NET_TCP_MAX_HELD_RANGES && record->Held[0].End == base + 350);
    ClearSent(fixture);
    // Before the last one: it replaces the last range and its FIN.
    SendText(fixture, &connection, base + 50, 50, 0);
    CHECK(record->HeldCount == NET_TCP_MAX_HELD_RANGES && record->Held[0].First == base + 50);
    CHECK(record->Held[NET_TCP_MAX_HELD_RANGES - 1].End == base + 1500 && record->PeerFin == NET_TCP_PEER_FIN_NONE);
    CHECK(Stats(fixture).OutOfOrderDropped == 2 && socket.SpansCalls == calls + 2);
    ClearSent(fixture);
    // A FIN behind text that is not kept is not held.
    SendText(fixture, &connection, base + 1800, 10, FIN);
    CHECK(record->PeerFin == NET_TCP_PEER_FIN_NONE);
    ClearSent(fixture);

    // Everything again in order: all of it becomes readable.
    QueueText(fixture, &connection, base, 1000, 0);
    QueueText(fixture, &connection, base + 1000, 700, FIN);
    Drain(fixture);
    connection.PeerNext = base + 1701;
    CheckAck(fixture, &connection, SOCKET_SPACE - 1700);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT && record->HeldCount == 0);
    ReadBytes(&socket, 1700);
    Stop(fixture);
}

// A segment in order that does not reach the held range only commits its
// own text, and the acknowledgment may wait. The one that reaches it closes
// the gap and is acknowledged at once.
static void
TestReceiveGapPart(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint32_t     base;

    Established(fixture, &socket, &connection);
    base = connection.PeerNext;
    SendText(fixture, &connection, base + 300, 100, 0);
    ClearSent(fixture);
    SendText(fixture, &connection, base, 100, 0);
    CHECK(socket.Committed == 100 && fixture->SentCount == 0);
    SendText(fixture, &connection, base + 100, 200, 0);
    connection.PeerNext = base + 400;
    CheckAck(fixture, &connection, SOCKET_SPACE - 400);
    CHECK(socket.Committed == 400);
    ReadBytes(&socket, 400);
    Stop(fixture);
}

// A FIN out of order waits for the bytes before it. PEER_CLOSED comes after
// the last byte is readable. A FIN without text is held the same way, and a
// FIN out of order in a state that takes no text is ignored.
static void
TestReceiveFinOutOfOrder(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        base;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    base = connection.PeerNext;
    SendText(fixture, &connection, base + 100, 100, FIN);
    CHECK(record->PeerFin == NET_TCP_PEER_FIN_HELD && record->PeerFinSequence == base + 200);
    CHECK(socket.EventCount == 1 && State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    SendText(fixture, &connection, base, 100, 0);
    connection.PeerNext = base + 201;
    CheckAck(fixture, &connection, SOCKET_SPACE - 200);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT);
    CheckEvent(&socket, 1, NET_TCP_EVENT_PEER_CLOSED, OS_EOK);
    CHECK(socket.EventCommitted[1] == 200);
    ClearSent(fixture);
    // A FIN ahead of RCV.NXT in CLOSE-WAIT changes nothing.
    SendOn(fixture, &connection, connection.PeerNext + 5, connection.OurNext, FIN | ACK);
    CHECK(fixture->SentCount == 0 && record->PeerFin == NET_TCP_PEER_FIN_NONE);
    ReadBytes(&socket, 200);
    Stop(fixture);

    fixture = Start();
    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    base = connection.PeerNext;
    SendOn(fixture, &connection, base + 50, connection.OurNext, FIN | ACK);
    CHECK(record->PeerFin == NET_TCP_PEER_FIN_HELD && record->PeerFinSequence == base + 50);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);
    SendText(fixture, &connection, base, 50, 0);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT && socket.EventCommitted[1] == 50);
    Stop(fixture);
}

// Text and a FIN in order: the text is readable before PEER_CLOSED, and the
// FIN takes no room of the window.
static void
TestReceiveTextAndFin(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    SendText(fixture, &connection, connection.PeerNext, 10, PSH | FIN);
    connection.PeerNext += 11;
    CheckAck(fixture, &connection, SOCKET_SPACE - 10);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT);
    CheckEvent(&socket, 1, NET_TCP_EVENT_PEER_CLOSED, OS_EOK);
    CHECK(socket.EventCommitted[1] == 10 && Stats(fixture).TextNotTaken == 0);
    ReadBytes(&socket, 10);
    Stop(fixture);
}

// The right edge of the window stays where it was when the buffer reports
// less room than the window.
static void
TestReceiveRightEdge(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        edge;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    edge = connection.PeerNext + SOCKET_SPACE;
    SendText(fixture, &connection, connection.PeerNext, 1000, 0);
    connection.PeerNext += 1000;
    socket.Space = SOCKET_SPACE - 500;
    Advance(fixture, 40 * MILLISECOND);
    CheckAck(fixture, &connection, SOCKET_SPACE - 1000);
    CHECK(record->ReceiveNext + record->ReceiveWindow == edge);
    ClearSent(fixture);
    ReadBytes(&socket, 1000);
    CHECK_OK(NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CHECK(fixture->SentCount == 0 && record->ReceiveNext + record->ReceiveWindow == edge);
    Stop(fixture);
}

// The window grows after a read only in steps of the smaller of a full
// segment and half the buffer (RFC 9293 section 3.8.6.2.2).
static void
TestReceiveWindowSteps(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint32_t     calls;

    Established(fixture, &socket, &connection);
    FillWindow(fixture, &socket, &connection);
    // 1000 bytes read: less than 1460, no update.
    ReadBytes(&socket, 1000);
    calls = socket.SpaceCalls;
    CHECK_OK(NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    CHECK(socket.SpaceCalls == calls && socket.DataCalls == socket.SpansCalls + socket.CommitCalls);
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CHECK(fixture->SentCount == 0 && socket.SpaceCalls == calls + 1 && Stats(fixture).WindowUpdates == 0);
    // 1460 bytes read: the window opens. While a segment waits for a link
    // address, the update goes on the delayed acknowledgment deadline.
    ReadBytes(&socket, 460);
    Record(fixture, &socket.Ref)->NeighborWait = NET_TCP_NEIGHBOR_WAIT_QUEUED;
    CHECK_OK(NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CHECK(fixture->SentCount == 0 && Record(fixture, &socket.Ref)->ReceiveWindow == 1460);
    CHECK(Record(fixture, &socket.Ref)->AckDeadline == fixture->Now + 40 * MILLISECOND);
    Record(fixture, &socket.Ref)->NeighborWait = NET_TCP_NEIGHBOR_WAIT_NONE;
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_ACK_NOW);
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CheckAck(fixture, &connection, 1460);
    CHECK(Stats(fixture).WindowUpdates == 1);
    ClearSent(fixture);
    // A credit in the pass of a delayed acknowledgment sends no update: the
    // delayed acknowledgment carries the window.
    ReadBytes(&socket, 2000);
    QueueText(fixture, &connection, connection.PeerNext, 10, 0);
    connection.PeerNext += 10;
    CHECK_OK(NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    Drain(fixture);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 40 * MILLISECOND);
    CheckAck(fixture, &connection, 3450);
    CHECK(Stats(fixture).WindowUpdates == 1);
    Stop(fixture);
}

// A half buffer smaller than a segment is the step.
static void
TestReceiveSmallBuffer(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    NetAddress_t peer = V4(g_peerAddress);

    // The model ring wraps at 1000 bytes. Text past the ring end lands in
    // two spans.
    OpenSocket(fixture, &socket);
    socket.Space = 1000;
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    {
        NetPortTuple_t tuple;
        PeerSegment_t  segment;

        CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
        memset(&connection, 0, sizeof(connection));
        connection.LocalPort = tuple.LocalPort;
        connection.RemotePort = PEER_PORT;
        connection.OurNext = Record(fixture, &socket.Ref)->SendNext;
        connection.PeerNext = PEER_ISN + 1;
        segment = On(&connection, PEER_ISN, connection.OurNext, SYN | ACK);
        Send(fixture, &segment);
        socket.ReceiveBase = connection.PeerNext;
    }
    CHECK(Record(fixture, &socket.Ref)->ReceiveBufferSize == 1000);
    ClearSent(fixture);
    SendText(fixture, &connection, connection.PeerNext, 700, 0);
    connection.PeerNext += 700;
    CHECK(fixture->SentCount == 0);
    ReadBytes(&socket, 700);
    CHECK_OK(NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CheckAck(fixture, &connection, 1000);
    ClearSent(fixture);
    // The update replaced the delayed acknowledgment.
    Advance(fixture, 40 * MILLISECOND);
    CHECK(fixture->SentCount == 0);
    SendText(fixture, &connection, connection.PeerNext, 600, 0);
    CHECK(socket.Committed == 1300 && socket.Rewrites == 0);
    ReadBytes(&socket, 600);
    Stop(fixture);
}

// The credit call checks its socket and only marks it.
static void
TestReceiveCredit(void)
{
    Fixture_t*        fixture = Start();
    TestSocket_t      socket;
    TestSocket_t      closed;
    TestSocket_t      listener;
    Connection_t      connection;
    NetTcpSocketRef_t stale;

    Listen(fixture, &listener, TEST_BACKLOG);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketReceiveCredit(NULL, &listener.Ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketReceiveCredit(fixture->Tcp, NULL));
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketReceiveCredit(fixture->Tcp, &listener.Ref));
    OpenSocket(fixture, &closed);
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketReceiveCredit(fixture->Tcp, &closed.Ref));
    ActiveOpen(fixture, &socket, &connection);
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    CompleteActive(fixture, &socket, &connection);
    stale = closed.Ref;
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &closed.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    CHECK_STATUS(OS_ENOENT, NetTcpSocketReceiveCredit(fixture->Tcp, &stale));
    CHECK_OK(NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    CHECK(Record(fixture, &socket.Ref)->PassWork == NET_TCP_PASS_WINDOW && fixture->SentCount == 0);
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CHECK(fixture->SentCount == 0);
    fixture->Tcp->State = NET_TCP_MODULE_QUIESCED;
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    fixture->Tcp->State = NET_TCP_MODULE_RUNNING;
    // A broken buffer found by the window check resets the connection.
    socket.SpaceStatus = OS_ELINKINVAL;
    CHECK_OK(NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    CHECK(socket.EventCount == 1);
    NetTcpOnPassEnd(fixture->Tcp, fixture->Now);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == RST);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ELINKINVAL);
    Stop(fixture);
}

// Text in the SYN-ACK is taken once the connection is established.
static void
TestReceiveInSynAck(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    PeerSegment_t segment;

    ActiveOpen(fixture, &socket, &connection);
    segment = On(&connection, PEER_ISN, connection.OurNext, SYN | ACK);
    segment.TextLength = 50;
    Send(fixture, &segment);
    connection.PeerNext = PEER_ISN + 51;
    CheckAck(fixture, &connection, SOCKET_SPACE - 50);
    CheckEvent(&socket, 0, NET_TCP_EVENT_CONNECTED, OS_EOK);
    CHECK(socket.EventCommitted[0] == 0 && socket.Committed == 50);
    socket.ReceiveBase = PEER_ISN + 1;
    ReadBytes(&socket, 50);
    Stop(fixture);
}

// Text with the acknowledgment that ends the handshake of a listener's
// connection is taken after ACCEPTABLE.
static void
TestReceiveWithHandshakeAck(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t listener;
    TestSocket_t child;
    Connection_t connection;

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    SendText(fixture, &connection, connection.PeerNext, 30, PSH);
    CHECK(State(fixture, &child) == NET_TCP_STATE_ESTABLISHED && fixture->SentCount == 0);
    CheckEvent(&child, 0, NET_TCP_EVENT_ACCEPTABLE, OS_EOK);
    CHECK(child.EventCommitted[0] == 0 && child.Committed == 30);
    child.ReceiveBase = connection.PeerNext;
    ReadBytes(&child, 30);
    Stop(fixture);
}

// Text after the layer closed the socket cannot be read: a reset ends the
// connection (RFC 1122 section 4.2.2.13). A socket that only shut down its
// send side still reads.
static void
TestReceiveAfterClose(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    Expected_t   expected;
    uint32_t     calls;

    Established(fixture, &socket, &connection);
    CHECK_STATUS(OS_EINPROGRESS, NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    calls = socket.DataCalls;
    SendText(fixture, &connection, connection.PeerNext, 10, 0);
    expected = (Expected_t) {
        .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.OurNext + 1,
        .Flags = RST
    };
    CHECK(fixture->SentCount == 1);
    CheckSent(fixture, 0, &expected);
    CheckEvent(&socket, socket.EventCount - 1, NET_TCP_EVENT_RELEASED, OS_ECONNABORTED);
    CHECK(socket.DataCalls == calls && Stats(fixture).TextAfterClose == 1 && Stats(fixture).Sockets == 0);
    Stop(fixture);

    // A record without a socket in FIN-WAIT-2 is freed without an event.
    fixture = Start();
    Established(fixture, &socket, &connection);
    CHECK_STATUS(OS_EINPROGRESS, NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    EndPass(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext + 1, ACK);
    CHECK(socket.EventCount == 2 && Stats(fixture).Sockets == 1);
    ClearSent(fixture);
    connection.OurNext++;
    SendText(fixture, &connection, connection.PeerNext, 10, 0);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == RST);
    CHECK(socket.EventCount == 2 && Stats(fixture).Sockets == 0 && Stats(fixture).TextAfterClose == 1);
    Stop(fixture);

    // After a shutdown the text is read, in FIN-WAIT-1 and in FIN-WAIT-2.
    fixture = Start();
    Established(fixture, &socket, &connection);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    SendText(fixture, &connection, connection.PeerNext, 10, 0);
    CHECK(socket.Committed == 10 && State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_1);
    connection.OurNext++;
    SendText(fixture, &connection, connection.PeerNext + 10, 10, 0);
    CHECK(socket.Committed == 20 && State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_2);
    CHECK(Stats(fixture).TextAfterClose == 0);
    ReadBytes(&socket, 20);
    Stop(fixture);
}

// A broken receive buffer resets the connection with its error: ReceiveSpans
// in order and out of order, a span count or span lengths that cannot be,
// and ReceiveCommit.
static void
TestReceiveBrokenBuffer(void)
{
    static const uint32_t cases = 5;
    Fixture_t*            fixture;
    TestSocket_t          socket;
    Connection_t          connection;
    Expected_t            expected;
    oserr_t               status;
    uint32_t              i;

    for (i = 0; i < cases; i++) {
        fixture = Start();
        Established(fixture, &socket, &connection);
        status = OS_ELINKINVAL;
        if (i == 0 || i == 1) {
            socket.SpansStatus = OS_ELINKINVAL;
        } else if (i == 2) {
            socket.SpanCountLie = NET_TCP_MAX_SPANS + 1;
            status = OS_EPROTOCOL;
        } else if (i == 3) {
            socket.SpanLengthLie = 1;
            status = OS_EPROTOCOL;
        } else {
            socket.CommitStatus = OS_ELINKINVAL;
        }
        SendText(fixture, &connection, connection.PeerNext + (i == 1 ? 10 : 0), 10, 0);
        expected = (Expected_t) {
            .SourcePort = connection.LocalPort, .DestinationPort = PEER_PORT, .Sequence = connection.OurNext,
            .Flags = RST
        };
        CHECK(fixture->SentCount == 1);
        CheckSent(fixture, 0, &expected);
        CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, status);
        CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSED && LastError(fixture, &socket) == status);
        Stop(fixture);
    }
}

// Text, held ranges and a held FIN across the wrap of the sequence numbers.
static void
TestReceiveSequenceWrap(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    PeerSegment_t   segment;
    uint32_t        base = 0xFFFFFF01U;

    ActiveOpen(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    segment = On(&connection, base - 1, connection.OurNext, SYN | ACK);
    Send(fixture, &segment);
    socket.ReceiveBase = base;
    ClearSent(fixture);
    SendText(fixture, &connection, base + 400, 100, FIN);
    SendText(fixture, &connection, base + 200, 100, 0);
    CHECK(record->HeldCount == 2 && record->Held[0].First == base + 200 && record->Held[1].End == base + 500);
    SendText(fixture, &connection, base + 300, 100, 0);
    CHECK(record->HeldCount == 1 && record->Held[0].End == base + 500 && record->PeerFinSequence == base + 500);
    ClearSent(fixture);
    SendText(fixture, &connection, base, 200, 0);
    connection.PeerNext = base + 501;
    CheckAck(fixture, &connection, SOCKET_SPACE - 500);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT && record->ReceiveNext == base + 501);
    CHECK(record->ReceiveNext < 0x200);
    CHECK(socket.Rewrites == 0);
    ReadBytes(&socket, 500);
    Stop(fixture);
}

// A delayed acknowledgment keeps its first deadline when more text comes,
// and then covers all of it.
static void
TestReceiveDelayedDeadline(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint64_t     deadline;

    Established(fixture, &socket, &connection);
    SendText(fixture, &connection, connection.PeerNext, 10, 0);
    deadline = Record(fixture, &socket.Ref)->AckDeadline;
    Advance(fixture, 30 * MILLISECOND);
    SendText(fixture, &connection, connection.PeerNext + 10, 10, 0);
    CHECK(Record(fixture, &socket.Ref)->AckDeadline == deadline && fixture->SentCount == 0);
    Advance(fixture, 10 * MILLISECOND);
    connection.PeerNext += 20;
    CheckAck(fixture, &connection, SOCKET_SPACE - 20);
    ReadBytes(&socket, 20);
    Stop(fixture);
}

/**
 * Sent text and retransmission (stage T3).
 */

// An acknowledgment of the peer with a window of its choice.
static void
PeerAck(Fixture_t* fixture, const Connection_t* connection, uint32_t acknowledgment, uint16_t window)
{
    PeerSegment_t segment = On(connection, connection->PeerNext, acknowledgment, ACK);

    segment.Window = window;
    Send(fixture, &segment);
}

static void
SendReady(Fixture_t* fixture, TestSocket_t* socket)
{
    CHECK_OK(NetTcpSocketSendReady(fixture->Tcp, &socket->Ref));
    EndPass(fixture);
}

// Reports every transmit, also those that the reports lead to, until the
// stack sends nothing more.
static void
CompleteAll(Fixture_t* fixture)
{
    while (fixture->Finished < fixture->SentCount) {
        FinishTransmits(fixture);
    }
}

// An established connection with a round trip sample of 100 ms, so the
// retransmission time is 300 ms, and a window of the peer of its choice.
static void
EstablishedWindow(Fixture_t* fixture, TestSocket_t* socket, Connection_t* connection, uint16_t window)
{
    ActiveOpen(fixture, socket, connection);
    fixture->Now += 100 * MILLISECOND;
    CompleteActive(fixture, socket, connection);
    if (window != PEER_WINDOW) {
        PeerAck(fixture, connection, connection->OurNext, window);
        CHECK(fixture->SentCount == 0);
    }
}

// Checks every byte of a sent data segment: the header as CheckSent does,
// and the text, which must be the bytes the client wrote at those places of
// its stream.
static void
CheckData(Fixture_t* fixture, uint32_t index, const Connection_t* connection, uint32_t sequence, uint32_t length,
          uint8_t flags, uint16_t window)
{
    SentFrame_t*   sent = &fixture->Sent[index];
    const uint8_t* ip = &sent->Bytes[ETHERNET_SIZE];
    const uint8_t* tcp = &sent->Bytes[TCP_START];
    uint32_t       i;

    CHECK(index < fixture->SentCount);
    CHECK(sent->Length == TCP_START + TCP_SIZE + length);
    CHECK(ReadBe16(&ip[2]) == IPV4_SIZE + TCP_SIZE + length && ip[8] == TEST_HOP_LIMIT);
    CHECK(ReadBe16(&tcp[0]) == connection->LocalPort && ReadBe16(&tcp[2]) == connection->RemotePort);
    CHECK(ReadBe32(&tcp[4]) == sequence);
    CHECK(ReadBe32(&tcp[8]) == connection->PeerNext);
    CHECK(tcp[12] == 0x50 && tcp[13] == flags && ReadBe16(&tcp[14]) == window);
    for (i = 0; i < length; i++) {
        CHECK(tcp[TCP_SIZE + i] == OurByte(sequence + i - (connection->Iss + 1)));
    }
    CHECK(ReadBe16(&tcp[16]) == PseudoSum(g_ourAddress, g_peerAddress, TCP_SIZE + length));
    CHECK(FillChecksum(sent) == TcpChecksum(g_ourAddress, g_peerAddress, tcp, TCP_SIZE + length));
}

// The call checks its socket, only marks it, and sends at the end of the
// pass.
static void
TestSendReady(void)
{
    Fixture_t*        fixture = Start();
    TestSocket_t      socket;
    TestSocket_t      closed;
    TestSocket_t      listener;
    Connection_t      connection;
    NetTcpSocketRef_t stale;

    Listen(fixture, &listener, TEST_BACKLOG);
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketSendReady(NULL, &listener.Ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetTcpSocketSendReady(fixture->Tcp, NULL));
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketSendReady(fixture->Tcp, &listener.Ref));
    OpenSocket(fixture, &closed);
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketSendReady(fixture->Tcp, &closed.Ref));
    stale = closed.Ref;
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &closed.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    CHECK_STATUS(OS_ENOENT, NetTcpSocketSendReady(fixture->Tcp, &stale));

    Established(fixture, &socket, &connection);
    WriteBytes(&socket, 100);
    CHECK_OK(NetTcpSocketSendReady(fixture->Tcp, &socket.Ref));
    CHECK(fixture->SentCount == 0 && socket.SendLengthCalls == 1 && socket.DataCalls == 0);
    CHECK(Record(fixture, &socket.Ref)->PassWork == NET_TCP_PASS_SEND);
    EndPass(fixture);
    CHECK(fixture->SentCount == 1 && socket.SendLengthCalls == 2);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE);
    fixture->Tcp->State = NET_TCP_MODULE_QUIESCED;
    CHECK_STATUS(OS_ENOTCONNECTED, NetTcpSocketSendReady(fixture->Tcp, &socket.Ref));
    fixture->Tcp->State = NET_TCP_MODULE_RUNNING;
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    CHECK_STATUS(OS_EPIPE, NetTcpSocketSendReady(fixture->Tcp, &socket.Ref));
    Stop(fixture);
}

// The first window holds 10 segments of the MSS of the peer (RFC 6928), and
// at most 4 data segments of a connection are on their way.
static void
TestSendFirstWindow(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        i;

    EstablishedWindow(fixture, &socket, &connection, 60000);
    record = Record(fixture, &socket.Ref);
    CHECK(record->CongestionWindow == 10 * PEER_MSS && record->SlowStartThreshold == 0x7FFFFFFFU);
    WriteBytes(&socket, 14000);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 4 && record->DataSegmentsInFlight == 4);
    CHECK(record->SendBlock == NET_TCP_SEND_BLOCK_SEGMENTS);
    CompleteAll(fixture);
    CHECK(fixture->SentCount == 10 && record->SendBlock == NET_TCP_SEND_BLOCK_NONE);
    for (i = 0; i < 10; i++) {
        CheckData(fixture, i, &connection, connection.OurNext + i * PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    }
    CHECK(socket.SendSpansCalls == 10 && socket.SendSpansBytes == 10 * PEER_MSS);
    CHECK(Stats(fixture).BytesSent == 10 * PEER_MSS && Stats(fixture).BytesResent == 0);
    Stop(fixture);
}

// The first window is at most max(2 segments, 14600 bytes), and one segment
// when the SYN went more than twice. A tiny MSS of the peer is raised to
// MinSendMss.
static void
TestSendWindowStart(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture;
    TestSocket_t   socket;
    TestSocket_t   listener;
    TestSocket_t   child;
    Connection_t   connection;
    PeerSegment_t  segment;
    NetAddress_t   peer = V4(g_peerAddress);
    NetPortTuple_t tuple;
    uint32_t       i;

    g_adapterMtu = 9000;
    fixture = StartWith(&config, true);
    OpenSocket(fixture, &socket);
    CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
    CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
    memset(&connection, 0, sizeof(connection));
    connection.LocalPort = tuple.LocalPort;
    connection.RemotePort = PEER_PORT;
    connection.OurNext = Record(fixture, &socket.Ref)->SendNext;
    segment = On(&connection, PEER_ISN, connection.OurNext, SYN | ACK);
    segment.Mss = 8000;
    Send(fixture, &segment);
    CHECK(Record(fixture, &socket.Ref)->SendMss == 8000);
    CHECK(Record(fixture, &socket.Ref)->CongestionWindow == 16000);
    Stop(fixture);
    ResetStackSettings();

    for (i = 1; i <= 2; i++) {
        fixture = Start();
        ActiveOpen(fixture, &socket, &connection);
        Advance(fixture, SECOND);
        if (i == 2) {
            Advance(fixture, 2 * SECOND);
        }
        ClearSent(fixture);
        CompleteActive(fixture, &socket, &connection);
        CHECK(Record(fixture, &socket.Ref)->HandshakeRetries == i);
        CHECK(Record(fixture, &socket.Ref)->CongestionWindow == (i == 1 ? 10 * PEER_MSS : PEER_MSS));
        CHECK(Record(fixture, &socket.Ref)->RetransmitTimeout == 3 * SECOND);
        Stop(fixture);
    }

    fixture = Start();
    ActiveOpen(fixture, &socket, &connection);
    segment = On(&connection, PEER_ISN, connection.OurNext, SYN | ACK);
    segment.Mss = 20;
    Send(fixture, &segment);
    CHECK(Record(fixture, &socket.Ref)->SendMss == 48);
    Listen(fixture, &listener, TEST_BACKLOG);
    segment = (PeerSegment_t) {
        .SourcePort = 7100, .DestinationPort = LISTEN_PORT, .Sequence = PEER_ISN, .Flags = SYN,
        .Window = PEER_WINDOW, .Mss = 10
    };
    Send(fixture, &segment);
    OpenIncoming(fixture, &listener, &child, 7100, PEER_ISN, &connection);
    CHECK(Record(fixture, &child.Ref)->SendMss == 48);
    Stop(fixture);
}

// The window of the peer limits what is in flight, and a segment smaller
// than the MSS that the window cuts off waits.
static void
TestSendPeerWindow(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    EstablishedWindow(fixture, &socket, &connection, 3000);
    WriteBytes(&socket, 6000);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 2);
    CheckData(fixture, 1, &connection, connection.OurNext + PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    ClearSent(fixture);
    connection.OurNext += 2 * PEER_MSS;
    PeerAck(fixture, &connection, connection.OurNext, 3000);
    CHECK(fixture->SentCount == 2);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK, SOCKET_SPACE);
    ClearSent(fixture);
    // A larger window lets the rest go.
    PeerAck(fixture, &connection, connection.OurNext, 8000);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 2 * PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);

    // A window smaller than a segment holds a small segment back also when
    // nothing is in flight.
    fixture = Start();
    EstablishedWindow(fixture, &socket, &connection, 500);
    WriteBytes(&socket, 1000);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 0);
    Stop(fixture);
}

// Slow start adds up to one segment per acknowledgment. Congestion
// avoidance adds one segment per window of acknowledged bytes.
static void
TestSendWindowGrowth(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, 60000);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 4 * PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 500, 60000);
    CHECK(record->CongestionWindow == 10 * PEER_MSS + 500);
    PeerAck(fixture, &connection, connection.OurNext + 500 + 2 * PEER_MSS, 60000);
    CHECK(record->CongestionWindow == 11 * PEER_MSS + 500);
    record->SlowStartThreshold = record->CongestionWindow;
    PeerAck(fixture, &connection, connection.OurNext + 4 * PEER_MSS, 60000);
    CHECK(record->CongestionWindow == 11 * PEER_MSS + 500 && record->AvoidanceBytes == 2 * PEER_MSS - 500);
    WriteBytes(&socket, 12 * PEER_MSS);
    SendReady(fixture, &socket);
    CompleteAll(fixture);
    // 11 segments fit the window of 13700 bytes. An acknowledgment that
    // reaches exactly one window of acknowledged bytes grows it.
    CHECK(socket.SendSpansBytes == 4 * PEER_MSS + 11 * PEER_MSS);
    PeerAck(fixture, &connection, connection.OurNext + 4 * PEER_MSS + 11800, 60000);
    CHECK(record->CongestionWindow == 12 * PEER_MSS + 500 && record->AvoidanceBytes == 0);
    // The window never passes its limit.
    record->SlowStartThreshold = NET_TCP_INITIAL_SLOW_START_THRESHOLD;
    record->CongestionWindow = NET_TCP_MAX_CONGESTION_WINDOW - 100;
    PeerAck(fixture, &connection, connection.OurNext + 4 * PEER_MSS + 11 * PEER_MSS, 60000);
    CHECK(record->CongestionWindow == NET_TCP_MAX_CONGESTION_WINDOW);
    Stop(fixture);
}

// The Nagle rule: a small segment goes when nothing is in flight, and waits
// while earlier bytes are not acknowledged. A full segment always goes.
static void
TestSendNagle(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    WriteBytes(&socket, 10);
    SendReady(fixture, &socket);
    CheckData(fixture, 0, &connection, connection.OurNext, 10, ACK | PSH, SOCKET_SPACE);
    ClearSent(fixture);
    WriteBytes(&socket, 10);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 0);
    WriteBytes(&socket, PEER_MSS + 100);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 10, PEER_MSS, ACK, SOCKET_SPACE);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 10 + PEER_MSS, PEER_WINDOW);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 10 + PEER_MSS, 110, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// A data segment that waits for the link address of the gateway is copied once.
// Nothing more is sent until it ended, and an acknowledgment waits for the
// delayed acknowledgment time.
static void
TestSendWaitsForNeighbor(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    UseUnknownGateway(fixture);
    WriteBytes(&socket, 2 * PEER_MSS);
    SendReady(fixture, &socket);
    TakeGatewayRequest(fixture);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED && record->SegmentsInFlight == 1);
    CHECK(record->SendBlock == NET_TCP_SEND_BLOCK_NEIGHBOR && socket.SendSpansCalls == 1);
    CHECK(Stats(fixture).DataSegmentsCopied == 1);
    // Text of the peer asks for an acknowledgment at once.
    SendText(fixture, &connection, connection.PeerNext + 10, 10, 0);
    CHECK(fixture->SentCount == 0 && Stats(fixture).SegmentsAccepted == 3);
    CHECK(record->AckDeadline == fixture->Now + 40 * MILLISECOND);
    AnswerGateway(fixture);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(socket.SendSpansCalls == 1);
    // More bytes wait for the segment to end.
    WriteBytes(&socket, 10);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1 && socket.SendSpansCalls == 1);
    FinishTransmits(fixture);
    CHECK(fixture->SentCount == 2 && socket.SendSpansCalls == 2);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_NONE && record->AckDeadline == NET_TIME_NONE);
    CheckData(fixture, 1, &connection, connection.OurNext + PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    Stop(fixture);

    // The connection waits until all its segments have ended. The end of one that
    // left before sends nothing.
    fixture = Start();
    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    UseUnknownGateway(fixture);
    WriteBytes(&socket, 2 * PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 2 && record->DataSegmentsInFlight == 2);
    ClearSent(fixture);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED && record->DataSegmentsInFlight == 1);
    AnswerGateway(fixture);
    FinishTransmits(fixture);
    CHECK(fixture->SentCount == 2 && record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_NONE);
    CheckData(fixture, 1, &connection, connection.OurNext + 2 * PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);

    // A segment that waits still leaves when its connection is reset, and the
    // reset follows it. Their ends find the record gone.
    fixture = Start();
    Established(fixture, &socket, &connection);
    UseUnknownGateway(fixture);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    TakeGatewayRequest(fixture);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_RESET, fixture->Now));
    CHECK(fixture->Tcp->PassFirst == NET_SLOT_NONE && Stats(fixture).SegmentsInFlight == 2);
    AnswerGateway(fixture);
    CHECK(fixture->SentCount == 2);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE);
    CHECK(fixture->Sent[1].Bytes[TCP_START + 13] == RST);
    ClearSent(fixture);
    CHECK(fixture->Tcp->PassFirst == NET_SLOT_NONE && Stats(fixture).SegmentsInFlight == 0);
    Stop(fixture);

    // A segment that still waits when the stack stops is dropped.
    fixture = Start();
    Established(fixture, &socket, &connection);
    UseUnknownGateway(fixture);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    CHECK(Stats(fixture).DataSegmentsCopied == 1 && Stats(fixture).SegmentsInFlight == 1);
    Stop(fixture);
}

// A connection that finds no place in the bridge waits, and the end of a
// segment of another connection lets it send. A record that ends stops waiting.
static void
TestSendNoRoom(void)
{
    Fixture_t*      fixture;
    TestSocket_t    first;
    TestSocket_t    second;
    Connection_t    one;
    Connection_t    two;
    NetTcpRecord_t* record;

    g_dataPlaces = 6;
    fixture = Start();
    Established(fixture, &first, &one);
    Established(fixture, &second, &two);
    record = Record(fixture, &second.Ref);
    WriteBytes(&first, 4 * PEER_MSS);
    SendReady(fixture, &first);
    CHECK(fixture->SentCount == 4);
    WriteBytes(&second, 100);
    SendReady(fixture, &second);
    CHECK(fixture->SentCount == 4 && record->SendBlock == NET_TCP_SEND_BLOCK_NO_ROOM);
    CHECK(fixture->Tcp->RecordsBlocked == 1 && Stats(fixture).SendsHeldBack == 1);
    FinishTransmits(fixture);
    CHECK(fixture->SentCount == 5 && fixture->Tcp->RecordsBlocked == 0);
    CheckData(fixture, 4, &two, two.OurNext, 100, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);

    fixture = Start();
    Established(fixture, &first, &one);
    Established(fixture, &second, &two);
    WriteBytes(&first, 4 * PEER_MSS);
    SendReady(fixture, &first);
    WriteBytes(&second, 100);
    SendReady(fixture, &second);
    CHECK(fixture->Tcp->RecordsBlocked == 1);
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &second.Ref, NET_TCP_CLOSE_RESET, fixture->Now));
    CHECK(fixture->Tcp->RecordsBlocked == 0);
    Stop(fixture);

    // A connection can use up the places itself.
    g_dataPlaces = 4;
    fixture = Start();
    Established(fixture, &first, &one);
    WriteBytes(&first, 4 * PEER_MSS);
    SendReady(fixture, &first);
    CHECK(fixture->SentCount == 2 && fixture->Tcp->RecordsBlocked == 1);
    CompleteAll(fixture);
    CHECK(fixture->SentCount == 4 && fixture->Tcp->RecordsBlocked == 0);
    CheckData(fixture, 3, &one, one.OurNext + 3 * PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
    ResetStackSettings();
}

// An acknowledgment gives the acknowledged bytes back with one SendConsume.
// The FIN takes no byte of the buffer.
static void
TestSendConsume(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    CHECK(socket.ConsumeCalls == 0);
    WriteBytes(&socket, 2 * PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 500, PEER_WINDOW);
    CHECK(socket.ConsumeCalls == 1 && socket.SendAcked == 500 && socket.SendHeld == 2 * PEER_MSS - 500);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 2 * PEER_MSS, 0, ACK | FIN, SOCKET_SPACE);
    PeerAck(fixture, &connection, connection.OurNext + 2 * PEER_MSS + 1, PEER_WINDOW);
    CHECK(socket.ConsumeCalls == 2 && socket.SendAcked == 2 * PEER_MSS && socket.SendHeld == 0);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_2);
    Stop(fixture);
}

// A send buffer that reports fewer bytes than are in flight cannot be, and
// the connection is reset with OS_EPROTOCOL.
static void
TestSendLengthTooSmall(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    // As many bytes as are in flight is fine.
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 0 && socket.EventCount == 1);
    socket.SendLengthLie = 1;
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == RST);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_EPROTOCOL);
    Stop(fixture);
}

// A broken send buffer resets the connection with its error: SendLength,
// SendSpans, spans that cannot be, and SendConsume.
static void
TestSendBrokenBuffer(void)
{
    static const uint32_t cases = 6;
    Fixture_t*            fixture;
    TestSocket_t          socket;
    Connection_t          connection;
    oserr_t               status;
    uint32_t              i;

    for (i = 0; i < cases; i++) {
        fixture = Start();
        Established(fixture, &socket, &connection);
        status = OS_ELINKINVAL;
        WriteBytes(&socket, 100);
        switch (i) {
            case 0: socket.SendLengthStatus = OS_ELINKINVAL; break;
            case 1: socket.SendSpansStatus = OS_ELINKINVAL; break;
            case 2: socket.SendSpanCountLie = NET_TCP_MAX_SPANS + 1; status = OS_EPROTOCOL; break;
            case 3: socket.SendSpanShort = 1; status = OS_EPROTOCOL; break;
            // The output engine reports a lack of room with the same code.
            case 4: socket.SendSpansStatus = OS_EBUSY; status = OS_EBUSY; break;
            default: socket.ConsumeStatus = OS_ELINKINVAL; break;
        }
        SendReady(fixture, &socket);
        if (i == cases - 1) {
            CHECK(fixture->SentCount == 1);
            ClearSent(fixture);
            PeerAck(fixture, &connection, connection.OurNext + 100, PEER_WINDOW);
        }
        CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == RST);
        CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, status);
        CHECK(Record(fixture, &socket.Ref)->RetransmitDeadline == NET_TIME_NONE);
        Stop(fixture);
    }
}

// The FIN follows the last byte, on the segment that holds it.
static void
TestSendFinAfterData(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint32_t     calls;

    Established(fixture, &socket, &connection);
    WriteBytes(&socket, 3000);
    calls = socket.SendLengthCalls;
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    CHECK(fixture->SentCount == 0 && socket.SendLengthCalls == calls);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_1);
    EndPass(fixture);
    CHECK(fixture->SentCount == 3);
    CheckData(fixture, 1, &connection, connection.OurNext + PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CheckData(fixture, 2, &connection, connection.OurNext + 2 * PEER_MSS, 3000 - 2 * PEER_MSS, ACK | PSH | FIN,
              SOCKET_SPACE);
    CHECK(Record(fixture, &socket.Ref)->FinSequence == connection.OurNext + 3000);
    // Bytes that appear after the FIN left are not sent.
    WriteBytes(&socket, 50);
    CHECK_STATUS(OS_EPIPE, NetTcpSocketSendReady(fixture->Tcp, &socket.Ref));
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 1000, PEER_WINDOW);
    CHECK(fixture->SentCount == 0 && socket.SendSpansCalls == 3);
    PeerAck(fixture, &connection, connection.OurNext + 3001, PEER_WINDOW);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_2 && socket.SendAcked == 3000);
    Stop(fixture);
}

// An orderly close sends the rest of the buffer and the FIN, and keeps the
// functions of the socket until the FIN is acknowledged.
static void
TestCloseWithData(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint32_t     calls;

    Established(fixture, &socket, &connection);
    WriteBytes(&socket, 2000);
    CHECK_STATUS(OS_EINPROGRESS, NetTcpSocketClose(fixture->Tcp, &socket.Ref, NET_TCP_CLOSE_ORDERLY, fixture->Now));
    CHECK(fixture->SentCount == 0);
    EndPass(fixture);
    CHECK(fixture->SentCount == 2);
    CheckData(fixture, 1, &connection, connection.OurNext + PEER_MSS, 2000 - PEER_MSS, ACK | PSH | FIN,
              SOCKET_SPACE);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 2001, PEER_WINDOW);
    CheckEvent(&socket, 1, NET_TCP_EVENT_RELEASED, OS_EOK);
    CHECK(socket.SendAcked == 2000);
    calls = socket.SendLengthCalls;
    Advance(fixture, SECOND);
    CHECK(socket.SendLengthCalls == calls);
    Stop(fixture);
}

// Bytes written during the handshake leave with the acknowledgment that ends
// it, in a data segment instead of a plain acknowledgment.
static void
TestSendDuringHandshake(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    TestSocket_t  listener;
    TestSocket_t  child;
    Connection_t  connection;
    PeerSegment_t segment;

    ActiveOpen(fixture, &socket, &connection);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 0 && socket.DataCalls == 0);
    segment = On(&connection, PEER_ISN, connection.OurNext, SYN | ACK);
    Send(fixture, &segment);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE);
    ClearSent(fixture);

    Listen(fixture, &listener, TEST_BACKLOG);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    WriteBytes(&child, 100);
    SendReady(fixture, &child);
    CHECK(fixture->SentCount == 0);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, ACK);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// Text of the peer and bytes to send in one pass: one data segment carries
// the acknowledgment, and no plain or delayed one follows.
static void
TestSendCarriesAck(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    WriteBytes(&socket, 100);
    QueueText(fixture, &connection, connection.PeerNext, 10, 0);
    CHECK_OK(NetTcpSocketSendReady(fixture->Tcp, &socket.Ref));
    Drain(fixture);
    connection.PeerNext += 10;
    CHECK(fixture->SentCount == 1 && Record(fixture, &socket.Ref)->AckDeadline == NET_TIME_NONE);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE - 10);
    Advance(fixture, 40 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    connection.OurNext += 100;
    // A delayed acknowledgment of an earlier pass is saved too.
    SendText(fixture, &connection, connection.PeerNext, 10, 0);
    connection.PeerNext += 10;
    CHECK(Record(fixture, &socket.Ref)->AckDeadline != NET_TIME_NONE);
    PeerAck(fixture, &connection, connection.OurNext, PEER_WINDOW);
    WriteBytes(&socket, 10);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1 && Record(fixture, &socket.Ref)->AckDeadline == NET_TIME_NONE);
    CheckData(fixture, 0, &connection, connection.OurNext, 10, ACK | PSH, SOCKET_SPACE - 20);
    Advance(fixture, 40 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    connection.OurNext += 10;
    // A data segment carries the window read in its pass, which grew after
    // the client read.
    QueueText(fixture, &connection, connection.PeerNext, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 1000, 1000, 0);
    Drain(fixture);
    connection.PeerNext += 2000;
    ClearSent(fixture);
    ReadBytes(&socket, 2020);
    WriteBytes(&socket, 10);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 10, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// A plain acknowledgment carries the right edge of the window of the peer
// as its sequence number when SND.NXT lies past it (Linux
// tcp_acceptable_seq).
static void
TestSendAckSequence(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 100, 50);
    SendText(fixture, &connection, connection.PeerNext + 10, 10, 0);
    connection.OurNext += 150;
    CheckAck(fixture, &connection, SOCKET_SPACE);
    Stop(fixture);
}

// The retransmission deadline sends the oldest segment again with a window
// of one segment, and the rest follows as acknowledgments open the window.
static void
TestRetransmitFirstSegment(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 3 * PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 3 && record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND);
    ClearSent(fixture);
    Advance(fixture, 300 * MILLISECOND - 1);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 1);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->CongestionWindow == PEER_MSS && record->SlowStartThreshold == 2 * PEER_MSS);
    CHECK(record->RetransmitTimeout == 600 * MILLISECOND && record->Retries == 1);
    CHECK(record->RetransmitDeadline == fixture->Now + 600 * MILLISECOND);
    CHECK(record->ResendNext == connection.OurNext + PEER_MSS);
    CHECK(record->ResendEnd == connection.OurNext + 3 * PEER_MSS);
    CHECK(Stats(fixture).Retransmissions == 1 && Stats(fixture).BytesResent == PEER_MSS);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, PEER_WINDOW);
    CHECK(fixture->SentCount == 2 && record->Retries == 0 && record->CongestionWindow == 2 * PEER_MSS);
    CheckData(fixture, 0, &connection, connection.OurNext + PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CheckData(fixture, 1, &connection, connection.OurNext + 2 * PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    CHECK(socket.SendSpansBytes == 6 * PEER_MSS && Stats(fixture).BytesResent == 3 * PEER_MSS);
    // No sample from bytes that were sent again (Karn's rule).
    CHECK(record->TimedSince == NET_TIME_NONE && record->RetransmitTimeout == 600 * MILLISECOND);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 3 * PEER_MSS, PEER_WINDOW);
    CHECK(record->RetransmitDeadline == NET_TIME_NONE && record->ResendNext == record->ResendEnd);
    Stop(fixture);
}

// A deadline that fires again doubles the time and keeps the slow start
// threshold. When the retries run out the connection fails.
static void
TestRetransmitGiveUp(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint64_t        wait = 300 * MILLISECOND;
    uint32_t        i;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 4 * PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    for (i = 1; i <= TEST_DATA_RETRIES; i++) {
        Advance(fixture, wait);
        CHECK(fixture->SentCount == 1 && record->Retries == i);
        // A larger window ends no backoff.
        if (i == 1) {
            PeerAck(fixture, &connection, connection.OurNext, PEER_WINDOW + 1000);
            CHECK(record->Retries == 1 && record->RetransmitDeadline == fixture->Now + 2 * wait);
        }
        CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK, SOCKET_SPACE);
        CHECK(record->SlowStartThreshold == 2 * PEER_MSS);
        ClearSent(fixture);
        wait *= 2;
    }
    Advance(fixture, wait);
    CHECK(fixture->SentCount == 0 && State(fixture, &socket) == NET_TCP_STATE_CLOSED);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ETIMEOUT);
    CHECK(Stats(fixture).RetriesExhausted == 1);
    Stop(fixture);
}

// Round trip samples come from one data segment at a time, when its last
// byte is acknowledged.
static void
TestRoundTripData(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 2 * PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(record->TimedSince == fixture->Now && record->TimedSequence == connection.OurNext + PEER_MSS - 1);
    ClearSent(fixture);
    fixture->Now += 50 * MILLISECOND;
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS - 1, PEER_WINDOW);
    CHECK(record->TimedSince != NET_TIME_NONE && record->RetransmitTimeout == 300 * MILLISECOND);
    // The deadline starts again for what is left (RFC 6298 section 5.3).
    CHECK(record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND);
    fixture->Now += 50 * MILLISECOND;
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, PEER_WINDOW);
    // SRTT 100 ms, RTTVAR 37.5 ms: RTO 250 ms.
    CHECK(record->TimedSince == NET_TIME_NONE && record->RetransmitTimeout == 250 * MILLISECOND);
    // The second segment was not timed. A new one is.
    PeerAck(fixture, &connection, connection.OurNext + 2 * PEER_MSS, PEER_WINDOW);
    CHECK(record->RetransmitTimeout == 250 * MILLISECOND && record->RetransmitDeadline == NET_TIME_NONE);
    WriteBytes(&socket, 10);
    SendReady(fixture, &socket);
    CHECK(record->TimedSequence == connection.OurNext + 2 * PEER_MSS + 9);
    Stop(fixture);
}

// A retransmission reads the send buffer again, so bytes that the client
// changed meanwhile go out changed.
static void
TestRetransmitChangedBytes(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    socket.SendRing[socket.SendHead + 5] ^= 0xFF;
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Length == TCP_START + TCP_SIZE + 100);
    CHECK(fixture->Sent[0].Bytes[TCP_START + TCP_SIZE + 5] == (uint8_t)(OurByte(5) ^ 0xFF));
    CHECK(fixture->Sent[0].Bytes[TCP_START + TCP_SIZE + 6] == OurByte(6));
    Stop(fixture);
}

// Acknowledgments, a finished segment and new bytes in one pass read the
// send buffer once.
static void
TestSendOncePerPass(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint8_t      frame[MAX_FRAME];
    PeerSegment_t segment;
    uint32_t     calls;

    Established(fixture, &socket, &connection);
    WriteBytes(&socket, 2 * PEER_MSS);
    SendReady(fixture, &socket);
    calls = socket.SendLengthCalls;
    segment = On(&connection, connection.PeerNext, connection.OurNext + 500, ACK);
    Queue(fixture, frame, MakeFrame(frame, &segment), 0, 0);
    segment = On(&connection, connection.PeerNext, connection.OurNext + PEER_MSS, ACK);
    Queue(fixture, frame, MakeFrame(frame, &segment), 0, 0);
    WriteBytes(&socket, 10);
    CHECK_OK(NetTcpSocketSendReady(fixture->Tcp, &socket.Ref));
    FinishTransmits(fixture);
    CHECK(socket.SendLengthCalls == calls + 1 && socket.ConsumeCalls == 2);
    Stop(fixture);
}

// A broken send buffer found at the end of the pass raises its event there,
// never inside a call of the layer.
static void
TestSendNoEventInCalls(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    socket.SendLengthStatus = OS_ELINKINVAL;
    CHECK_OK(NetTcpSocketSendReady(fixture->Tcp, &socket.Ref));
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    CHECK(socket.EventCount == 1 && fixture->SentCount == 0);
    EndPass(fixture);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ELINKINVAL);
    Stop(fixture);
}

// Text, acknowledgments and the FIN across the wrap of the sequence numbers.
static void
TestSendSequenceWrap(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        hash;

    hash = ExpectedIss(fixture, KEY_RANDOM, EPHEMERAL_FIRST, g_peerAddress, PEER_PORT, 0);
    fixture->Now = ((uint64_t)(0xFFFFFC00U - hash) + 0x100000000ULL * 1000) * 4000;
    Drain(fixture);
    ClearSent(fixture);
    LearnPeer(fixture);
    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    CHECK(connection.Iss == 0xFFFFFC00U);
    WriteBytes(&socket, 2000);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 2);
    CheckData(fixture, 1, &connection, connection.OurNext + PEER_MSS, 2000 - PEER_MSS, ACK | PSH | FIN,
              SOCKET_SPACE);
    CHECK(record->FinSequence == 0x3D1);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, PEER_WINDOW);
    CHECK(socket.SendAcked == PEER_MSS);
    PeerAck(fixture, &connection, connection.OurNext + 2001, PEER_WINDOW);
    CHECK(socket.SendAcked == 2000 && State(fixture, &socket) == NET_TCP_STATE_FIN_WAIT_2);
    Stop(fixture);
}

// A credit mark next to a delayed acknowledgment of the same pass sends
// nothing: the delayed acknowledgment goes at its deadline with the new
// window.
static void
TestReceiveCreditAfterDelayed(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint32_t     calls;

    Established(fixture, &socket, &connection);
    QueueText(fixture, &connection, connection.PeerNext, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 1000, 1000, 0);
    Drain(fixture);
    connection.PeerNext += 2000;
    CheckAck(fixture, &connection, SOCKET_SPACE - 2000);
    ClearSent(fixture);
    ReadBytes(&socket, 2000);
    calls = socket.SpaceCalls;
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_ACK_DELAYED);
    CHECK_OK(NetTcpSocketReceiveCredit(fixture->Tcp, &socket.Ref));
    EndPass(fixture);
    CHECK(fixture->SentCount == 0 && socket.SpaceCalls == calls);
    CHECK(Record(fixture, &socket.Ref)->AckDeadline == fixture->Now + 40 * MILLISECOND);
    Advance(fixture, 40 * MILLISECOND);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    Stop(fixture);
}

// Data leaves in CLOSE-WAIT, after the FIN of the peer.
static void
TestSendInCloseWait(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, FIN | ACK);
    connection.PeerNext++;
    ClearSent(fixture);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSE_WAIT && fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// The FIN needs one sequence number of window like a byte, also when it is
// sent again.
static void
TestSendFinWindow(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    EstablishedWindow(fixture, &socket, &connection, PEER_MSS);
    WriteBytes(&socket, PEER_MSS);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, PEER_MSS);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + PEER_MSS, 0, ACK | FIN, SOCKET_SPACE);
    Stop(fixture);

    // Sent again after a timeout: the window of one segment takes the text,
    // and the FIN follows the acknowledgment.
    fixture = Start();
    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    WriteBytes(&socket, PEER_MSS);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK | PSH | FIN, SOCKET_SPACE);
    ClearSent(fixture);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, PEER_WINDOW);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + PEER_MSS, 0, ACK | FIN, SOCKET_SPACE);
    Stop(fixture);

    // In CLOSING the FIN is sent again like in FIN-WAIT-1.
    fixture = Start();
    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    ClearSent(fixture);
    SendOn(fixture, &connection, connection.PeerNext, connection.OurNext, FIN | ACK);
    connection.PeerNext++;
    CHECK(State(fixture, &socket) == NET_TCP_STATE_CLOSING);
    ClearSent(fixture);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 0, ACK | FIN, SOCKET_SPACE);
    Stop(fixture);
}

// Bytes that the peer acknowledged while they waited to be sent again are
// skipped.
static void
TestRetransmitSkipsAcknowledged(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 3 * PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    Advance(fixture, 300 * MILLISECOND);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 2 * PEER_MSS, PEER_WINDOW);
    CHECK(fixture->SentCount == 1 && record->ResendNext == record->ResendEnd);
    CheckData(fixture, 0, &connection, connection.OurNext + 2 * PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// A connection that finds the adapter full, while no segment of TCP is in
// flight, tries again at its deadline. That try counts no loss.
static void
TestSendNoRoomDeadline(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    fixture->TxBusy = true;
    WriteBytes(&socket, 3000);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 0 && record->SendBlock == NET_TCP_SEND_BLOCK_NO_ROOM);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS);
    CHECK(Stats(fixture).SegmentsInFlight == 0);
    CHECK(record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND);
    fixture->TxBusy = false;
    Drain(fixture);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 300 * MILLISECOND);
    // Two full segments. The rest waits for them by the Nagle rule.
    CHECK(fixture->SentCount == 2 && fixture->Tcp->RecordsBlocked == 0);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK, SOCKET_SPACE);
    CheckData(fixture, 1, &connection, connection.OurNext + PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->Retries == 0 && record->CongestionWindow == 10 * PEER_MSS);
    CHECK(Stats(fixture).Retransmissions == 0 && record->RetransmitTimeout == 300 * MILLISECOND);
    Stop(fixture);
}

// A deadline that fires while a data segment waits for the link address counts a
// retry and doubles the time, but sends nothing more.
static void
TestRetransmitWaiting(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint64_t        accepted;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    UseUnknownGateway(fixture);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    TakeGatewayRequest(fixture);
    accepted = Stats(fixture).SegmentsAccepted;
    Advance(fixture, 300 * MILLISECOND);
    CHECK(record->Retries == 1 && record->RetransmitTimeout == 600 * MILLISECOND);
    CHECK(Stats(fixture).SegmentsAccepted == accepted && fixture->SentCount == 0);
    // The window closes before the segment ends, so nothing can be sent again
    // then. The deadline still runs and sends a probe.
    PeerAck(fixture, &connection, connection.OurNext, 0);
    AnswerGateway(fixture);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    CHECK(record->RetransmitDeadline != NET_TIME_NONE);
    ClearSent(fixture);
    Advance(fixture, record->RetransmitDeadline - fixture->Now);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    ClearSent(fixture);
    // The byte of the probe was not taken, so an open window gets the whole
    // segment.
    PeerAck(fixture, &connection, connection.OurNext, PEER_WINDOW);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// A deadline that fires against a window of zero sends a probe of one byte
// and counts no retry. A peer that answers keeps the connection open, one
// that answers nothing for RetransmitMaxNanoseconds ends it.
static void
TestRetransmitZeroWindow(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint64_t        lastAck;
    uint32_t        i;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    CHECK(record->TimedSince != NET_TIME_NONE);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    // Karn's rule: a byte that was sent twice gives no sample.
    CHECK(record->TimedSince == NET_TIME_NONE);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_PERSIST && record->Retries == 1);
    CHECK(record->RetransmitTimeout == 300 * MILLISECOND);
    CHECK(record->RetransmitDeadline == fixture->Now + 600 * MILLISECOND);
    CHECK(Stats(fixture).WindowProbes == 1 && Stats(fixture).Retransmissions == 0);
    CHECK(record->DuplicateAcks == 0);
    ClearSent(fixture);
    // Answered probes, far more than DataRetries of them.
    for (i = 0; i < 2 * TEST_DATA_RETRIES + 4; i++) {
        PeerAck(fixture, &connection, connection.OurNext, 0);
        Advance(fixture, record->RetransmitDeadline - fixture->Now);
        CHECK(fixture->SentCount == 1 && State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
        ClearSent(fixture);
        LearnPeer(fixture);
    }
    CHECK(record->DuplicateAcks == 0 && Stats(fixture).FastRetransmits == 0);
    // No answer any more.
    lastAck = record->PeerSilentSince;
    for (i = 0; i < 10 && State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED; i++) {
        Advance(fixture, record->RetransmitDeadline - fixture->Now);
        ClearSent(fixture);
        LearnPeer(fixture);
    }
    CHECK(fixture->Now - lastAck > 120 * SECOND && fixture->Now - lastAck <= 240 * SECOND);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ETIMEOUT);
    CHECK(Stats(fixture).RetriesExhausted == 1);
    Stop(fixture);
}

// A window of zero with nothing in flight starts the persist timer. A probe
// is one new byte past the window, then the same byte again, and an opened
// window lets the rest go.
static void
TestSendPersist(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        timers;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    timers = TimerCount(fixture);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 0 && record->RetransmitUse == NET_TCP_RETRANSMIT_PERSIST);
    CHECK(record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND && TimerCount(fixture) == timers);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    CHECK(record->SendNext == connection.OurNext + 1 && Stats(fixture).BytesSent == 1);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    Advance(fixture, 600 * MILLISECOND - 1);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 1);
    CHECK(fixture->SentCount == 1 && Stats(fixture).WindowProbes == 2 && Stats(fixture).BytesResent == 1);
    // A probe that repeats a byte leaves the resend range empty.
    CHECK(record->ResendNext == record->ResendEnd);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    CHECK(TimerCount(fixture) == timers);
    ClearSent(fixture);
    // The window opens without an acknowledgment of the probe, whose byte the
    // peer dropped. The probe count ends and the byte goes again at once. The
    // other bytes are less than a segment and wait for it (Nagle).
    PeerAck(fixture, &connection, connection.OurNext, PEER_WINDOW);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS && record->Retries == 0);
    CHECK(record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND && fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    CHECK(Stats(fixture).BytesResent == 2 && Stats(fixture).Retransmissions == 0);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 1, PEER_WINDOW);
    CHECK(fixture->SentCount == 1 && record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS);
    CHECK(record->Retries == 0);
    CheckData(fixture, 0, &connection, connection.OurNext + 1, 99, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// A probe that the peer takes moves SND.UNA, and the next probe is the next
// byte.
static void
TestSendProbeTaken(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    Advance(fixture, 300 * MILLISECOND);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 1, 0);
    CHECK(socket.SendAcked == 1 && fixture->SentCount == 0);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 1, 1, ACK, SOCKET_SPACE);
    Stop(fixture);

    // A probe that holds the last byte carries PSH.
    fixture = Start();
    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    WriteBytes(&socket, 1);
    SendReady(fixture, &socket);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// A probe that is due in the pass in which an acknowledgment changes the
// window is dropped. With an open window the bytes leave as full segments,
// and with a window that stays zero the persist timer starts from new.
static void
TestSendProbeStale(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    WriteBytes(&socket, 1 + 3 * PEER_MSS);
    SendReady(fixture, &socket);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_PROBE);
    PeerAck(fixture, &connection, connection.OurNext + 1, 0);
    CHECK(fixture->SentCount == 0 && record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND);
    NetTcpMarkPass(fixture->Tcp, socket.Ref.Slot, NET_TCP_PASS_PROBE);
    PeerAck(fixture, &connection, connection.OurNext + 1, PEER_WINDOW);
    CHECK(fixture->SentCount == 3 && Stats(fixture).WindowProbes == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 1, PEER_MSS, ACK, SOCKET_SPACE);
    Stop(fixture);
}

// A probe obeys the same blocks as any segment: nothing leaves while a data
// segment waits for the link address, a full adapter lets it try again at the
// next deadline, and a send buffer that fails resets the connection.
static void
TestSendProbeBlocked(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint64_t        accepted;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    fixture->TxBusy = true;
    Advance(fixture, 300 * MILLISECOND);
    CHECK(record->SendBlock == NET_TCP_SEND_BLOCK_NO_ROOM && fixture->Tcp->RecordsBlocked == 1);
    CHECK(Stats(fixture).WindowProbes == 0 && record->SendNext == connection.OurNext);
    fixture->TxBusy = false;
    UseUnknownGateway(fixture);
    Advance(fixture, record->RetransmitDeadline - fixture->Now);
    TakeGatewayRequest(fixture);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED && fixture->Tcp->RecordsBlocked == 0);
    CHECK(Stats(fixture).WindowProbes == 1);
    accepted = Stats(fixture).SegmentsAccepted;
    Advance(fixture, record->RetransmitDeadline - fixture->Now);
    CHECK(record->SendBlock == NET_TCP_SEND_BLOCK_NEIGHBOR && Stats(fixture).SegmentsAccepted == accepted);
    ClearSent(fixture);
    AnswerGateway(fixture);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    ClearSent(fixture);
    socket.SendLengthStatus = OS_ELINKINVAL;
    Advance(fixture, record->RetransmitDeadline - fixture->Now);
    CHECK(fixture->SentCount == 1 && fixture->Sent[0].Bytes[TCP_START + 13] == RST);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ELINKINVAL);
    Stop(fixture);
}

// A connection that was idle for a long time with a window of zero is not
// taken for one whose peer is silent. The time counts from the persist timer.
static void
TestSendPersistAfterIdle(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;
    uint32_t     i;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    Advance(fixture, 3600 * SECOND);
    LearnPeer(fixture);
    ClearSent(fixture);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    for (i = 0; i < 3; i++) {
        Advance(fixture, (300 * MILLISECOND) << i);
        CHECK(fixture->SentCount == 1 && State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
        CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
        ClearSent(fixture);
    }
    Stop(fixture);
}

// Probes that the peer never answers end the connection after
// RetransmitMaxNanoseconds without an acknowledgment. Answered ones never do.
static void
TestProbesUnanswered(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint64_t        lastAck;
    uint32_t        i;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    for (i = 0; i < 20; i++) {
        Advance(fixture, record->RetransmitDeadline - fixture->Now);
        CHECK(fixture->SentCount == 1);
        ClearSent(fixture);
        PeerAck(fixture, &connection, connection.OurNext, 0);
        // The peer keeps its link address known over the long run.
        LearnPeer(fixture);
    }
    CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED && record->Retries == 20);
    CHECK(record->RetransmitDeadline == fixture->Now + 120 * SECOND);
    // A probe exactly RetransmitMaxNanoseconds after the last answer still
    // goes. The next one finds the peer silent for longer and ends.
    lastAck = fixture->Now;
    Advance(fixture, 120 * SECOND);
    CHECK(fixture->SentCount == 1 && State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
    ClearSent(fixture);
    LearnPeer(fixture);
    Advance(fixture, 120 * SECOND);
    CHECK(fixture->Now - lastAck == 240 * SECOND && State(fixture, &socket) == NET_TCP_STATE_CLOSED);
    CheckEvent(&socket, 1, NET_TCP_EVENT_ABORTED, OS_ETIMEOUT);
    Stop(fixture);
}

// A window too small for silly window avoidance holds a small segment back
// until the persist timer sends what it takes. Half the largest window of
// the peer is enough to send at once.
static void
TestSendSillyWindow(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    PeerSegment_t   segment;

    EstablishedWindow(fixture, &socket, &connection, 500);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 1000);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 0 && record->RetransmitUse == NET_TCP_RETRANSMIT_PERSIST);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1 && Stats(fixture).WindowProbes == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 500, ACK, SOCKET_SPACE);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS);
    CHECK(record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND);
    Stop(fixture);

    fixture = Start();
    ActiveOpen(fixture, &socket, &connection);
    segment = On(&connection, PEER_ISN, connection.OurNext, SYN | ACK);
    segment.Mss = PEER_MSS;
    segment.Window = 1000;
    Send(fixture, &segment);
    ClearSent(fixture);
    WriteBytes(&socket, 2000);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1000, ACK, SOCKET_SPACE);
    Stop(fixture);
}

// With a window of zero the FIN waits for the probe (RFC 9293 section
// 3.8.6.1), and is the probe when no byte is left.
static void
TestSendFinProbe(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 0, ACK | FIN, SOCKET_SPACE);
    CHECK(Record(fixture, &socket.Ref)->SendEnd == NET_TCP_SEND_END_FIN_SENT);
    ClearSent(fixture);
    // The FIN in flight is the probe that goes again.
    PeerAck(fixture, &connection, connection.OurNext, 0);
    Advance(fixture, 600 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 0, ACK | FIN, SOCKET_SPACE);
    Stop(fixture);

    // With text before the FIN in flight, the probe is the oldest byte.
    fixture = Start();
    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    WriteBytes(&socket, 100);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH | FIN, SOCKET_SPACE);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    Stop(fixture);
}

// Sends six segments with a large window and lets them all end in the
// engine, for the tests of duplicate acknowledgments.
static void
SixInFlight(Fixture_t* fixture, TestSocket_t* socket, Connection_t* connection)
{
    EstablishedWindow(fixture, socket, connection, 60000);
    WriteBytes(socket, 6 * PEER_MSS);
    SendReady(fixture, socket);
    CompleteAll(fixture);
    CHECK(fixture->SentCount == 6);
    ClearSent(fixture);
}

// Acknowledgments that are no duplicates by RFC 5681 section 2 are not
// counted: with text, with a new window, with a window of zero, of new data,
// or with nothing in flight.
static void
TestDuplicateAckRules(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    PeerSegment_t   segment;

    SixInFlight(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    PeerAck(fixture, &connection, connection.OurNext, 60000);
    CHECK(record->DuplicateAcks == 1);
    segment = Text(&connection, connection.PeerNext, 10, 0);
    segment.Window = 60000;
    Send(fixture, &segment);
    connection.PeerNext += 10;
    PeerAck(fixture, &connection, connection.OurNext, 61000);
    CHECK(record->DuplicateAcks == 1);
    PeerAck(fixture, &connection, connection.OurNext, 61000);
    CHECK(record->DuplicateAcks == 2);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 61000);
    CHECK(record->DuplicateAcks == 0);
    // An acknowledgment further back than SND.UNA, and a FIN of the peer.
    PeerAck(fixture, &connection, connection.OurNext + 500, 61000);
    CHECK(record->DuplicateAcks == 0);
    segment = On(&connection, connection.PeerNext, connection.OurNext + PEER_MSS, FIN | ACK);
    segment.Window = 61000;
    Send(fixture, &segment);
    connection.PeerNext++;
    CHECK(record->DuplicateAcks == 0);
    // Everything acknowledged: nothing is in flight any more.
    PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS, 61000);
    CHECK(record->SendUnacknowledged == record->SendNext);
    PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS, 61000);
    PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS, 61000);
    CHECK(record->DuplicateAcks == 0 && Stats(fixture).FastRetransmits == 0);
    Stop(fixture);
}

// Three duplicate acknowledgments send the missing segment again at once
// and start fast recovery. Each further duplicate opens the window by one
// segment, which lets new bytes go.
static void
TestFastRetransmit(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        i;

    SixInFlight(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    for (i = 0; i < 2; i++) {
        PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
        CHECK(fixture->SentCount == 0);
    }
    // Bytes counted in congestion avoidance do not count for the new window.
    record->AvoidanceBytes = 500;
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    CHECK(record->AvoidanceBytes == 0);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->Recovery == NET_TCP_RECOVERY_FAST && Stats(fixture).FastRetransmits == 1);
    CHECK(record->SlowStartThreshold == 5 * PEER_MSS / 2);
    CHECK(record->CongestionWindow == 5 * PEER_MSS / 2 + 3 * PEER_MSS);
    CHECK(record->RecoveryPoint == connection.OurNext + 6 * PEER_MSS - 1);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    CHECK(record->CongestionWindow == 5 * PEER_MSS / 2 + 4 * PEER_MSS);
    WriteBytes(&socket, 2 * PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 6 * PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    // The window stops at its limit.
    record->CongestionWindow = NET_TCP_MAX_CONGESTION_WINDOW;
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    CHECK(record->CongestionWindow == NET_TCP_MAX_CONGESTION_WINDOW);
    Stop(fixture);
}

// A fast retransmit ends the timing of a round trip (Karn's rule). Outside
// recovery "recover" follows SND.UNA, so it does not pass it again after 2
// GiB without a loss, when sequence numbers wrap.
static void
TestFastRetransmitLongRun(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        i;

    SixInFlight(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    // Almost 2 GiB since the last loss: the first acknowledgment is still
    // after "recover", the second one would not be any more.
    record->RecoveryPoint = connection.OurNext + PEER_MSS - 0x7FFFFFF0U;
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    PeerAck(fixture, &connection, connection.OurNext + 2 * PEER_MSS, 60000);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1 && record->TimedSince != NET_TIME_NONE);
    ClearSent(fixture);
    for (i = 0; i < 3; i++) {
        PeerAck(fixture, &connection, connection.OurNext + 2 * PEER_MSS, 60000);
    }
    CHECK(Stats(fixture).FastRetransmits == 1 && fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 2 * PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->TimedSince == NET_TIME_NONE);
    ClearSent(fixture);
    // The same holds for a repeated segment that waits for a link address.
    UseUnknownGateway(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 3 * PEER_MSS, 60000);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED);
    TakeGatewayRequest(fixture);
    AnswerGateway(fixture);
    CHECK(fixture->SentCount == 1 && record->Retries == 0);
    CheckData(fixture, 0, &connection, connection.OurNext + 3 * PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->TimedSince == NET_TIME_NONE);
    Stop(fixture);
}

// NewReno: a partial acknowledgment sends the next missing segment at once
// and deflates the window. Only the first one starts the deadline again. A
// full acknowledgment ends the recovery, and its duplicates start no second
// fast retransmit (RFC 6582).
static void
TestNewReno(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint64_t        deadline;
    uint32_t        window;
    uint32_t        i;

    SixInFlight(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    for (i = 0; i < 4; i++) {
        PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    }
    CHECK(record->Recovery == NET_TCP_RECOVERY_FAST);
    ClearSent(fixture);
    window = record->CongestionWindow;
    fixture->Now += 10 * MILLISECOND;
    PeerAck(fixture, &connection, connection.OurNext + 3 * PEER_MSS, 60000);
    CHECK(fixture->SentCount == 1 && Stats(fixture).PartialAckRetransmits == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 3 * PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->CongestionWindow == window - 2 * PEER_MSS + PEER_MSS);
    CHECK(record->RetransmitDeadline == fixture->Now + record->RetransmitTimeout);
    deadline = record->RetransmitDeadline;
    ClearSent(fixture);
    window = record->CongestionWindow;
    fixture->Now += 10 * MILLISECOND;
    PeerAck(fixture, &connection, connection.OurNext + 3 * PEER_MSS + 500, 60000);
    CHECK(fixture->SentCount == 1 && record->RetransmitDeadline == deadline);
    CHECK(record->CongestionWindow == window - 500);
    CheckData(fixture, 0, &connection, connection.OurNext + 3 * PEER_MSS + 500, PEER_MSS, ACK, SOCKET_SPACE);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS - 1, 60000);
    CHECK(record->Recovery == NET_TCP_RECOVERY_FAST);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS, 60000);
    CHECK(record->Recovery == NET_TCP_RECOVERY_NONE && record->CongestionWindow == 2 * PEER_MSS);
    ClearSent(fixture);
    // Duplicates at the point where recovery ended.
    WriteBytes(&socket, 2 * PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    for (i = 0; i < 3; i++) {
        PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS, 60000);
    }
    CHECK(Stats(fixture).FastRetransmits == 1 && record->Recovery == NET_TCP_RECOVERY_NONE);
    CHECK(record->DuplicateAcks == 3 && fixture->SentCount == 0);
    Stop(fixture);
}

// After a timeout the recovery lasts until what was in flight is
// acknowledged, and duplicates start no fast retransmit meanwhile.
static void
TestTimeoutRecovery(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        i;

    SixInFlight(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(record->Recovery == NET_TCP_RECOVERY_TIMEOUT);
    CHECK(record->RecoveryPoint == connection.OurNext + 6 * PEER_MSS - 1);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    CHECK(record->CongestionWindow == 2 * PEER_MSS);
    ClearSent(fixture);
    for (i = 0; i < 3; i++) {
        PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    }
    CHECK(Stats(fixture).FastRetransmits == 0 && record->Recovery == NET_TCP_RECOVERY_TIMEOUT);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS - 1, 60000);
    CHECK(record->Recovery == NET_TCP_RECOVERY_TIMEOUT);
    PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS, 60000);
    CHECK(record->Recovery == NET_TCP_RECOVERY_NONE);
    Stop(fixture);
}

// A connection that sent nothing for longer than its retransmission time
// starts again from the first window (RFC 5681 section 4.1). A shorter idle
// time keeps the window.
static void
TestRestartIdle(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, 60000);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
    record->CongestionWindow = 30000;
    fixture->Now += 10 * MILLISECOND;
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(record->CongestionWindow == 30000);
    ClearSent(fixture);
    // Exactly the retransmission time is not longer than it.
    PeerAck(fixture, &connection, connection.OurNext + 2 * PEER_MSS, 60000);
    record->CongestionWindow = 30000;
    fixture->Now = record->LastDataSent + record->RetransmitTimeout;
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(record->CongestionWindow == 30000);
    ClearSent(fixture);
    connection.OurNext += PEER_MSS;
    PeerAck(fixture, &connection, connection.OurNext + 2 * PEER_MSS, 60000);
    fixture->Now = record->LastDataSent + record->RetransmitTimeout + 1;
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(record->CongestionWindow == 10 * PEER_MSS);
    // A window below the first one stays.
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 3 * PEER_MSS, 60000);
    record->CongestionWindow = PEER_MSS;
    fixture->Now += record->RetransmitTimeout + 1;
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(record->CongestionWindow == PEER_MSS);
    Stop(fixture);
}

// The peer acknowledges every segment before the engine reports their ends,
// while the connection is at its limit of segments. The window is open, so no
// persist timer starts, and what is sent next and lost is retransmitted.
static void
TestSendAckBeforeCompletion(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, 60000);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 8 * PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 4 && record->SendBlock == NET_TCP_SEND_BLOCK_SEGMENTS);
    PeerAck(fixture, &connection, connection.OurNext + 4 * PEER_MSS, 60000);
    CHECK(fixture->SentCount == 4 && record->SendUnacknowledged == record->SendNext);
    // The deadline of the block runs, in case the segments are never reported
    // as sent.
    CHECK(record->SendBlock == NET_TCP_SEND_BLOCK_SEGMENTS && record->RetransmitDeadline != NET_TIME_NONE);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS);
    fixture->Now += 100 * MILLISECOND;
    FinishTransmits(fixture);
    // What is sent now has the full time.
    CHECK(record->RetransmitDeadline == fixture->Now + record->RetransmitTimeout);
    CHECK(fixture->SentCount == 8);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS);
    ClearSent(fixture);
    Advance(fixture, record->RetransmitTimeout);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 4 * PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(Stats(fixture).Retransmissions == 1 && Stats(fixture).WindowProbes == 0);
    Stop(fixture);
}

// A segment that leaves into an open window turns a persist deadline into
// one for segments. The test starts the persist timer itself, since the
// module does not start it here.
static void
TestSendEndsPersist(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, 60000);
    record = Record(fixture, &socket.Ref);
    NetTcpStartPersist(fixture->Tcp, socket.Ref.Slot, fixture->Now);
    Advance(fixture, 100 * MILLISECOND);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1 && record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS);
    CHECK(record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND);
    ClearSent(fixture);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1 && Stats(fixture).Retransmissions == 1 && Stats(fixture).WindowProbes == 0);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// A probe into an open window holds at most one full segment.
static void
TestSendProbeSize(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, 60000);
    record = Record(fixture, &socket.Ref);
    // 100 bytes more than a segment still fit the frame of the adapter.
    WriteBytes(&socket, PEER_MSS + 100);
    NetTcpStartPersist(fixture->Tcp, socket.Ref.Slot, fixture->Now);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1 && Stats(fixture).WindowProbes == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS);
    Stop(fixture);
}

// A window of zero that opens sends what is in flight again at once: the
// byte of a probe, then new bytes. It is no loss, so the congestion window
// and the threshold stay. A probe byte that the peer took is not sent again.
static void
TestWindowOpensAfterProbe(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        window;
    uint32_t        threshold;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    WriteBytes(&socket, 1 + 2 * PEER_MSS);
    SendReady(fixture, &socket);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    window = record->CongestionWindow;
    threshold = record->SlowStartThreshold;
    PeerAck(fixture, &connection, connection.OurNext, PEER_WINDOW);
    CHECK(fixture->SentCount == 3);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    CheckData(fixture, 1, &connection, connection.OurNext + 1, PEER_MSS, ACK, SOCKET_SPACE);
    CheckData(fixture, 2, &connection, connection.OurNext + 1 + PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    CHECK(record->CongestionWindow == window && record->SlowStartThreshold == threshold);
    CHECK(record->Recovery == NET_TCP_RECOVERY_NONE);
    CHECK(Stats(fixture).Retransmissions == 0 && Stats(fixture).BytesResent == 1);
    CHECK(record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 1 + 2 * PEER_MSS, PEER_WINDOW);
    CHECK(record->SendUnacknowledged == record->SendNext && fixture->SentCount == 0);
    Stop(fixture);

    fixture = Start();
    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    WriteBytes(&socket, 1 + 2 * PEER_MSS);
    SendReady(fixture, &socket);
    Advance(fixture, 300 * MILLISECOND);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 1, PEER_WINDOW);
    CHECK(fixture->SentCount == 2 && Stats(fixture).BytesResent == 0);
    CheckData(fixture, 0, &connection, connection.OurNext + 1, PEER_MSS, ACK, SOCKET_SPACE);
    CheckData(fixture, 1, &connection, connection.OurNext + 1 + PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// Segments that the window closed on go again from SND.UNA when it opens,
// as far as the window of the peer allows.
static void
TestWindowOpensOnFlight(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 3 * PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 3);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1 && record->RetransmitUse == NET_TCP_RETRANSMIT_PERSIST);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext, 2 * PEER_MSS);
    CHECK(fixture->SentCount == 2);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK, SOCKET_SPACE);
    CheckData(fixture, 1, &connection, connection.OurNext + PEER_MSS, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->SendNext == connection.OurNext + 3 * PEER_MSS);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS && record->CongestionWindow == 10 * PEER_MSS);
    CHECK(record->TimedSince == NET_TIME_NONE && Stats(fixture).Retransmissions == 0);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext + 2 * PEER_MSS, 2 * PEER_MSS);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext + 2 * PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// The window opens and closes again while a parked probe keeps anything from
// leaving. The probe in flight has a deadline all the time, so it is
// followed by the next probe.
static void
TestWindowClosesAgain(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    UseUnknownGateway(fixture);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED);
    TakeGatewayRequest(fixture);
    PeerAck(fixture, &connection, connection.OurNext, PEER_WINDOW);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    AnswerGateway(fixture);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    CHECK(record->RetransmitDeadline != NET_TIME_NONE);
    Advance(fixture, record->RetransmitDeadline - fixture->Now);
    CHECK(fixture->SentCount == 1 && Stats(fixture).WindowProbes == 2);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    // The end of the persist timer leaves the byte in flight with a deadline of
    // its own.
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_PERSIST && record->SendUnacknowledged != record->SendNext);
    NetTcpEndPersist(fixture->Tcp, socket.Ref.Slot, fixture->Now);
    CHECK(record->RetransmitUse == NET_TCP_RETRANSMIT_SEGMENTS && record->Retries == 0);
    CHECK(record->RetransmitDeadline == fixture->Now + record->RetransmitTimeout);
    Stop(fixture);
}

// A FIN that was sent as a probe, or that the window closed on, goes again
// when the window opens.
static void
TestWindowOpensOnFin(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext, PEER_WINDOW);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 0, ACK | FIN, SOCKET_SPACE);
    Stop(fixture);

    fixture = Start();
    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    WriteBytes(&socket, 100);
    CHECK_OK(NetTcpSocketShutdown(fixture->Tcp, &socket.Ref, fixture->Now));
    EndPass(fixture);
    CHECK(fixture->SentCount == 1);
    ClearSent(fixture);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    PeerAck(fixture, &connection, connection.OurNext, PEER_WINDOW);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH | FIN, SOCKET_SPACE);
    Stop(fixture);
}

// The first data segment after the handshake can have a fast retransmit.
static void
TestFastRetransmitFirst(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        i;

    SixInFlight(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    for (i = 0; i < 3; i++) {
        CHECK(fixture->SentCount == 0);
        PeerAck(fixture, &connection, connection.OurNext, 60000);
    }
    CHECK(fixture->SentCount == 1 && Stats(fixture).FastRetransmits == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, PEER_MSS, ACK, SOCKET_SPACE);
    CHECK(record->Recovery == NET_TCP_RECOVERY_FAST);
    Stop(fixture);
}

// The first partial acknowledgment of a second fast recovery starts the
// deadline again, as in the first recovery.
static void
TestNewRenoTwice(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        round;
    uint32_t        i;

    SixInFlight(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    for (round = 1; round <= 2; round++) {
        for (i = 0; i < 4; i++) {
            PeerAck(fixture, &connection, connection.OurNext + PEER_MSS, 60000);
        }
        CHECK(Stats(fixture).FastRetransmits == round);
        ClearSent(fixture);
        fixture->Now += 10 * MILLISECOND;
        PeerAck(fixture, &connection, connection.OurNext + 3 * PEER_MSS, 60000);
        CHECK(Stats(fixture).PartialAckRetransmits == round);
        CHECK(record->RetransmitDeadline == fixture->Now + record->RetransmitTimeout);
        ClearSent(fixture);
        PeerAck(fixture, &connection, connection.OurNext + 6 * PEER_MSS, 60000);
        CHECK(record->Recovery == NET_TCP_RECOVERY_NONE);
        if (round == 1) {
            connection.OurNext += 6 * PEER_MSS;
            record->CongestionWindow = 10 * PEER_MSS;
            WriteBytes(&socket, 6 * PEER_MSS);
            SendReady(fixture, &socket);
            CompleteAll(fixture);
            CHECK(fixture->SentCount == 6);
            ClearSent(fixture);
        }
    }
    Stop(fixture);
}

// Congestion avoidance keeps the bytes past one window: after one and a half
// windows, the rest counts for the next step.
static void
TestAvoidanceRest(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    SixInFlight(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    record->CongestionWindow = 2 * PEER_MSS;
    record->SlowStartThreshold = 2 * PEER_MSS;
    PeerAck(fixture, &connection, connection.OurNext + 3 * PEER_MSS, 60000);
    CHECK(record->CongestionWindow == 3 * PEER_MSS);
    PeerAck(fixture, &connection, connection.OurNext + 5 * PEER_MSS, 60000);
    CHECK(record->CongestionWindow == 4 * PEER_MSS);
    Stop(fixture);
}

// When the window closes after two retransmissions, the time to the next
// probe doubles once for the one probe, not for the retransmissions too.
static void
TestZeroWindowAfterRetries(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    Advance(fixture, 300 * MILLISECOND);
    Advance(fixture, 600 * MILLISECOND);
    CHECK(record->Retries == 2 && record->RetransmitTimeout == 1200 * MILLISECOND);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    ClearSent(fixture);
    Advance(fixture, 1200 * MILLISECOND);
    CHECK(fixture->SentCount == 1 && Stats(fixture).WindowProbes == 1);
    CHECK(record->RetransmitDeadline == fixture->Now + 2400 * MILLISECOND);
    Stop(fixture);
}

// A probe carries the receive window as it is in its pass, also when the
// client read since the last segment and the layer did not say so yet.
static void
TestSendProbeWindow(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    Connection_t  connection;
    PeerSegment_t segment;
    uint32_t      i;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    for (i = 0; i < 2; i++) {
        segment = Text(&connection, connection.PeerNext, 1000, 0);
        segment.Window = 0;
        Send(fixture, &segment);
        connection.PeerNext += 1000;
    }
    CheckAck(fixture, &connection, SOCKET_SPACE - 2000);
    ClearSent(fixture);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    ReadBytes(&socket, 2000);
    Advance(fixture, 300 * MILLISECOND);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    Stop(fixture);
}

// Waiting connections that the peer resets leave the list of the listener
// from its middle and from its end, and the others keep their order.
static void
TestWaitingListRemoval(void)
{
    NetTcpConfig_t   config = TestConfig();
    Fixture_t*       fixture;
    TestSocket_t     listener;
    NetTcpIncoming_t incoming;
    PeerSegment_t    segment = {
        .DestinationPort = LISTEN_PORT, .Sequence = PEER_ISN + 1, .Flags = RST, .Window = PEER_WINDOW
    };

    config.MaxBacklog = 4;
    fixture = StartWith(&config, true);
    Listen(fixture, &listener, 4);
    SendSyn(fixture, 7001, PEER_ISN);
    SendSyn(fixture, 7002, PEER_ISN);
    SendSyn(fixture, 7003, PEER_ISN);
    SendSyn(fixture, 7004, PEER_ISN);
    segment.SourcePort = 7002;
    Send(fixture, &segment);
    segment.SourcePort = 7004;
    Send(fixture, &segment);
    CHECK(Stats(fixture).Sockets == 3);
    SendSyn(fixture, 7005, PEER_ISN);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    CHECK(incoming.Tuple.RemotePort == 7001);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    CHECK(incoming.Tuple.RemotePort == 7003);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    CHECK(incoming.Tuple.RemotePort == 7005);
    CHECK_STATUS(OS_ENOENT, NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    Stop(fixture);
}

// A marked record that is freed before the end of the pass leaves the pass
// list from its middle, and the records around it still do their work.
static void
TestPassListRemoval(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t sockets[3];
    Connection_t connections[3];
    uint32_t     i;

    for (i = 0; i < 3; i++) {
        Established(fixture, &sockets[i], &connections[i]);
    }
    for (i = 0; i < 3; i++) {
        WriteBytes(&sockets[i], 100);
        CHECK_OK(NetTcpSocketSendReady(fixture->Tcp, &sockets[i].Ref));
    }
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &sockets[1].Ref, NET_TCP_CLOSE_RESET, fixture->Now));
    EndPass(fixture);
    CHECK(sockets[0].SendSpansBytes == 100 && sockets[2].SendSpansBytes == 100);
    CHECK(sockets[1].SendSpansBytes == 0 && fixture->Tcp->PassFirst == NET_SLOT_NONE);
    Stop(fixture);
}

// An incoming connection whose peer cannot be reached any more when the
// layer opens it is dropped, and gives its place in the backlog back.
static void
TestIncomingWithoutPath(void)
{
    Fixture_t*       fixture = Start();
    TestSocket_t     listener;
    TestSocket_t     child;
    NetTcpIncoming_t incoming;
    NetTcpHandlers_t handlers;
    NetRoute_t       route = {
        .Destination = { .Family = NET_FAMILY_IPV4, .Bytes = { 10, 0, 0, 0 } }, .PrefixLength = 24
    };

    Listen(fixture, &listener, 1);
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    CHECK_OK(NetTcpIncomingNext(fixture->Tcp, &listener.Ref, &incoming));
    route.Interface = fixture->Interface;
    CHECK_OK(NetRouteTableRemove(NetCoreGetRoutes(fixture->Core), &route));
    InitSocket(fixture, &child);
    handlers = Handlers(&child);
    CHECK_STATUS(OS_ENETUNREACH, NetTcpIncomingOpen(fixture->Tcp, &incoming.Ref, &handlers, fixture->Now));
    CHECK(Stats(fixture).Sockets == 1 && fixture->SentCount == 0 && child.EventCount == 0);
    SendSyn(fixture, PEER_PORT + 1, PEER_ISN);
    CHECK(Stats(fixture).Sockets == 2 && Stats(fixture).Dropped[NET_TCP_DROP_BACKLOG] == 0);
    Stop(fixture);
}

// Without a free entry in the timer queue no record is given out, neither to
// the layer nor to a SYN, and the slot of the record is free again.
static void
TestTimerQueueFull(void)
{
    Fixture_t*          fixture = Start();
    TestSocket_t        listener;
    TestSocket_t        sockets[TEST_SOCKETS - 1];
    NetModuleServices_t services;
    NetTimerEvent_t     event = { 0 };
    NetTimerRef_t       timers[32];
    NetTcpHandlers_t    handlers;
    NetTcpSocketRef_t   ref;
    uint32_t            count = 0;
    uint32_t            i;

    Listen(fixture, &listener, TEST_BACKLOG);
    NetCoreGetServices(fixture->Core, &services);
    while (count < 32 && NetTimerSchedule(services.Timers, fixture->Now + 3600 * SECOND, &event,
                                          &timers[count]) == OS_EOK) {
        count++;
    }
    CHECK(count < 32);
    InitSocket(fixture, &sockets[0]);
    handlers = Handlers(&sockets[0]);
    CHECK_STATUS(OS_EBUSY, NetTcpSocketOpen(fixture->Tcp, &handlers, &ref));
    SendSyn(fixture, PEER_PORT, PEER_ISN);
    CHECK(Stats(fixture).Dropped[NET_TCP_DROP_NO_RECORD] == 1 && Stats(fixture).Sockets == 1);
    for (i = 0; i < count; i++) {
        CHECK_OK(NetTimerCancel(services.Timers, &timers[i]));
    }
    for (i = 0; i < TEST_SOCKETS - 1; i++) {
        OpenSocket(fixture, &sockets[i]);
    }
    Stop(fixture);
}

// Text in a SYN is counted and not taken. The SYN-ACK acknowledges only the
// SYN, so the peer sends the text again.
static void
TestTextInSyn(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  listener;
    TestSocket_t  child;
    Connection_t  connection;
    PeerSegment_t segment = {
        .SourcePort = PEER_PORT, .DestinationPort = LISTEN_PORT, .Sequence = PEER_ISN, .Flags = SYN,
        .Window = PEER_WINDOW, .Mss = PEER_MSS, .TextLength = 10
    };

    Listen(fixture, &listener, TEST_BACKLOG);
    Send(fixture, &segment);
    CHECK(Stats(fixture).TextNotTaken == 1 && Stats(fixture).PassiveOpens == 1);
    OpenIncoming(fixture, &listener, &child, PEER_PORT, PEER_ISN, &connection);
    CHECK(child.DataCalls == 0);
    Stop(fixture);
}

// An acknowledgment that finds no room goes after the delayed acknowledgment
// time, with the values of then. One that waits for a link address leaves as it
// was built, and one with the newest values follows in the same way. Further
// ones do not join it on the neighbor entry.
static void
TestAckLater(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint64_t        accepted;

    Established(fixture, &socket, &connection);
    record = Record(fixture, &socket.Ref);
    fixture->TxBusy = true;
    QueueText(fixture, &connection, connection.PeerNext, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 1000, 1000, 0);
    Drain(fixture);
    connection.PeerNext += 2000;
    CHECK(fixture->SentCount == 0 && record->SegmentsInFlight == 0);
    CHECK(record->AckDeadline == fixture->Now + 40 * MILLISECOND);
    fixture->TxBusy = false;
    Advance(fixture, 40 * MILLISECOND - 1);
    CHECK(fixture->SentCount == 0);
    Advance(fixture, 1);
    CheckAck(fixture, &connection, SOCKET_SPACE - 2000);
    CHECK(record->AckDeadline == NET_TIME_NONE);
    ClearSent(fixture);

    ReadBytes(&socket, 2000);
    UseUnknownGateway(fixture);
    accepted = Stats(fixture).SegmentsAccepted;
    QueueText(fixture, &connection, connection.PeerNext, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 1000, 1000, 0);
    Drain(fixture);
    TakeGatewayRequest(fixture);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_QUEUED);
    CHECK(record->AckDeadline == fixture->Now + 40 * MILLISECOND);
    Advance(fixture, 50 * MILLISECOND);
    QueueText(fixture, &connection, connection.PeerNext + 2000, 1000, 0);
    QueueText(fixture, &connection, connection.PeerNext + 3000, 1000, 0);
    Drain(fixture);
    CHECK(Stats(fixture).SegmentsAccepted == accepted + 1);
    AnswerGateway(fixture);
    connection.PeerNext += 2000;
    CheckAck(fixture, &connection, SOCKET_SPACE - 2000);
    ClearSent(fixture);
    CHECK(fixture->SentCount == 0 && record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_NONE);
    Advance(fixture, 40 * MILLISECOND);
    connection.PeerNext += 2000;
    CheckAck(fixture, &connection, 0);
    Stop(fixture);
}

// A reset that finds no room is not counted as sent. The peer sends again and
// gets it then.
static void
TestResetRefused(void)
{
    Fixture_t*   fixture = Start();
    Connection_t connection = { .LocalPort = 9, .RemotePort = PEER_PORT };

    fixture->TxBusy = true;
    SendOn(fixture, &connection, 1, 1, ACK);
    CHECK(fixture->SentCount == 0 && Stats(fixture).ResetsSent == 0 && Stats(fixture).SegmentsRefused == 1);
    fixture->TxBusy = false;
    SendOn(fixture, &connection, 1, 1, ACK);
    CHECK(fixture->SentCount == 1 && Stats(fixture).ResetsSent == 1);
    Stop(fixture);
}

// Empty spans of a buffer are passed over, for received text and for a segment
// that is sent.
static void
TestEmptySpans(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Connection_t connection;

    Established(fixture, &socket, &connection);
    socket.EmptySpans = true;
    SendText(fixture, &connection, connection.PeerNext, 100, 0);
    connection.PeerNext += 100;
    CHECK(socket.Readable == 100);
    ReadBytes(&socket, 100);
    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE - 100);
    Stop(fixture);
}

// Sixteen segments to a closed port, from an address on the link that nobody
// answers for. Each gets a reset, which waits for the link address. They come
// 10 ms apart, so the rate limit lets every reset through.
static void
SendSilentResets(Fixture_t* fixture)
{
    PeerSegment_t segment = {
        .Source = g_silentAddress, .DestinationPort = 9, .Sequence = 1, .Acknowledgment = 1, .Flags = ACK,
        .Window = PEER_WINDOW
    };
    uint32_t      i;

    for (i = 0; i < 16; i++) {
        segment.SourcePort = (uint16_t)(5000 + i);
        Send(fixture, &segment);
        FinishTransmits(fixture);
        fixture->Now += 10 * MILLISECOND;
    }
    CHECK(Stats(fixture).ResetsSent == 16);
    ClearSent(fixture);
}

// Resets that wait for a silent neighbor hold back no other connection: its
// data and its acknowledgments leave in the pass that made them.
static void
TestSilentResets(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture;
    TestSocket_t   socket;
    Connection_t   connection;

    config.RepliesPerSecond = 100;
    config.ReplyBurst = 10;
    fixture = StartWith(&config, true);
    Established(fixture, &socket, &connection);
    SendSilentResets(fixture);

    // Text out of order is acknowledged at once.
    SendText(fixture, &connection, connection.PeerNext + 10, 10, 0);
    CheckAck(fixture, &connection, SOCKET_SPACE);
    ClearSent(fixture);

    WriteBytes(&socket, 100);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE);
    CHECK(Stats(fixture).SendsHeldBack == 0 && Stats(fixture).SegmentsRefused == 0);
    Stop(fixture);
}

// Counts the sent frames from a local port.
static uint32_t
FramesFrom(const Fixture_t* fixture, uint16_t localPort)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < fixture->SentCount; i++) {
        if (!IsArpRequest(&fixture->Sent[i]) && ReadBe16(&fixture->Sent[i].Bytes[TCP_START]) == localPort) {
            count++;
        }
    }
    return count;
}

// Five connections with more bytes than one segment send in one pass, through a
// gateway that is not known. Its entry holds four frames, so the fifth pushes
// the first one out. The pass ends there: the connection that lost its segment
// sends nothing more, and sends the segment again at its deadline.
static void
TestUnknownGatewayPass(void)
{
    NetTcpConfig_t  config = TestConfig();
    Fixture_t*      fixture;
    TestSocket_t    sockets[5];
    Connection_t    connections[5];
    NetTcpRecord_t* record;
    uint32_t        dropped = 5;
    uint32_t        i;

    config.EphemeralLast = config.EphemeralFirst + 7;
    fixture = StartWith(&config, true);
    for (i = 0; i < 5; i++) {
        EstablishedWindow(fixture, &sockets[i], &connections[i], 60000);
        WriteBytes(&sockets[i], 5 * PEER_MSS);
    }
    UseUnknownGateway(fixture);
    for (i = 0; i < 5; i++) {
        CHECK_OK(NetTcpSocketSendReady(fixture->Tcp, &sockets[i].Ref));
    }
    i = (uint32_t)Stats(fixture).SegmentsAccepted;
    EndPass(fixture);
    CHECK(Stats(fixture).SegmentsAccepted == i + 5 && fixture->Tcp->PassFirst == NET_SLOT_NONE);
    CHECK(Stats(fixture).SegmentsFailed == 1 && Stats(fixture).SegmentsInFlight == 4);
    TakeGatewayRequest(fixture);
    for (i = 0; i < 5; i++) {
        if (Record(fixture, &sockets[i].Ref)->SegmentsInFlight == 0) {
            CHECK(dropped == 5);
            dropped = i;
        }
    }
    CHECK(dropped < 5);
    record = Record(fixture, &sockets[dropped].Ref);
    CHECK(record->NeighborWait == NET_TCP_NEIGHBOR_WAIT_NONE && record->DataSegmentsInFlight == 0);
    CHECK(record->SendUnacknowledged != record->SendNext && record->LastSegmentStatus == OS_EOK);

    AnswerGateway(fixture);
    CHECK(fixture->SentCount == 4 && FramesFrom(fixture, connections[dropped].LocalPort) == 0);
    while (fixture->Finished < fixture->SentCount) {
        FinishTransmits(fixture);
    }
    CHECK(FramesFrom(fixture, connections[dropped].LocalPort) == 0);
    ClearSent(fixture);
    Advance(fixture, record->RetransmitDeadline - fixture->Now - 1);
    CHECK(FramesFrom(fixture, connections[dropped].LocalPort) == 0);
    Advance(fixture, 1);
    CHECK(FramesFrom(fixture, connections[dropped].LocalPort) == 1 && record->Retries == 1);
    for (i = 0; ReadBe16(&fixture->Sent[i].Bytes[TCP_START]) != connections[dropped].LocalPort; i++) {
    }
    CheckData(fixture, i, &connections[dropped], connections[dropped].OurNext, PEER_MSS, ACK, SOCKET_SPACE);
    Stop(fixture);
}

// Four connections share one place in the bridge. Each end of a segment gives
// it to the connection behind the one that had it, so all send in turn.
static void
TestBlockedTurns(void)
{
    NetTcpConfig_t config = TestConfig();
    Fixture_t*     fixture;
    TestSocket_t   sockets[4];
    Connection_t   connections[4];
    uint32_t       round;
    uint32_t       i;

    config.EphemeralLast = config.EphemeralFirst + 7;
    g_dataPlaces = 3;
    fixture = StartWith(&config, true);
    for (i = 0; i < 4; i++) {
        EstablishedWindow(fixture, &sockets[i], &connections[i], 60000);
        WriteBytes(&sockets[i], 5 * PEER_MSS);
    }
    for (i = 0; i < 4; i++) {
        SendReady(fixture, &sockets[i]);
    }
    CHECK(fixture->SentCount == 1 && fixture->Tcp->RecordsBlocked == 4);
    for (round = 0; round < 3; round++) {
        // One frame is on its way, and each report sends the next one.
        for (i = 1; i < 4; i++) {
            FinishTransmits(fixture);
            CHECK(fixture->SentCount == i + 1);
        }
        for (i = 0; i < 4; i++) {
            CHECK(ReadBe16(&fixture->Sent[i].Bytes[TCP_START]) == connections[i].LocalPort);
        }
        FinishTransmits(fixture);
        CHECK(fixture->SentCount == 5);
        fixture->Sent[0] = fixture->Sent[4];
        fixture->SentCount = 1;
        fixture->Finished = 0;
    }
    Stop(fixture);
    ResetStackSettings();
}

// The window of the peer closes in the pass in which the retransmission
// deadline fired, so the end of the pass sends nothing. The connection still
// has a deadline, which sends a probe.
static void
TestWindowClosesAfterTimeout(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    NetTimerEvent_t event;

    EstablishedWindow(fixture, &socket, &connection, PEER_WINDOW);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, PEER_MSS);
    SendReady(fixture, &socket);
    ClearSent(fixture);
    // The timer event runs first, and the acknowledgment ends the pass.
    fixture->Now = record->RetransmitDeadline;
    NetTcpRemoveTimer(fixture->Tcp, socket.Ref.Slot);
    event = (NetTimerEvent_t) { .Kind = NET_TCP_TIMER_RECORD, .TargetId = socket.Ref.Slot,
                                .TargetGeneration = socket.Ref.Generation };
    NetTcpOnTimer(fixture->Tcp, fixture->Now, &event);
    CHECK(record->Retries == 1 && record->PassWork == NET_TCP_PASS_SEND);
    PeerAck(fixture, &connection, connection.OurNext, 0);
    CHECK(fixture->SentCount == 0 && record->SendBlock == NET_TCP_SEND_BLOCK_NONE);
    CHECK(record->RetransmitDeadline == fixture->Now + record->RetransmitTimeout);
    Advance(fixture, record->RetransmitTimeout);
    CHECK(fixture->SentCount == 1 && Stats(fixture).WindowProbes == 1);
    CheckData(fixture, 0, &connection, connection.OurNext, 1, ACK, SOCKET_SPACE);
    Stop(fixture);
}

// The end of a segment whose connection is gone still wakes a connection that
// waits for its place, and changes nothing of the new record in the slot.
static void
TestStaleEndWakes(void)
{
    Fixture_t*   fixture;
    TestSocket_t first;
    TestSocket_t second;
    TestSocket_t other;
    Connection_t one;
    Connection_t two;
    uint32_t     slot;

    g_dataPlaces = 3;
    fixture = Start();
    Established(fixture, &first, &one);
    Established(fixture, &second, &two);
    WriteBytes(&first, 100);
    SendReady(fixture, &first);
    WriteBytes(&second, 100);
    SendReady(fixture, &second);
    CHECK(fixture->SentCount == 1 && fixture->Tcp->RecordsBlocked == 1);
    slot = first.Ref.Slot;
    CHECK_OK(NetTcpSocketClose(fixture->Tcp, &first.Ref, NET_TCP_CLOSE_RESET, fixture->Now));
    OpenSocket(fixture, &other);
    CHECK(other.Ref.Slot == slot);
    FinishTransmits(fixture);
    CHECK(fixture->SentCount == 2 && fixture->Tcp->RecordsBlocked == 0);
    CheckData(fixture, 1, &two, two.OurNext, 100, ACK | PSH, SOCKET_SPACE);
    CHECK(Record(fixture, &other.Ref)->SegmentsInFlight == 0);
    Stop(fixture);
    ResetStackSettings();
}

// Bytes that are held back behind an acknowledgment that waits for a link
// address follow once it has left. When it is dropped, they leave at the
// deadline of the block, although nothing of the connection is in flight.
static void
TestDataBehindWaitingAck(void)
{
    Fixture_t*      fixture;
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    uint32_t        i;

    for (i = 0; i < 2; i++) {
        fixture = Start();
        EstablishedWindow(fixture, &socket, &connection, 60000);
        record = Record(fixture, &socket.Ref);
        UseUnknownGateway(fixture);
        SendText(fixture, &connection, connection.PeerNext + 10, 10, 0);
        TakeGatewayRequest(fixture);
        WriteBytes(&socket, 100);
        SendReady(fixture, &socket);
        CHECK(record->SendBlock == NET_TCP_SEND_BLOCK_NEIGHBOR && record->SegmentsInFlight == 1);
        CHECK(record->RetransmitDeadline == fixture->Now + 300 * MILLISECOND);
        if (i == 0) {
            AnswerGateway(fixture);
            CheckAck(fixture, &connection, SOCKET_SPACE);
            FinishTransmits(fixture);
            CHECK(fixture->SentCount == 2);
            CheckData(fixture, 1, &connection, connection.OurNext, 100, ACK | PSH, SOCKET_SPACE);
        } else {
            // The entry gives up after two requests and may be asked for again
            // three seconds later.
            RunFor(fixture, 2 * SECOND);
            CHECK(record->SegmentsInFlight == 0 && record->SendUnacknowledged == record->SendNext);
            CHECK(Stats(fixture).SegmentsFailed == 1 && record->RetransmitDeadline != NET_TIME_NONE);
            ClearSent(fixture);
            AnswerGateway(fixture);
            CHECK(fixture->SentCount == 0);
            Advance(fixture, record->RetransmitDeadline - fixture->Now);
            CHECK(FramesFrom(fixture, connection.LocalPort) == 1);
        }
        Stop(fixture);
    }
}

// The adapter reports segments as not sent after the peer has acknowledged
// them. They mark nothing, so the deadline of the block sends the rest.
static void
TestFailedReports(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;

    EstablishedWindow(fixture, &socket, &connection, 60000);
    record = Record(fixture, &socket.Ref);
    WriteBytes(&socket, 5 * PEER_MSS);
    SendReady(fixture, &socket);
    CHECK(fixture->SentCount == 4);
    PeerAck(fixture, &connection, connection.OurNext + 4 * PEER_MSS, 60000);
    while (fixture->Finished < 4) {
        NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE,
                             fixture->Sent[fixture->Finished].Cookie, OS_EUNKNOWN);
        fixture->Finished++;
    }
    Drain(fixture);
    CHECK(fixture->SentCount == 4 && record->DataSegmentsInFlight == 0);
    CHECK(Stats(fixture).SegmentsFailed == 4 && record->LastSegmentStatus == OS_EUNKNOWN);
    Advance(fixture, record->RetransmitDeadline - fixture->Now);
    CHECK(fixture->SentCount == 5 && record->Retries == 0);
    CheckData(fixture, 4, &connection, connection.OurNext + 4 * PEER_MSS, PEER_MSS, ACK | PSH, SOCKET_SPACE);
    Stop(fixture);
}

// The round trip sample of a SYN that waited for the link address counts from
// the time it was built, so it includes the wait. A wait past the
// retransmission time gives no sample, since the deadline fired.
static void
TestRoundTripWithArp(void)
{
    NetTcpConfig_t  config = TestConfig();
    Fixture_t*      fixture;
    TestSocket_t    socket;
    Connection_t    connection;
    NetTcpRecord_t* record;
    NetAddress_t    peer = V4(g_peerAddress);
    NetPortTuple_t  tuple;
    PeerSegment_t   segment;
    uint32_t        i;

    for (i = 0; i < 2; i++) {
        fixture = StartWith(&config, false);
        OpenSocket(fixture, &socket);
        record = Record(fixture, &socket.Ref);
        CHECK_OK(NetTcpSocketConnect(fixture->Tcp, &socket.Ref, &peer, PEER_PORT, fixture->Now));
        CHECK_OK(NetTcpSocketGetTuple(fixture->Tcp, &socket.Ref, &tuple));
        connection = (Connection_t) { .LocalPort = tuple.LocalPort, .RemotePort = PEER_PORT };
        ClearSent(fixture);
        Advance(fixture, (i == 0 ? 500 : 1500) * MILLISECOND);
        ClearSent(fixture);
        AnswerArp(fixture);
        CHECK(fixture->SentCount == 1);
        ClearSent(fixture);
        fixture->Now += 100 * MILLISECOND;
        segment = On(&connection, PEER_ISN, record->InitialSendSequence + 1, SYN | ACK);
        Send(fixture, &segment);
        CHECK(State(fixture, &socket) == NET_TCP_STATE_ESTABLISHED);
        CHECK(record->RoundTrip == (i == 0 ? 600 * MILLISECOND : 0));
        CHECK(record->RetransmitTimeout == (i == 0 ? 1800 * MILLISECOND : 3 * SECOND));
        Stop(fixture);
    }
}

// Runs one test and names it first, so a failed check can be placed. It is not
// inlined, or the sockets of every test would share the stack frame of main.
__attribute__((noinline)) static void
RunTest(const char* name, void (*test)(void))
{
    fprintf(stderr, "tcp_test: %s\n", name);
    test();
}

#define RUN(test) RunTest(#test, test)

int
main(void)
{
    RUN(TestAddChecks);
    RUN(TestOpen);
    RUN(TestStaleReferences);
    RUN(TestBind);
    RUN(TestListen);
    RUN(TestConnectSyn);
    RUN(TestConnectErrors);
    RUN(TestConnectBoundWildcard);
    RUN(TestActiveHandshake);
    RUN(TestPeerMss);
    RUN(TestSynSentBadAck);
    RUN(TestSynSentReset);
    RUN(TestSimultaneousOpen);
    RUN(TestSimultaneousOpenReset);
    RUN(TestSynRetransmissions);
    RUN(TestSynWaitsForArp);
    RUN(TestSynHostUnreachable);
    RUN(TestSynRefused);
    RUN(TestCloseSynSent);
    RUN(TestPassiveOpen);
    RUN(TestRepeatedSynWhileWaiting);
    RUN(TestBacklog);
    RUN(TestNoRecordForSyn);
    RUN(TestIncomingNext);
    RUN(TestIncomingRefuse);
    RUN(TestIncomingExpiry);
    RUN(TestSynAckRetries);
    RUN(TestRepeatedSynInSynReceived);
    RUN(TestResetInSynReceived);
    RUN(TestBadAckInSynReceived);
    RUN(TestListenerClose);
    RUN(TestListenerSegments);
    RUN(TestClosedPort);
    RUN(TestSequenceCheck);
    RUN(TestResetRules);
    RUN(TestSynChallenge);
    RUN(TestAckRules);
    RUN(TestNoAckFlag);
    RUN(TestPeerFin);
    RUN(TestShutdown);
    RUN(TestShutdownInCloseWait);
    RUN(TestActiveClose);
    RUN(TestFinAckTogether);
    RUN(TestSimultaneousClose);
    RUN(TestTimeWait);
    RUN(TestCloseOrderly);
    RUN(TestCloseInCloseWait);
    RUN(TestCloseLate);
    RUN(TestCloseAfterAbort);
    RUN(TestCloseReset);
    RUN(TestFinRetransmissions);
    RUN(TestRoundTrip);
    RUN(TestBrokenReceiveBuffer);
    RUN(TestRateLimiter);
    RUN(TestFirstSequence);
    RUN(TestOptions);
    RUN(TestLengthDrops);
    RUN(TestChecksum);
    RUN(TestBroadcast);
    RUN(TestSequenceWrap);
    RUN(TestSequenceFunctions);
    RUN(TestGenerations);
    RUN(TestOneTimerEntry);
    RUN(TestAckOncePerPass);
    RUN(TestDelayedAck);
    RUN(TestTimeWaitReclaim);
    RUN(TestBoundOnly);
    RUN(TestSimultaneousWhileArp);
    RUN(TestSmallMtu);
    RUN(TestConnectPortZero);
    RUN(TestPassiveMss);
    RUN(TestResetSynInSynReceived);
    RUN(TestOldFinAndLateText);
    RUN(TestTextPastWindow);
    RUN(TestHandshakeStopsRetransmit);
    RUN(TestFailedSegmentsSubmitAgain);
    RUN(TestResetFromSecondAddress);
    RUN(TestBusyKeepsStatus);
    RUN(TestRetriesAfterSynRetry);
    RUN(TestFinRetriesUnreachable);
    RUN(TestReceiveInOrder);
    RUN(TestReceiveFullSegments);
    RUN(TestReceiveMssEstimate);
    RUN(TestReceiveTrimFront);
    RUN(TestReceiveTrimBack);
    RUN(TestReceiveOrders);
    RUN(TestReceiveHeldJoin);
    RUN(TestReceiveHeldFull);
    RUN(TestReceiveGapPart);
    RUN(TestReceiveFinOutOfOrder);
    RUN(TestReceiveTextAndFin);
    RUN(TestReceiveRightEdge);
    RUN(TestReceiveWindowSteps);
    RUN(TestReceiveSmallBuffer);
    RUN(TestReceiveCredit);
    RUN(TestReceiveInSynAck);
    RUN(TestReceiveWithHandshakeAck);
    RUN(TestReceiveAfterClose);
    RUN(TestReceiveBrokenBuffer);
    RUN(TestReceiveSequenceWrap);
    RUN(TestReceiveDelayedDeadline);
    RUN(TestSendReady);
    RUN(TestSendFirstWindow);
    RUN(TestSendWindowStart);
    RUN(TestSendPeerWindow);
    RUN(TestSendWindowGrowth);
    RUN(TestSendNagle);
    RUN(TestSendWaitsForNeighbor);
    RUN(TestSendNoRoom);
    RUN(TestSendConsume);
    RUN(TestSendLengthTooSmall);
    RUN(TestSendBrokenBuffer);
    RUN(TestSendFinAfterData);
    RUN(TestCloseWithData);
    RUN(TestSendDuringHandshake);
    RUN(TestSendCarriesAck);
    RUN(TestSendAckSequence);
    RUN(TestRetransmitFirstSegment);
    RUN(TestRetransmitGiveUp);
    RUN(TestRoundTripData);
    RUN(TestRetransmitChangedBytes);
    RUN(TestSendOncePerPass);
    RUN(TestSendNoEventInCalls);
    RUN(TestSendSequenceWrap);
    RUN(TestReceiveCreditAfterDelayed);
    RUN(TestSendInCloseWait);
    RUN(TestSendFinWindow);
    RUN(TestRetransmitSkipsAcknowledged);
    RUN(TestSendNoRoomDeadline);
    RUN(TestRetransmitWaiting);
    RUN(TestRetransmitZeroWindow);
    RUN(TestSendPersist);
    RUN(TestSendProbeTaken);
    RUN(TestSendProbeStale);
    RUN(TestSendProbeBlocked);
    RUN(TestSendPersistAfterIdle);
    RUN(TestProbesUnanswered);
    RUN(TestSendSillyWindow);
    RUN(TestSendFinProbe);
    RUN(TestDuplicateAckRules);
    RUN(TestFastRetransmit);
    RUN(TestFastRetransmitLongRun);
    RUN(TestNewReno);
    RUN(TestTimeoutRecovery);
    RUN(TestRestartIdle);
    RUN(TestSendAckBeforeCompletion);
    RUN(TestSendEndsPersist);
    RUN(TestSendProbeSize);
    RUN(TestWindowOpensAfterProbe);
    RUN(TestWindowOpensOnFlight);
    RUN(TestWindowClosesAgain);
    RUN(TestWindowOpensOnFin);
    RUN(TestFastRetransmitFirst);
    RUN(TestNewRenoTwice);
    RUN(TestAvoidanceRest);
    RUN(TestZeroWindowAfterRetries);
    RUN(TestSendProbeWindow);
    RUN(TestWaitingListRemoval);
    RUN(TestPassListRemoval);
    RUN(TestIncomingWithoutPath);
    RUN(TestTimerQueueFull);
    RUN(TestTextInSyn);
    RUN(TestAckLater);
    RUN(TestResetRefused);
    RUN(TestEmptySpans);
    RUN(TestSilentResets);
    RUN(TestUnknownGatewayPass);
    RUN(TestBlockedTurns);
    RUN(TestWindowClosesAfterTimeout);
    RUN(TestStaleEndWakes);
    RUN(TestDataBehindWaitingAck);
    RUN(TestFailedReports);
    RUN(TestRoundTripWithArp);
    RUN(TestQuiesce);
    printf("tcp_test: ok\n");
    return 0;
}
