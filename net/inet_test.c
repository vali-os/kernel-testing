/**
 * Host tests for the Internet sockets of the stack (inet/inet.h). The tests
 * build the whole stack with ARP, IPv4, ICMP, UDP, TCP and the layer, and play the
 * client with the libds streambuffer functions on real pipes, so the layer is
 * checked against the pipe format that clients use. Frames go in the way an
 * adapter delivers them, and the tests look at the frames the stack hands to
 * the adapter. The clock is set by the test.
 *
 * TestThreads runs the stack worker on a thread of its own, against threads
 * that open, bind, read the bound address, send and close datagram sockets.
 * TestStreamThreads does the same with stream sockets, whose clients also sleep
 * on the pipes. TestIncomingThreads takes incoming connections from the worker,
 * and TestIncomingRaces lets two calls meet on one connection. core_test.py
 * --tsan builds all four with ThreadSanitizer.
 *
 * Stop checks that the stack logged no ERROR line. A test that causes one on
 * purpose counts it in ExpectedErrors.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core_access.h"
#include "libds_host.h"
#include "api/inet/inet-private.h"
#include "base/packet/storage.h"
#include "protocols/tcp/tcp-private.h"
#include "runtime/protocols.h"
#include <ddk/utils.h>
#include <ds/ds.h>
#include <os/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <time.h>

#define DEVICE   1
#define PORT     0
#define INSTANCE 1

#define SECOND 1000000000ULL

#define MAX_FRAME   1600
#define RX_BUFFERS  16
#define SENT_FRAMES 64

#define ETHERNET_SIZE 14
#define IPV4_SIZE     20
#define UDP_SIZE      8
#define UDP_START     (ETHERNET_SIZE + IPV4_SIZE)

// The bytes of struct packethdr and of an AF_INET address in a pipe.
#define HEADER_SIZE  sizeof(struct packethdr)
#define ADDRESS_SIZE sizeof(struct sockaddr)

// The pipes of the tests are small, so a test can fill one and make a packet
// wrap around its end.
#define PIPE_CAPACITY 1024

// The settings of the layer in the tests. SendBudget is below SendsPerSocket,
// so the two limits can be told apart.
#define TEST_SOCKETS          8
#define TEST_SENDS_PER_SOCKET 4
#define TEST_SEND_BUDGET      2

// The data places of the bridge for the interface. It keeps one of them for ICMP
// and one for TCP, so UDP gets two less.
#define TEST_DATA_PLACES 16

static const uint8_t g_ourLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 1 };
static const uint8_t g_peerLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 2 };
static const uint8_t g_broadcastLink[NET_MAC_SIZE] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
static const uint8_t g_ourAddress[4] = { 10, 0, 0, 1 };
static const uint8_t g_peerAddress[4] = { 10, 0, 0, 2 };

static streambuffer_rw_options_t g_noBlock = { .flags = STREAMBUFFER_NO_BLOCK };

typedef struct SentFrame {
    uint8_t  Bytes[MAX_FRAME];
    uint32_t Length;
    uint64_t Cookie;
} SentFrame_t;

typedef struct Event {
    uint64_t          Key;
    enum NetInetEvent Event;
} Event_t;

typedef struct Fixture {
    NetProtocolModules_t Modules;
    NetCore_t*           Core;
    uint64_t             Now;
    NetInterfaceRef_t    Interface;
    atomic_uint          Wakes;

    uint8_t              Rx[RX_BUFFERS][MAX_FRAME];
    bool                 InFlight[RX_BUFFERS];

    uint8_t              TxBuffer[MAX_FRAME];
    SentFrame_t          Sent[SENT_FRAMES];
    uint32_t             SentCount;
    uint32_t             Finished;
    // The adapter model has no free transmit slot.
    bool                 TxFull;

    // What the hooks saw.
    Event_t              Events[64];
    uint32_t             EventCount;
    uint64_t             Released[64];
    uint32_t             ReleasedCount;
    // The number of UDP sockets when the last Released hook ran.
    uint32_t             UdpSocketsAtRelease;
    // The ERROR lines that the test causes on purpose.
    uint32_t             ExpectedErrors;
    // A state that the Wake hook copies, or NULL.
    atomic_int*          WatchedState;
    int                  StateAtWake;
} Fixture_t;

// A socket of the tests with its two pipes, the way the socket manager makes
// them.
typedef struct TestSocket {
    streambuffer_t*    Send;
    streambuffer_t*    Receive;
    NetInetSocketRef_t Ref;
    uint64_t           Key;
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
Wake(void* context)
{
    Fixture_t* fixture = context;

    atomic_fetch_add(&fixture->Wakes, 1);
    if (fixture->WatchedState != NULL) {
        fixture->StateAtWake = atomic_load(fixture->WatchedState);
    }
    return OS_EOK;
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

    if (fixture->TxFull) {
        return OS_EBUSY;
    }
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

    CHECK(fixture->SentCount < SENT_FRAMES && length <= MAX_FRAME);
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
}

static void
Drain(Fixture_t* fixture)
{
    uint32_t passes = 0;

    while (NetCoreRunPass(fixture->Core)) {
        CHECK(++passes < 500);
    }
}

// Reports the result of the oldest frames whose result is not reported yet.
static void
FinishSome(Fixture_t* fixture, uint32_t count)
{
    while (count-- > 0) {
        CHECK(fixture->Finished < fixture->SentCount);
        NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE,
                             fixture->Sent[fixture->Finished].Cookie, OS_EOK);
        fixture->Finished++;
    }
    Drain(fixture);
}

static void
FinishTransmits(Fixture_t* fixture)
{
    FinishSome(fixture, fixture->SentCount - fixture->Finished);
}

// Hands one frame to the stack without running it.
static void
OfferOnly(Fixture_t* fixture, const uint8_t* frame, uint32_t length)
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
}

static void
Offer(Fixture_t* fixture, const uint8_t* frame, uint32_t length)
{
    OfferOnly(fixture, frame, length);
    Drain(fixture);
}

/**
 * The hooks of the socket manager.
 */

static void
HookNotify(void* context, uint64_t key, enum NetInetEvent event)
{
    Fixture_t* fixture = context;

    CHECK(fixture->EventCount < 64);
    fixture->Events[fixture->EventCount++] = (Event_t) { .Key = key, .Event = event };
}

static void
HookReleased(void* context, uint64_t key)
{
    Fixture_t*    fixture = context;
    NetUdpStats_t stats;

    CHECK(fixture->ReleasedCount < 64);
    fixture->Released[fixture->ReleasedCount++] = key;
    NetUdpGetStats(fixture->Modules.Udp, &stats);
    fixture->UdpSocketsAtRelease = stats.Sockets;
}

static uint32_t
CountEvents(Fixture_t* fixture, uint64_t key, enum NetInetEvent event)
{
    uint32_t count = 0;
    uint32_t i;

    for (i = 0; i < fixture->EventCount; i++) {
        if (fixture->Events[i].Key == key && fixture->Events[i].Event == event) {
            count++;
        }
    }
    return count;
}

/**
 * The stack.
 */

static NetInetConfig_t
TestInetConfig(void)
{
    NetInetConfig_t config = {
        .MaxSockets = TEST_SOCKETS,
        .SendsPerSocket = TEST_SENDS_PER_SOCKET, .SendBudget = TEST_SEND_BUDGET
    };
    return config;
}

// How long TCP keeps a finished connection. A test that changes it sets it back.
static uint64_t g_timeWait = 60 * SECOND;

// The settings of TCP. Fewer retries than in the runtime keep the tests short.
// There are more records than sockets and more ports than records, since a
// closed connection keeps both until the peer closed too.
static NetTcpConfig_t
TestTcpConfig(void)
{
    NetTcpConfig_t config = {
        .MaxSockets = TEST_SOCKETS + 8, .MaxSegmentsPerConnection = 4,
        .EphemeralFirst = 41000, .EphemeralLast = 41030, .HopLimit = 64, .MaxBacklog = 4,
        .RetransmitFirstNanoseconds = SECOND, .RetransmitMinNanoseconds = SECOND / 5,
        .RetransmitMaxNanoseconds = 120 * SECOND, .RetransmitFallbackNanoseconds = 3 * SECOND,
        .DelayedAckNanoseconds = SECOND / 25, .SynRetries = 2, .SynAckRetries = 2, .DataRetries = 3,
        .TimeWaitNanoseconds = g_timeWait, .FinWait2Nanoseconds = 60 * SECOND,
        .IncomingNanoseconds = 10 * SECOND, .InitialWindowSegments = 10, .MinSendMss = 48,
        .RepliesPerSecond = 100, .ReplyBurst = 10
    };
    return config;
}

static uint32_t
FixedRandom(void* context)
{
    return 0;
}

// Creates the stack with one adapter. dataPlaces limits the data frames of the
// interface in the bridge.
static void
CreateStack(Fixture_t* fixture, uint32_t dataPlaces)
{
    NetCoreConfig_t config = {
        .Bridge = {
            .RxRecords = RX_BUFFERS, .TxRecords = 32, .TxPerInterface = dataPlaces, .TxControlReserve = 4,
            .MaxPorts = 1, .RetryNanoseconds = 1000,
            .Backend = { .Context = fixture, .RxRelease = RxRelease, .TxAcquire = TxAcquire,
                         .TxSubmit = TxSubmit, .TxCancel = UnexpectedCancel }
        },
        .MaxInterfaces = 1, .MaxRoutes = 4, .MaxAddresses = 4, .MaxTimers = 32, .MaxCommands = 2,
        .SourceQuota = 8, .MaxItemsPerPass = 64, .MaxPassNanoseconds = SECOND,
        .Now = Clock, .ClockContext = fixture, .Wake = Wake, .WakeContext = fixture,
        .Random = FixedRandom, .RandomContext = fixture,
        .LinkFrameResult = LinkFrameCompleted, .LinkFrameResultContext = fixture
    };

    memset(fixture, 0, sizeof(*fixture));
    fixture->Now = 1000 * SECOND;
    NetPacketConfigDefault(&config.Packets);
    CHECK_OK(NetCoreCreate(&config, &fixture->Core));
}

static void
AttachAdapter(Fixture_t* fixture)
{
    NetAdapterStatus_t status = { .State = NET_ADAPTER_RUNNING, .Mtu = 1500, .Mac = { 2, 0, 0, 0, 0, 1 } };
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

// Checks that the stack added the route 255.255.255.255/32 with the
// interface, so a limited broadcast is refused by its option and not for want
// of a route.
static void
CheckBroadcastRoute(Fixture_t* fixture)
{
    NetAddress_t     everyone = { .Family = NET_FAMILY_IPV4, .Bytes = { 255, 255, 255, 255 } };
    NetRouteResult_t result;

    CHECK_OK(NetRouteTableLookup(NetCoreGetRoutes(fixture->Core), &everyone, &result));
    CHECK(!result.HasNextHop && result.Interface.Slot == fixture->Interface.Slot);
    CHECK(result.Interface.Generation == fixture->Interface.Generation);
}

// Creates the stack with ARP, IPv4, ICMP, UDP, TCP and the layer with the given
// settings, the hooks of the tests and one running adapter.
static Fixture_t*
StartWith(const NetInetConfig_t* inetConfig, uint32_t dataPlaces)
{
    static const NetArpConfig_t arpConfig = {
        .MaxNeighbors = 8, .MaxRequests = 2, .RetryNanoseconds = SECOND,
        .ReachableNanoseconds = 60 * SECOND, .UnreachableNanoseconds = 3 * SECOND
    };
    static const NetIcmpConfig_t icmpConfig = {
        .HopLimit = 64, .ErrorsPerSecond = 1000, .ErrorBurst = 100
    };
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    NetUdpConfig_t      udpConfig;
    NetTcpConfig_t      tcpConfig = TestTcpConfig();
    NetInetHooks_t      hooks;

    CHECK(fixture != NULL);
    atomic_store(&NetTestErrorLines, 0);
    CreateStack(fixture, dataPlaces);
    udpConfig = (NetUdpConfig_t) {
        // As in the runtime: a record for every socket of the layer, and one
        // for the DHCP client.
        .MaxSockets = TEST_SOCKETS + 1, .EphemeralFirst = 40000, .EphemeralLast = 40010, .HopLimit = 64
    };
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetArpAdd(&services, &arpConfig, &fixture->Modules.Arp));
    CHECK_OK(NetIpv4Add(&services, &fixture->Modules.Ipv4));
    CHECK_OK(NetIcmpAdd(&services, fixture->Modules.Ipv4, &icmpConfig, &fixture->Modules.Icmp));
    CHECK_OK(NetUdpAdd(&services, fixture->Modules.Ipv4, fixture->Modules.Icmp, &udpConfig,
                       &fixture->Modules.Udp));
    CHECK_OK(NetTcpAdd(&services, fixture->Modules.Ipv4, &tcpConfig, &fixture->Modules.Tcp));
    CHECK_OK(NetInetAdd(&services, fixture->Modules.Udp, fixture->Modules.Tcp, inetConfig, &fixture->Modules.Inet));
    hooks = (NetInetHooks_t) { .Context = fixture, .Notify = HookNotify, .Released = HookReleased };
    CHECK_OK(NetInetSetHooks(fixture->Modules.Inet, &hooks));
    AttachAdapter(fixture);
    return fixture;
}

static Fixture_t*
Start(void)
{
    NetInetConfig_t config = TestInetConfig();
    return StartWith(&config, TEST_DATA_PLACES);
}

static NetInetStats_t
InetStats(Fixture_t* fixture)
{
    NetInetStats_t stats;

    NetInetGetStats(fixture->Modules.Inet, &stats);
    return stats;
}

// Shuts the stack down and checks that every socket was released, nothing is left
// behind and no ERROR line was logged that the test did not expect.
static void
Stop(Fixture_t* fixture)
{
    // The passes that take the results can send more frames, for example when a
    // thread test stopped its worker in the middle of its work.
    do {
        FinishTransmits(fixture);
    } while (fixture->Finished < fixture->SentCount);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(InetStats(fixture).Sockets == 0);
    CHECK_OK(NetCoreDestroy(fixture->Core));
    CHECK(atomic_load(&NetTestErrorLines) == fixture->ExpectedErrors);
    free(fixture);
}

/**
 * Frames, built with code of their own.
 */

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

static uint16_t
Checksum(const uint8_t* bytes, uint32_t length)
{
    uint32_t sum = 0;
    uint32_t i;

    for (i = 0; i + 1 < length; i += 2) {
        sum += (uint32_t)(bytes[i] << 8) | bytes[i + 1];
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
    WriteBe16(&frame[12], etherType);
}

// Builds a UDP datagram from the peer to this host, without a UDP checksum,
// which IPv4 allows.
static uint32_t
MakeDatagram(uint8_t* frame, uint16_t sourcePort, uint16_t destinationPort, const uint8_t* payload,
             uint32_t payloadLength)
{
    uint8_t* ip = &frame[ETHERNET_SIZE];
    uint8_t* udp = &ip[IPV4_SIZE];
    uint32_t total = IPV4_SIZE + UDP_SIZE + payloadLength;

    memset(frame, 0, MAX_FRAME);
    PutEthernet(frame, g_ourLink, g_peerLink, 0x0800);
    ip[0] = 0x45;
    WriteBe16(&ip[2], (uint16_t)total);
    ip[8] = 50;
    ip[9] = NET_IP_PROTOCOL_UDP;
    memcpy(&ip[12], g_peerAddress, 4);
    memcpy(&ip[16], g_ourAddress, 4);
    WriteBe16(&ip[10], Checksum(ip, IPV4_SIZE));
    WriteBe16(&udp[0], sourcePort);
    WriteBe16(&udp[2], destinationPort);
    WriteBe16(&udp[4], (uint16_t)(UDP_SIZE + payloadLength));
    memcpy(&udp[UDP_SIZE], payload, payloadLength);
    return ETHERNET_SIZE + total < 60 ? 60 : ETHERNET_SIZE + total;
}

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

// Makes the stack learn the link address of the peer, and forgets the ARP
// reply it sends.
static void
LearnPeer(Fixture_t* fixture)
{
    uint8_t  frame[MAX_FRAME];
    uint32_t length;

    length = MakeArp(frame, g_broadcastLink, 1, g_peerLink, g_peerAddress, (uint8_t[6]) { 0 }, g_ourAddress);
    Offer(fixture, frame, length);
    FinishTransmits(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;
}

static void
AnswerArp(Fixture_t* fixture)
{
    uint8_t  frame[MAX_FRAME];
    uint32_t length;

    length = MakeArp(frame, g_ourLink, 2, g_peerLink, g_peerAddress, g_ourLink, g_ourAddress);
    Offer(fixture, frame, length);
}

// Fills a payload with bytes that start at seed and count up.
static void
FillPayload(uint8_t* bytes, uint32_t length, uint8_t seed)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)(seed + i);
    }
}

// Checks that a sent frame is a UDP datagram to the peer with the given ports
// and the payload of FillPayload.
static void
CheckSent(const SentFrame_t* sent, uint16_t sourcePort, uint16_t destinationPort, uint32_t length, uint8_t seed)
{
    const uint8_t* ip = &sent->Bytes[ETHERNET_SIZE];
    const uint8_t* udp = &sent->Bytes[UDP_START];
    uint8_t        expected[MAX_FRAME];

    FillPayload(expected, length, seed);
    CHECK(sent->Length == UDP_START + UDP_SIZE + length);
    CHECK(ip[9] == NET_IP_PROTOCOL_UDP);
    CHECK(memcmp(&ip[12], g_ourAddress, 4) == 0 && memcmp(&ip[16], g_peerAddress, 4) == 0);
    CHECK(ReadBe16(&udp[2]) == destinationPort && ReadBe16(&udp[4]) == UDP_SIZE + length);
    if (sourcePort != 0) {
        CHECK(ReadBe16(&udp[0]) == sourcePort);
    }
    CHECK(memcmp(&udp[UDP_SIZE], expected, length) == 0);
}

/**
 * The client side of the pipes, written the way librt/libos/services/net.c
 * writes and reads them.
 */

// Writes an AF_INET address in the layout of struct sockaddr_in of the C
// library: length, family, the port in network byte order, then the address.
static struct sockaddr
InetAddress(const uint8_t* address, uint16_t port)
{
    struct sockaddr socketAddress;

    memset(&socketAddress, 0, sizeof(socketAddress));
    socketAddress.sa_len = sizeof(socketAddress);
    socketAddress.sa_family = AF_INET;
    WriteBe16((uint8_t*)&socketAddress.sa_data[0], port);
    memcpy(&socketAddress.sa_data[2], address, 4);
    return socketAddress;
}

// Makes a pipe with the options of socket.c: the client side of a send pipe
// and of a receive pipe can have several threads, the stack side has one.
static streambuffer_t*
NewPipe(unsigned int clientSide)
{
    streambuffer_t* stream;

    CHECK_OK(streambuffer_create(PIPE_CAPACITY, clientSide | STREAMBUFFER_GLOBAL, &stream));
    return stream;
}

static oserr_t
TryOpenKind(Fixture_t* fixture, enum NetInetSocketKind kind, TestSocket_t* socket, uint64_t key)
{
    NetInetPipe_t send;
    NetInetPipe_t receive;

    memset(socket, 0, sizeof(*socket));
    socket->Send = NewPipe(STREAMBUFFER_MULTIPLE_WRITERS);
    socket->Receive = NewPipe(STREAMBUFFER_MULTIPLE_READERS);
    socket->Key = key;
    send = (NetInetPipe_t) { .Stream = socket->Send, .Capacity = PIPE_CAPACITY };
    receive = (NetInetPipe_t) { .Stream = socket->Receive, .Capacity = PIPE_CAPACITY };
    return NetInetSocketOpen(fixture->Modules.Inet, kind, key, &send, &receive, &socket->Ref);
}

static oserr_t
TryOpenSocket(Fixture_t* fixture, TestSocket_t* socket, uint64_t key)
{
    return TryOpenKind(fixture, NET_INET_SOCKET_DATAGRAM, socket, key);
}

static void
OpenSocket(Fixture_t* fixture, TestSocket_t* socket, uint64_t key)
{
    CHECK_OK(TryOpenSocket(fixture, socket, key));
}

static void
FreePipes(TestSocket_t* socket)
{
    free(socket->Send);
    free(socket->Receive);
}

// Closes a socket and waits for Released, after which its pipes are freed.
static void
CloseSocket(Fixture_t* fixture, TestSocket_t* socket)
{
    uint32_t released = fixture->ReleasedCount;

    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket->Ref));
    Drain(fixture);
    CHECK(fixture->ReleasedCount == released + 1 && fixture->Released[released] == socket->Key);
    FreePipes(socket);
}

// Writes one packet into a send pipe: a packethdr with the given lengths,
// then address, control and payload bytes. Returns false if the pipe is full.
static bool
WriteRawPacket(streambuffer_t* pipe, const struct packethdr* header, const void* address,
               const void* control, const void* payload)
{
    streambuffer_packet_ctx_t packet;
    size_t                    length = HEADER_SIZE + (size_t)header->addresslen + (size_t)header->controllen +
                                       (size_t)header->payloadlen;

    if (streambuffer_write_packet_start(pipe, length, &g_noBlock, &packet) == 0) {
        return false;
    }
    streambuffer_write_packet_data((void*)header, HEADER_SIZE, &packet);
    streambuffer_write_packet_data((void*)address, (size_t)header->addresslen, &packet);
    streambuffer_write_packet_data((void*)control, (size_t)header->controllen, &packet);
    streambuffer_write_packet_data((void*)payload, (size_t)header->payloadlen, &packet);
    streambuffer_write_packet_end(&packet);
    return true;
}

// Writes a packet whose header names other lengths than the bytes that
// follow it: header, then bytes of filler.
static void
WriteMismatched(streambuffer_t* pipe, const struct packethdr* header, size_t bytes)
{
    streambuffer_packet_ctx_t packet;
    uint8_t                   filler[MAX_FRAME] = { 0 };

    CHECK(streambuffer_write_packet_start(pipe, HEADER_SIZE + bytes, &g_noBlock, &packet) != 0);
    streambuffer_write_packet_data((void*)header, HEADER_SIZE, &packet);
    streambuffer_write_packet_data(filler, bytes, &packet);
    streambuffer_write_packet_end(&packet);
}

// Writes a datagram with the payload of FillPayload, to destination and port,
// or without an address when destination is NULL.
static bool
ClientSend(TestSocket_t* socket, const uint8_t* destination, uint16_t port, uint32_t length, uint8_t seed)
{
    struct packethdr header = { .destination = UUID_INVALID };
    struct sockaddr  address;
    uint8_t          payload[MAX_FRAME];

    FillPayload(payload, length, seed);
    if (destination != NULL) {
        address = InetAddress(destination, port);
        header.addresslen = ADDRESS_SIZE;
    }
    header.payloadlen = length;
    return WriteRawPacket(socket->Send, &header, &address, NULL, payload);
}

static void
SendReady(Fixture_t* fixture, TestSocket_t* socket)
{
    CHECK_OK(NetInetSocketSendReady(fixture->Modules.Inet, &socket->Ref));
}

// Reads one datagram from a receive pipe. Returns false if it is empty.
static bool
ClientReceive(TestSocket_t* socket, struct sockaddr* sourceOut, uint8_t* payload, uint32_t* lengthOut)
{
    streambuffer_packet_ctx_t packet;
    struct packethdr          header;
    size_t                    length;

    length = streambuffer_read_packet_start(socket->Receive, &g_noBlock, &packet);
    if (length == 0) {
        return false;
    }
    CHECK(length >= HEADER_SIZE + ADDRESS_SIZE);
    streambuffer_read_packet_data(&header, HEADER_SIZE, &packet);
    CHECK(header.addresslen == (intmax_t)ADDRESS_SIZE && header.controllen == 0);
    CHECK(header.destination == UUID_INVALID && header.flags == 0);
    CHECK((size_t)header.payloadlen == length - HEADER_SIZE - ADDRESS_SIZE);
    streambuffer_read_packet_data(sourceOut, ADDRESS_SIZE, &packet);
    streambuffer_read_packet_data(payload, (size_t)header.payloadlen, &packet);
    streambuffer_read_packet_end(&packet);
    *lengthOut = (uint32_t)header.payloadlen;
    return true;
}

// Moves the indices of an empty pipe so that the next packet starts offset
// bytes before the end of the ring, which makes it wrap.
static void
MoveToEnd(streambuffer_t* pipe, uint32_t offset)
{
    unsigned int index = PIPE_CAPACITY * 3 - offset;

    atomic_store(&pipe->producer_index, index);
    atomic_store(&pipe->producer_comitted_index, index);
    atomic_store(&pipe->consumer_index, index);
    atomic_store(&pipe->consumer_comitted_index, index);
}

static size_t
FreeBytes(streambuffer_t* pipe)
{
    size_t available;

    streambuffer_get_bytes_available_out(pipe, &available);
    return available;
}

static oserr_t
Bind(Fixture_t* fixture, TestSocket_t* socket, uint64_t requestId, const uint8_t* address, uint16_t port)
{
    struct sockaddr local = InetAddress(address, port);

    return NetInetSocketBind(fixture->Modules.Inet, &socket->Ref, requestId, &local, sizeof(local));
}

static oserr_t
Connect(Fixture_t* fixture, TestSocket_t* socket, uint64_t requestId, const uint8_t* address, uint16_t port)
{
    struct sockaddr peer = InetAddress(address, port);

    return NetInetSocketConnect(fixture->Modules.Inet, &socket->Ref, requestId, &peer, sizeof(peer));
}

// Runs the stack and takes the result of the bind or connect that was asked
// for.
static oserr_t
Result(Fixture_t* fixture, TestSocket_t* socket, uint64_t requestId)
{
    uint64_t id;
    oserr_t  status;

    Drain(fixture);
    CHECK_OK(NetInetSocketTakeResult(fixture->Modules.Inet, &socket->Ref, &id, &status));
    CHECK(id == requestId);
    return status;
}

// Reads an address of a socket into its bytes and port.
static oserr_t
GetAddress(Fixture_t* fixture, TestSocket_t* socket, enum NetInetAddressKind kind, uint8_t* bytesOut,
           uint16_t* portOut)
{
    struct sockaddr address;
    oserr_t         oserr;

    memset(&address, 0xEE, sizeof(address));
    oserr = NetInetSocketGetAddress(fixture->Modules.Inet, &socket->Ref, kind, &address);
    if (oserr != OS_EOK) {
        return oserr;
    }
    CHECK(address.sa_len == sizeof(address) && address.sa_family == AF_INET);
    *portOut = ReadBe16((const uint8_t*)&address.sa_data[0]);
    memcpy(bytesOut, &address.sa_data[2], 4);
    CHECK(memcmp(&address.sa_data[6], (uint8_t[8]) { 0 }, 8) == 0);
    return OS_EOK;
}

static oserr_t
TakeError(Fixture_t* fixture, TestSocket_t* socket)
{
    oserr_t error;

    CHECK_OK(NetInetSocketTakeError(fixture->Modules.Inet, &socket->Ref, &error));
    return error;
}

/**
 * Tests.
 */

static void
TestAddChecks(void)
{
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    NetUdpConfig_t      udpConfig = { .MaxSockets = 4, .EphemeralFirst = 40000, .EphemeralLast = 40010,
                                      .HopLimit = 64 };
    NetInetConfig_t     config;
    NetIpv4_t*          ipv4;
    NetIcmp_t*          icmp;
    NetUdp_t*           udp;
    NetTcp_t*           tcp;
    NetTcpConfig_t      tcpConfig = TestTcpConfig();
    NetInet_t*          inet = NULL;
    NetInet_t*          late = NULL;
    const NetIcmpConfig_t icmpConfig = { .HopLimit = 64, .ErrorsPerSecond = 1, .ErrorBurst = 1 };

    CHECK(fixture != NULL);
    CreateStack(fixture, TEST_DATA_PLACES);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetIpv4Add(&services, &ipv4));
    CHECK_OK(NetIcmpAdd(&services, ipv4, &icmpConfig, &icmp));
    CHECK_OK(NetUdpAdd(&services, ipv4, icmp, &udpConfig, &udp));
    CHECK_OK(NetTcpAdd(&services, ipv4, &tcpConfig, &tcp));

    config = TestInetConfig();
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(NULL, udp, tcp, &config, &inet));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, NULL, tcp, &config, &inet));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, NULL, &config, &inet));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, tcp, NULL, &inet));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, tcp, &config, NULL));
    config.MaxSockets = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, tcp, &config, &inet));
    config.MaxSockets = NET_INET_MAX_SOCKETS + 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, tcp, &config, &inet));
    config = TestInetConfig();
    config.SendsPerSocket = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, tcp, &config, &inet));
    config = TestInetConfig();
    config.SendBudget = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, tcp, &config, &inet));
    CHECK(inet == NULL);

    // The largest number of sockets is allowed.
    config = TestInetConfig();
    config.MaxSockets = NET_INET_MAX_SOCKETS;
    CHECK_OK(NetInetAdd(&services, udp, tcp, &config, &inet));
    CHECK(inet != NULL);

    // A stack that shuts down takes no module, and the new layer is freed.
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_STATUS(OS_ENOTCONNECTED, NetInetAdd(&services, udp, tcp, &config, &late));
    CHECK(late == NULL);
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// The protocols of the runtime include the layer, and UDP has a record for
// every socket of the layer and one for the socket of the DHCP client.
static void
TestProtocolsAddInet(void)
{
    Fixture_t*       fixture = calloc(1, sizeof(Fixture_t));
    NetUdpHandlers_t handlers = { .Receive = NetInetOnReceive, .SendCompleted = NetInetOnSendCompleted };
    NetUdpSocketRef_t ref;
    uint32_t          i;

    CHECK(fixture != NULL);
    CreateStack(fixture, TEST_DATA_PLACES);
    CHECK_OK(NetProtocolsAdd(fixture->Core, &fixture->Modules));
    CHECK(fixture->Modules.Inet != NULL && fixture->Modules.Udp != NULL);
    CHECK(fixture->Modules.Inet->Tcp == fixture->Modules.Tcp && fixture->Modules.Tcp != NULL);
    CHECK(fixture->Modules.Inet->Config.MaxSockets == 64);
    CHECK(fixture->Modules.Inet->Config.SendsPerSocket == 16 && fixture->Modules.Inet->Config.SendBudget == 4);
    for (i = 0; i < 65; i++) {
        CHECK_OK(NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &ref));
    }
    CHECK_STATUS(OS_EBUSY, NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &ref));
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

static void
TestOpenAndClose(void)
{
    Fixture_t*     fixture = Start();
    NetInet_t*     inet = fixture->Modules.Inet;
    TestSocket_t   sockets[TEST_SOCKETS];
    TestSocket_t   extra;
    TestSocket_t   again;
    NetInetPipe_t  good = { .Stream = NULL, .Capacity = PIPE_CAPACITY };
    NetInetPipe_t  wrong;
    NetInetSocketRef_t ref;
    NetInetHooks_t hooks = { .Released = HookReleased };
    uint32_t       i;

    // Arguments, socket kind and pipes are checked first.
    good.Stream = NewPipe(STREAMBUFFER_MULTIPLE_WRITERS);
    wrong = (NetInetPipe_t) { .Stream = good.Stream, .Capacity = PIPE_CAPACITY - 1 };
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(NULL, NET_INET_SOCKET_DATAGRAM, 1, &good, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_NONE, 1, &good, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, (enum NetInetSocketKind)99, 1, &good, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, NULL, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, &good, NULL, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, &good, &good, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, &wrong, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, &good, &wrong, &ref));
    wrong = (NetInetPipe_t) { .Stream = NULL, .Capacity = PIPE_CAPACITY };
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, &wrong, &good, &ref));
    wrong = (NetInetPipe_t) { .Stream = good.Stream, .Capacity = 0 };
    good.Stream->capacity = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, &wrong, &wrong, &ref));
    free(good.Stream);
    CHECK(InetStats(fixture).Sockets == 0);

    // Every record, then one more is refused.
    for (i = 0; i < TEST_SOCKETS; i++) {
        CHECK_OK(TryOpenSocket(fixture, &sockets[i], 100 + i));
        CHECK(sockets[i].Ref.Slot == i && sockets[i].Ref.Generation != 0);
    }
    CHECK(InetStats(fixture).Sockets == TEST_SOCKETS);
    CHECK_STATUS(OS_EBUSY, TryOpenSocket(fixture, &extra, 200));
    FreePipes(&extra);

    // Hooks cannot change while sockets exist.
    CHECK_STATUS(OS_EBUSY, NetInetSetHooks(inet, &hooks));
    hooks.Released = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSetHooks(inet, &hooks));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSetHooks(inet, NULL));

    // A closed socket keeps its record until the worker releases it, and its
    // reference is stale afterwards.
    CHECK_OK(NetInetSocketClose(inet, &sockets[3].Ref));
    CHECK_STATUS(OS_ENOENT, NetInetSocketClose(inet, &sockets[3].Ref));
    CHECK(fixture->ReleasedCount == 0);
    CHECK_STATUS(OS_EBUSY, TryOpenSocket(fixture, &extra, 200));
    FreePipes(&extra);
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 1 && fixture->Released[0] == 103);
    CHECK_STATUS(OS_ENOENT, NetInetSocketClose(inet, &sockets[3].Ref));
    CHECK_STATUS(OS_ENOENT, NetInetSocketSendReady(inet, &sockets[3].Ref));
    FreePipes(&sockets[3]);

    // The record is used again with a new generation, so the old reference
    // stays stale.
    OpenSocket(fixture, &again, 300);
    CHECK(again.Ref.Slot == 3 && again.Ref.Generation != sockets[3].Ref.Generation);
    CHECK_STATUS(OS_ENOENT, NetInetSocketSendReady(inet, &sockets[3].Ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketSendReady(inet, &(NetInetSocketRef_t) { TEST_SOCKETS, 1 }));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketSendReady(inet, &(NetInetSocketRef_t) { 0, 0 }));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketSendReady(inet, NULL));
    CloseSocket(fixture, &again);
    for (i = 0; i < TEST_SOCKETS; i++) {
        if (i != 3) {
            CloseSocket(fixture, &sockets[i]);
        }
    }
    CHECK(InetStats(fixture).Sockets == 0);
    Stop(fixture);
}

static void
TestBind(void)
{
    Fixture_t*      fixture = Start();
    NetInet_t*      inet = fixture->Modules.Inet;
    TestSocket_t    socket;
    TestSocket_t    other;
    struct sockaddr address = InetAddress((uint8_t[4]) { 0 }, 5000);
    uint8_t         bytes[4];
    uint16_t        port;
    uint64_t        id;
    oserr_t         status;

    OpenSocket(fixture, &socket, 7);
    OpenSocket(fixture, &other, 8);

    // A socket that is not bound shows the wildcard and port 0, and no peer.
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == 0 && memcmp(bytes, (uint8_t[4]) { 0 }, 4) == 0);
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketGetAddress(inet, &socket.Ref, 7, &address));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketGetAddress(inet, &socket.Ref, NET_INET_ADDRESS_LOCAL, NULL));

    // The address is checked before anything is submitted.
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketBind(inet, &socket.Ref, 1, NULL, sizeof(address)));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketBind(inet, &socket.Ref, 1, &address, 7));
    address.sa_family = AF_INET6;
    CHECK_STATUS(OS_EAFNOSUPPORT, NetInetSocketBind(inet, &socket.Ref, 1, &address, sizeof(address)));
    address.sa_family = AF_INET;

    // Accepted. The result comes from the worker, and one waits at a time.
    CHECK_OK(NetInetSocketBind(inet, &socket.Ref, 1, &address, 8));
    CHECK_STATUS(OS_EBUSY, Bind(fixture, &socket, 2, g_ourAddress, 5001));
    CHECK_STATUS(OS_EBUSY, Connect(fixture, &socket, 2, g_peerAddress, 7));
    CHECK_STATUS(OS_ENOENT, NetInetSocketTakeResult(inet, &socket.Ref, &id, &status));
    CHECK(fixture->EventCount == 0);
    Drain(fixture);
    CHECK(fixture->EventCount == 1 && CountEvents(fixture, 7, NET_INET_EVENT_RESULT) == 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketTakeResult(inet, &socket.Ref, NULL, &status));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketTakeResult(inet, &socket.Ref, &id, NULL));
    CHECK_OK(NetInetSocketTakeResult(inet, &socket.Ref, &id, &status));
    CHECK(id == 1 && status == OS_EOK);
    CHECK_STATUS(OS_ENOENT, NetInetSocketTakeResult(inet, &socket.Ref, &id, &status));
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == 5000 && memcmp(bytes, (uint8_t[4]) { 0 }, 4) == 0);

    // The result of UDP reaches the caller: the socket is bound already, and
    // the port is in use for the other socket.
    CHECK_OK(Bind(fixture, &socket, 3, g_ourAddress, 5001));
    CHECK(Result(fixture, &socket, 3) == OS_EINVALPARAMS);
    CHECK_OK(Bind(fixture, &other, 4, g_ourAddress, 5000));
    CHECK(Result(fixture, &other, 4) == OS_EADDRINUSE);
    CHECK_OK(Bind(fixture, &other, 5, g_ourAddress, 5002));
    CHECK(Result(fixture, &other, 5) == OS_EOK);
    CHECK_OK(GetAddress(fixture, &other, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == 5002 && memcmp(bytes, g_ourAddress, 4) == 0);

    // A closed socket gives its port back.
    CloseSocket(fixture, &socket);
    CHECK(fixture->UdpSocketsAtRelease == 1);
    OpenSocket(fixture, &socket, 9);
    CHECK_OK(Bind(fixture, &socket, 7, (uint8_t[4]) { 0 }, 5000));
    CHECK(Result(fixture, &socket, 7) == OS_EOK);
    CloseSocket(fixture, &socket);
    CloseSocket(fixture, &other);
    Stop(fixture);
}

// A connected socket shows its peer, and sends datagrams without an address
// to it.
static void
TestConnectAndSend(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetInetStats_t stats;
    uint8_t        bytes[4];
    uint16_t       port;
    uint16_t       local;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    CHECK_OK(Connect(fixture, &socket, 11, g_peerAddress, 7000));
    CHECK(Result(fixture, &socket, 11) == OS_EOK);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK(port == 7000 && memcmp(bytes, g_peerAddress, 4) == 0);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &local));
    CHECK(local == 40000 && memcmp(bytes, g_ourAddress, 4) == 0);

    CHECK(ClientSend(&socket, NULL, 0, 33, 5));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CheckSent(&fixture->Sent[0], local, 7000, 33, 5);
    stats = InetStats(fixture);
    CHECK(stats.SendsAccepted == 1 && stats.SendsCompleted == 0);
    FinishTransmits(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendsCompleted == 1 && stats.SendsFailed == 0);

    // A connected socket refuses an address, and keeps the error.
    CHECK(ClientSend(&socket, g_peerAddress, 7000, 4, 1));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CHECK(InetStats(fixture).SendDropped[NET_INET_SEND_DROP_REFUSED] == 1);
    CHECK(TakeError(fixture, &socket) == OS_EISCONNECTED);
    CHECK(TakeError(fixture, &socket) == OS_EOK);

    // A connect without a route fails with the error of UDP.
    CHECK_OK(Connect(fixture, &socket, 12, (uint8_t[4]) { 192, 0, 2, 1 }, 9));
    CHECK(Result(fixture, &socket, 12) == OS_ENETUNREACH);

    // A connect to the limited broadcast address is refused, even though the
    // stack has a route for it, and the socket keeps its peer.
    CheckBroadcastRoute(fixture);
    CHECK_OK(Connect(fixture, &socket, 13, (uint8_t[4]) { 255, 255, 255, 255 }, 67));
    CHECK(Result(fixture, &socket, 13) == OS_EPERMISSIONS);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK(port == 7000 && memcmp(bytes, g_peerAddress, 4) == 0);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// Datagrams with an address bind the socket by themselves. The payload goes
// from the pipe to the frame, also across the end of the ring, and the pipe
// space is free as soon as the datagram was sent.
static void
TestSendTo(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetInetStats_t stats;
    uint8_t        bytes[4];
    uint16_t       port;
    uint32_t       before;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    MoveToEnd(socket.Send, 100);
    CHECK(ClientSend(&socket, g_peerAddress, 7000, 300, 9));
    CHECK(FreeBytes(socket.Send) < PIPE_CAPACITY);
    before = atomic_load(&fixture->Wakes);
    SendReady(fixture, &socket);
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    // A second call before the worker ran wakes nobody.
    SendReady(fixture, &socket);
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CheckSent(&fixture->Sent[0], 40000, 7000, 300, 9);
    CHECK(FreeBytes(socket.Send) == PIPE_CAPACITY);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == 40000 && memcmp(bytes, (uint8_t[4]) { 0 }, 4) == 0);
    stats = InetStats(fixture);
    CHECK(stats.SendsAccepted == 1 && stats.SendsHeld == 0);

    // An empty datagram.
    CHECK(ClientSend(&socket, g_peerAddress, 7001, 0, 0));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 2);
    CheckSent(&fixture->Sent[1], 40000, 7001, 0, 0);

    // A datagram to a host without a route is dropped, and keeps the error
    // that SO_ERROR reports as ENETUNREACH. The pipes of the tests are too
    // small for a datagram above the MTU, which udp_test covers.
    CHECK(ClientSend(&socket, (uint8_t[4]) { 192, 0, 2, 1 }, 7003, 4, 1));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 2);
    CHECK(TakeError(fixture, &socket) == OS_ENETUNREACH);

    // A datagram to the limited broadcast address is refused, even though the
    // stack has a route for it, since there is no SO_BROADCAST option yet.
    // SO_ERROR reports it as EACCES.
    CheckBroadcastRoute(fixture);
    CHECK(ClientSend(&socket, (uint8_t[4]) { 255, 255, 255, 255 }, 67, 4, 1));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 2);
    CHECK(InetStats(fixture).SendDropped[NET_INET_SEND_DROP_REFUSED] == 2);
    CHECK(TakeError(fixture, &socket) == OS_EPERMISSIONS);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// The argument of the thread that sets the broadcast option of a socket.
typedef struct BroadcastSetter {
    NetInet_t*         Inet;
    NetInetSocketRef_t Ref;
} BroadcastSetter_t;

static void*
SetBroadcastMain(void* context)
{
    BroadcastSetter_t* setter = context;

    CHECK_OK(NetInetSocketSetBroadcast(setter->Inet, &setter->Ref, NET_INET_BROADCAST_ALLOWED));
    return NULL;
}

// The broadcast option is set on any thread, and the worker gives it to UDP
// before the next datagram or connect. Without it a datagram to the directed
// broadcast 10.0.0.255 or to 255.255.255.255 is dropped with OS_EPERMISSIONS
// for SO_ERROR, and a connect to one fails with it. With it both go to the
// Ethernet broadcast address.
static void
TestBroadcastOption(void)
{
    Fixture_t*            fixture = Start();
    TestSocket_t          socket;
    NetInetSocketRef_t    stale;
    BroadcastSetter_t     setter;
    pthread_t             thread;
    enum NetInetBroadcast broadcast;
    uint8_t               directed[4] = { 10, 0, 0, 255 };
    uint8_t               everyone[4] = { 255, 255, 255, 255 };

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    CheckBroadcastRoute(fixture);
    stale = socket.Ref;
    stale.Generation++;
    CHECK_OK(NetInetSocketGetBroadcast(fixture->Modules.Inet, &socket.Ref, &broadcast));
    CHECK(broadcast == NET_INET_BROADCAST_DENIED);
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketSetBroadcast(fixture->Modules.Inet, &socket.Ref,
                                                            (enum NetInetBroadcast)2));
    CHECK_STATUS(OS_ENOENT, NetInetSocketSetBroadcast(fixture->Modules.Inet, &stale, NET_INET_BROADCAST_ALLOWED));
    CHECK_STATUS(OS_ENOENT, NetInetSocketGetBroadcast(fixture->Modules.Inet, &stale, &broadcast));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketGetBroadcast(fixture->Modules.Inet, &socket.Ref, NULL));

    CHECK(ClientSend(&socket, directed, 9001, 4, 1));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 0 && TakeError(fixture, &socket) == OS_EPERMISSIONS);

    // Another thread sets the option. The next datagrams are broadcasts.
    setter.Inet = fixture->Modules.Inet;
    setter.Ref = socket.Ref;
    CHECK(pthread_create(&thread, NULL, SetBroadcastMain, &setter) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK_OK(NetInetSocketGetBroadcast(fixture->Modules.Inet, &socket.Ref, &broadcast));
    CHECK(broadcast == NET_INET_BROADCAST_ALLOWED);
    CHECK(ClientSend(&socket, directed, 9001, 4, 2));
    CHECK(ClientSend(&socket, everyone, 9001, 4, 3));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 2 && TakeError(fixture, &socket) == OS_EOK);
    CHECK(memcmp(fixture->Sent[0].Bytes, g_broadcastLink, NET_MAC_SIZE) == 0);
    CHECK(memcmp(&fixture->Sent[0].Bytes[ETHERNET_SIZE + 16], directed, 4) == 0);
    CHECK(memcmp(fixture->Sent[1].Bytes, g_broadcastLink, NET_MAC_SIZE) == 0);
    CHECK(memcmp(&fixture->Sent[1].Bytes[ETHERNET_SIZE + 16], everyone, 4) == 0);
    FinishTransmits(fixture);

    // A connect to the directed broadcast works with the option, and fails
    // without it.
    CHECK_OK(Connect(fixture, &socket, 21, directed, 9002));
    CHECK(Result(fixture, &socket, 21) == OS_EOK);
    CHECK_OK(NetInetSocketSetBroadcast(fixture->Modules.Inet, &socket.Ref, NET_INET_BROADCAST_DENIED));
    CHECK_OK(Connect(fixture, &socket, 22, everyone, 9002));
    CHECK(Result(fixture, &socket, 22) == OS_EPERMISSIONS);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// A datagram that waits for ARP is copied out of the pipe before UDP returns,
// so the pipe space is free at once, and the frame still carries its bytes.
static void
TestSendWaitsForNeighbor(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;

    OpenSocket(fixture, &socket, 1);
    MoveToEnd(socket.Send, 64);
    CHECK(ClientSend(&socket, g_peerAddress, 7000, 120, 3));
    SendReady(fixture, &socket);
    Drain(fixture);
    // Only the ARP request left.
    CHECK(fixture->SentCount == 1 && FreeBytes(socket.Send) == PIPE_CAPACITY);
    CHECK(InetStats(fixture).SendsAccepted == 1);

    // The client reuses the space, and the old bytes are gone.
    memset(socket.Send->buffer, 0xEE, PIPE_CAPACITY);
    CHECK(ClientSend(&socket, g_peerAddress, 7000, 120, 200));
    AnswerArp(fixture);
    CHECK(fixture->SentCount == 2);
    CheckSent(&fixture->Sent[1], 40000, 7000, 120, 3);
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 3);
    CheckSent(&fixture->Sent[2], 40000, 7000, 120, 200);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// Packets that are not datagrams, and addresses that cannot be used, are
// dropped and counted. Control data and the part of a long address after the
// IPv4 address are skipped.
static void
TestSendMalformed(void)
{
    Fixture_t*       fixture = Start();
    TestSocket_t     socket;
    NetInetStats_t   stats;
    struct packethdr header;
    struct sockaddr  address = InetAddress(g_peerAddress, 7000);
    uint8_t          longAddress[40] = { 0 };
    uint8_t          control[12] = { 0xAA };
    uint8_t          payload[64];
    uint8_t          tiny[4] = { 0 };
    streambuffer_packet_ctx_t packet;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    FillPayload(payload, sizeof(payload), 1);

    // A payload length beyond the bytes of the packet, a negative address
    // length, and a payload length that leaves out the control bytes.
    header = (struct packethdr) { .addresslen = ADDRESS_SIZE, .payloadlen = 30 };
    WriteMismatched(socket.Send, &header, ADDRESS_SIZE + 20);
    header = (struct packethdr) { .addresslen = -1, .payloadlen = 8 };
    WriteMismatched(socket.Send, &header, 8);
    header = (struct packethdr) { .addresslen = ADDRESS_SIZE, .controllen = 4, .payloadlen = 24 };
    WriteMismatched(socket.Send, &header, ADDRESS_SIZE + 24);
    // A payload length short of the bytes there are.
    header = (struct packethdr) { .addresslen = ADDRESS_SIZE, .payloadlen = 10 };
    WriteMismatched(socket.Send, &header, ADDRESS_SIZE + 20);
    // Negative lengths that add up to the bytes there are when the sum wraps
    // around: in the first sum, and in the second.
    header = (struct packethdr) { .addresslen = -1, .controllen = 1, .payloadlen = 20 };
    WriteMismatched(socket.Send, &header, 20);
    header = (struct packethdr) { .controllen = -1, .payloadlen = 21 };
    WriteMismatched(socket.Send, &header, 20);
    // A packet shorter than its header.
    CHECK(streambuffer_write_packet_start(socket.Send, sizeof(tiny), &g_noBlock, &packet) != 0);
    streambuffer_write_packet_data(tiny, sizeof(tiny), &packet);
    streambuffer_write_packet_end(&packet);
    // An address too short to name a host.
    header = (struct packethdr) { .addresslen = 7, .payloadlen = 4 };
    CHECK(WriteRawPacket(socket.Send, &header, &address, NULL, payload));
    SendReady(fixture, &socket);
    Drain(fixture);

    // A packet shorter than its header, followed in the ring by bytes that
    // would pass as a header whose lengths add up to the packet length minus
    // the header size, wrapped around. Only the length check stops it.
    MoveToEnd(socket.Send, PIPE_CAPACITY);
    CHECK(streambuffer_write_packet_start(socket.Send, sizeof(tiny), &g_noBlock, &packet) != 0);
    streambuffer_write_packet_data(tiny, sizeof(tiny), &packet);
    streambuffer_write_packet_end(&packet);
    {
        struct packethdr fake = { .payloadlen = (intmax_t)(sizeof(tiny) - HEADER_SIZE) };
        size_t           start = sizeof(size_t) + sizeof(tiny);

        memcpy(&socket.Send->buffer[start], (uint8_t*)&fake + sizeof(tiny), HEADER_SIZE - sizeof(tiny));
    }
    SendReady(fixture, &socket);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendDropped[NET_INET_SEND_DROP_MALFORMED] == 9 && fixture->SentCount == 0);
    CHECK(FreeBytes(socket.Send) == PIPE_CAPACITY && TakeError(fixture, &socket) == OS_EOK);

    // Another family is refused, and the error is kept.
    address.sa_family = AF_INET6;
    header = (struct packethdr) { .addresslen = ADDRESS_SIZE, .payloadlen = 4 };
    CHECK(WriteRawPacket(socket.Send, &header, &address, NULL, payload));
    address.sa_family = AF_INET;
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(InetStats(fixture).SendDropped[NET_INET_SEND_DROP_REFUSED] == 1);
    CHECK(TakeError(fixture, &socket) == OS_EAFNOSUPPORT);

    // Control data is skipped.
    header = (struct packethdr) { .addresslen = ADDRESS_SIZE, .controllen = sizeof(control), .payloadlen = 25 };
    CHECK(WriteRawPacket(socket.Send, &header, &address, control, payload));
    // An address longer than struct sockaddr_in is read up to its IPv4 part.
    memcpy(longAddress, &address, sizeof(address));
    memset(&longAddress[sizeof(address)], 0x77, sizeof(longAddress) - sizeof(address));
    header = (struct packethdr) { .addresslen = sizeof(longAddress), .payloadlen = 26 };
    CHECK(WriteRawPacket(socket.Send, &header, longAddress, NULL, payload));
    // An address of exactly the bytes up to the IPv4 address.
    header = (struct packethdr) { .addresslen = 8, .payloadlen = 27 };
    CHECK(WriteRawPacket(socket.Send, &header, &address, NULL, payload));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 3);
    CheckSent(&fixture->Sent[0], 40000, 7000, 25, 1);
    CheckSent(&fixture->Sent[1], 40000, 7000, 26, 1);
    CheckSent(&fixture->Sent[2], 40000, 7000, 27, 1);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// A send that fails after UDP's implicit bind still publishes the local port.
static void
TestRefusedSendPublishesBinding(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetPortTuple_t tuple;
    struct sockaddr local;
    uint8_t        far[4] = { 192, 0, 2, 7 };

    OpenSocket(fixture, &socket, 1);
    CHECK(ClientSend(&socket, far, 7000, 8, 1));
    SendReady(fixture, &socket);
    Drain(fixture);

    CHECK(fixture->SentCount == 0);
    CHECK(InetStats(fixture).SendDropped[NET_INET_SEND_DROP_REFUSED] == 1);
    CHECK(TakeError(fixture, &socket) != OS_EOK);
    CHECK_OK(NetUdpSocketGetTuple(fixture->Modules.Udp,
                                  &fixture->Modules.Inet->Records[socket.Ref.Slot].Udp.Socket, &tuple));
    CHECK(tuple.LocalPort != 0 && NetAddressIsUnspecified(&tuple.LocalAddress));
    CHECK_OK(NetInetSocketGetAddress(fixture->Modules.Inet, &socket.Ref, NET_INET_ADDRESS_LOCAL, &local));
    CHECK(ReadBe16((uint8_t*)local.sa_data) == tuple.LocalPort);
    CHECK(memcmp(&local.sa_data[2], (uint8_t[4]) { 0 }, 4) == 0);

    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// A socket has at most SendsPerSocket datagrams in UDP, and the worker reads
// at most SendBudget datagrams of one socket before it serves the next.
static void
TestSendLimitsAndTurns(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   first;
    TestSocket_t   second;
    NetInetStats_t stats;
    uint32_t       i;

    LearnPeer(fixture);
    OpenSocket(fixture, &first, 1);
    OpenSocket(fixture, &second, 2);
    for (i = 0; i < 6; i++) {
        CHECK(ClientSend(&first, g_peerAddress, 1000 + i, 8, 0));
    }
    for (i = 0; i < 3; i++) {
        CHECK(ClientSend(&second, g_peerAddress, 2000 + i, 8, 0));
    }
    SendReady(fixture, &first);
    SendReady(fixture, &second);
    Drain(fixture);

    // The two take turns of two datagrams. The first socket stops at four,
    // and its fifth waits.
    CHECK(fixture->SentCount == 7);
    {
        static const uint16_t order[7] = { 1000, 1001, 2000, 2001, 1002, 1003, 2002 };
        for (i = 0; i < 7; i++) {
            CHECK(ReadBe16(&fixture->Sent[i].Bytes[UDP_START + 2]) == order[i]);
        }
    }
    stats = InetStats(fixture);
    CHECK(stats.SendsAccepted == 7 && stats.SendsHeld == 1);
    CHECK(fixture->Modules.Inet->Records[first.Ref.Slot].Udp.SendsInFlight == 4);

    // The end of one datagram lets the held one go, and then the last.
    FinishSome(fixture, 1);
    CHECK(fixture->SentCount == 8);
    CHECK(ReadBe16(&fixture->Sent[7].Bytes[UDP_START + 2]) == 1004);
    FinishSome(fixture, 1);
    CHECK(fixture->SentCount == 9);
    CHECK(ReadBe16(&fixture->Sent[8].Bytes[UDP_START + 2]) == 1005);
    stats = InetStats(fixture);
    CHECK(stats.SendsHeld == 2 && stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 0);
    FinishTransmits(fixture);
    CHECK(InetStats(fixture).SendsCompleted == 9);
    CloseSocket(fixture, &first);
    CloseSocket(fixture, &second);
    Stop(fixture);
}

// A UDP socket that does not belong to the layer, as the DHCP client has one.
typedef struct ForeignSocket {
    NetUdpSocketRef_t Ref;
    uint32_t          Completed;
} ForeignSocket_t;

static void
ForeignReceive(void* context, uint64_t now, NetPacketContext_t* packets, NetPacketRef_t* payload,
               const NetUdpDatagram_t* datagram)
{
    CHECK_OK(NetPacketRelease(packets, payload));
}

static void
ForeignCompleted(void* context, oserr_t status)
{
    ((ForeignSocket_t*)context)->Completed++;
}

static void
OpenForeign(Fixture_t* fixture, ForeignSocket_t* socket)
{
    NetUdpHandlers_t handlers = {
        .Context = socket, .Receive = ForeignReceive, .SendCompleted = ForeignCompleted
    };

    memset(socket, 0, sizeof(*socket));
    CHECK_OK(NetUdpSocketOpen(fixture->Modules.Udp, &handlers, &socket->Ref));
}

static oserr_t
ForeignSend(Fixture_t* fixture, ForeignSocket_t* socket, const uint8_t* destination)
{
    NetAddress_t address;
    NetUdpSpan_t span = { .Data = "dhcp", .Length = 4 };

    NetAddressFromIpv4(destination, &address);
    return NetUdpSocketSendBytes(fixture->Modules.Udp, &socket->Ref, &address, 67, &span, 1, fixture->Now);
}

static uint16_t
SentPort(const Fixture_t* fixture, uint32_t index)
{
    return ReadBe16(&fixture->Sent[index].Bytes[UDP_START + 2]);
}

// When there is no room, a socket waits as long as UDP has a datagram under way,
// also if none of them is its own. The end of any datagram wakes the waiting
// sockets. Of two only one finds room, and the other keeps waiting with the same
// datagram.
static void
TestSendWithoutRoom(void)
{
    NetInetConfig_t config = TestInetConfig();
    Fixture_t*      fixture;
    TestSocket_t    first;
    TestSocket_t    second;
    TestSocket_t    third;
    NetInetStats_t  stats;
    uint32_t        i;

    // The bridge takes four datagrams of UDP.
    fixture = StartWith(&config, 6);
    LearnPeer(fixture);
    OpenSocket(fixture, &first, 1);
    OpenSocket(fixture, &second, 2);
    OpenSocket(fixture, &third, 3);
    for (i = 0; i < 4; i++) {
        CHECK(ClientSend(&first, g_peerAddress, 1000 + i, 8, 0));
    }
    SendReady(fixture, &first);
    Drain(fixture);
    CHECK(fixture->SentCount == 4);

    CHECK(ClientSend(&second, g_peerAddress, 2000, 8, 0));
    CHECK(ClientSend(&third, g_peerAddress, 3000, 8, 0));
    SendReady(fixture, &second);
    SendReady(fixture, &third);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(fixture->SentCount == 4 && stats.SendsHeld == 2 && stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 0);
    CHECK(FreeBytes(second.Send) < PIPE_CAPACITY && FreeBytes(third.Send) < PIPE_CAPACITY);

    // The end of a datagram of the first socket wakes both. The second one is
    // served first and sends, the third finds no room again.
    FinishSome(fixture, 1);
    CHECK(fixture->SentCount == 5 && SentPort(fixture, 4) == 2000);
    CHECK(FreeBytes(second.Send) == PIPE_CAPACITY && FreeBytes(third.Send) < PIPE_CAPACITY);
    FinishSome(fixture, 1);
    CHECK(fixture->SentCount == 6 && SentPort(fixture, 5) == 3000);
    CHECK(FreeBytes(third.Send) == PIPE_CAPACITY && InetStats(fixture).SendsHeld == 2);
    CHECK(TakeError(fixture, &second) == OS_EOK && TakeError(fixture, &third) == OS_EOK);
    CloseSocket(fixture, &first);
    CloseSocket(fixture, &second);
    CloseSocket(fixture, &third);
    Stop(fixture);
}

// With nothing under way in UDP no end would wake the socket, so its datagram is
// dropped and counted, and the error is kept.
static void
TestSendWithoutRoomOrWait(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetInetStats_t stats;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    fixture->TxFull = true;
    CHECK(ClientSend(&socket, g_peerAddress, 1000, 8, 0));
    SendReady(fixture, &socket);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 1 && stats.SendsHeld == 0 && stats.SendsAccepted == 0);
    CHECK(TakeError(fixture, &socket) == OS_EBUSY && FreeBytes(socket.Send) == PIPE_CAPACITY);
    CHECK(fixture->Modules.Inet->WaitMask == 0 && fixture->SentCount == 0);

    fixture->TxFull = false;
    CHECK(ClientSend(&socket, g_peerAddress, 1001, 8, 0));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 1 && SentPort(fixture, 0) == 1001);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// The DHCP client shares the places of UDP with the layer. While only datagrams
// of its socket are under way, a socket of the layer waits and is woken by the
// end of one of them, also if that socket was closed meanwhile.
static void
TestSendWaitsForForeignSocket(void)
{
    NetInetConfig_t config = TestInetConfig();
    Fixture_t*      fixture;
    ForeignSocket_t foreign;
    TestSocket_t    socket;
    NetInetStats_t  stats;
    uint32_t        i;

    // The bridge takes one datagram of UDP.
    fixture = StartWith(&config, 3);
    LearnPeer(fixture);
    OpenForeign(fixture, &foreign);
    OpenSocket(fixture, &socket, 1);
    CHECK_OK(ForeignSend(fixture, &foreign, g_peerAddress));
    CHECK(ClientSend(&socket, g_peerAddress, 1000, 8, 0));
    SendReady(fixture, &socket);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(fixture->SentCount == 1 && stats.SendsHeld == 1 && stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 0);

    FinishSome(fixture, 1);
    CHECK(foreign.Completed == 1 && fixture->SentCount == 2 && SentPort(fixture, 1) == 1000);
    FinishTransmits(fixture);

    // This time the datagram waits for a silent host, and the adapter is full.
    CHECK_OK(ForeignSend(fixture, &foreign, (uint8_t[4]) { 10, 0, 0, 20 }));
    Drain(fixture);
    fixture->TxFull = true;
    CHECK(ClientSend(&socket, g_peerAddress, 1001, 8, 0));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(InetStats(fixture).SendsHeld == 2);
    fixture->TxFull = false;
    CHECK_OK(NetUdpSocketClose(fixture->Modules.Udp, &foreign.Ref));
    Drain(fixture);
    CHECK(InetStats(fixture).SendsAccepted == 1);
    // Nobody answers the two ARP requests.
    for (i = 0; i < 2; i++) {
        fixture->Now += SECOND;
        Drain(fixture);
    }
    CHECK(SentPort(fixture, fixture->SentCount - 1) == 1001 && foreign.Completed == 1);
    CHECK(InetStats(fixture).SendsAccepted == 2);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// Sixteen datagrams wait for four silent hosts. They hold back neither another
// socket of the layer nor the DHCP client.
static void
TestSilentHosts(void)
{
    Fixture_t*      fixture = Start();
    ForeignSocket_t foreign;
    TestSocket_t    silent[4];
    TestSocket_t    socket;
    uint32_t        sent;
    uint32_t        i;
    uint32_t        j;

    LearnPeer(fixture);
    OpenForeign(fixture, &foreign);
    OpenSocket(fixture, &socket, 1);
    for (i = 0; i < 4; i++) {
        OpenSocket(fixture, &silent[i], 2 + i);
        for (j = 0; j < 4; j++) {
            CHECK(ClientSend(&silent[i], (uint8_t[4]) { 10, 0, 0, (uint8_t)(20 + i) }, 7000, 8, 0));
        }
        SendReady(fixture, &silent[i]);
    }
    Drain(fixture);
    CHECK(InetStats(fixture).SendsAccepted == 16 && NetUdpGetSendsInFlight(fixture->Modules.Udp) == 16);
    // Only the four ARP requests left.
    CHECK(fixture->SentCount == 4);

    for (i = 0; i < 4; i++) {
        sent = fixture->SentCount;
        CHECK(ClientSend(&socket, g_peerAddress, 1000 + i, 8, 0));
        SendReady(fixture, &socket);
        Drain(fixture);
        CHECK(fixture->SentCount == sent + 1 && SentPort(fixture, sent) == 1000 + i);
        CHECK_OK(ForeignSend(fixture, &foreign, g_peerAddress));
        CHECK(fixture->SentCount == sent + 2 && SentPort(fixture, sent + 1) == 67);
        FinishTransmits(fixture);
    }
    CHECK(InetStats(fixture).SendsHeld == 0 && foreign.Completed == 4);
    CHECK_OK(NetUdpSocketClose(fixture->Modules.Udp, &foreign.Ref));
    CloseSocket(fixture, &socket);
    for (i = 0; i < 4; i++) {
        CloseSocket(fixture, &silent[i]);
    }
    Stop(fixture);
}

// The datagrams of a closed socket keep their places in the bridge until they
// end. A socket that finds no room meanwhile waits for them, although no open
// socket has a datagram under way, and the end of the first one wakes it.
static void
TestSendWaitsForClosedSocket(void)
{
    NetInetConfig_t config = TestInetConfig();
    Fixture_t*      fixture;
    TestSocket_t    closed;
    TestSocket_t    waiting;
    NetInetStats_t  stats;
    uint32_t        i;

    // The bridge takes two datagrams of UDP.
    fixture = StartWith(&config, 4);
    LearnPeer(fixture);
    OpenSocket(fixture, &closed, 1);
    OpenSocket(fixture, &waiting, 2);
    for (i = 0; i < 2; i++) {
        CHECK(ClientSend(&closed, g_peerAddress, 1000 + i, 8, 0));
    }
    SendReady(fixture, &closed);
    Drain(fixture);
    CloseSocket(fixture, &closed);
    CHECK(fixture->SentCount == 2 && NetUdpGetSendsInFlight(fixture->Modules.Udp) == 2);

    CHECK(ClientSend(&waiting, g_peerAddress, 2000, 8, 0));
    SendReady(fixture, &waiting);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(fixture->SentCount == 2 && stats.SendsHeld == 1 && stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 0);
    CHECK(fixture->Modules.Inet->WaitMask == NetInetBit(waiting.Ref.Slot));

    FinishSome(fixture, 1);
    CHECK(fixture->SentCount == 3 && SentPort(fixture, 2) == 2000);
    CHECK(fixture->Modules.Inet->WaitMask == 0 && FreeBytes(waiting.Send) == PIPE_CAPACITY);
    FinishTransmits(fixture);

    // Every datagram has ended. The next one that finds no room is dropped.
    CHECK(NetUdpGetSendsInFlight(fixture->Modules.Udp) == 0);
    fixture->TxFull = true;
    CHECK(ClientSend(&waiting, g_peerAddress, 2001, 8, 0));
    SendReady(fixture, &waiting);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 1 && stats.SendsHeld == 1);
    CloseSocket(fixture, &waiting);
    Stop(fixture);
}

// A socket waits for room, and its link goes down. The datagrams that wait for a
// neighbor end then and wake it. The one that the adapter has ends with the
// result of the adapter.
static void
TestSendWaitsOverLinkLoss(void)
{
    struct ctt_netadapter_link link = { .sequence = 2, .status = CTT_NETADAPTER_LINK_STATUS_DOWN };
    NetInetConfig_t            config = TestInetConfig();
    Fixture_t*                 fixture;
    TestSocket_t               sending;
    TestSocket_t               waiting;
    NetInetStats_t             stats;

    // The bridge takes one datagram of UDP.
    fixture = StartWith(&config, 3);
    LearnPeer(fixture);
    OpenSocket(fixture, &sending, 1);
    OpenSocket(fixture, &waiting, 2);
    CHECK(ClientSend(&sending, g_peerAddress, 1000, 8, 0));
    CHECK(ClientSend(&sending, (uint8_t[4]) { 10, 0, 0, 20 }, 1001, 8, 0));
    SendReady(fixture, &sending);
    Drain(fixture);
    CHECK(ClientSend(&waiting, g_peerAddress, 2000, 8, 0));
    SendReady(fixture, &waiting);
    Drain(fixture);
    CHECK(NetUdpGetSendsInFlight(fixture->Modules.Udp) == 2 && InetStats(fixture).SendsHeld == 1);

    NetTestOnLink(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, &link);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendsFailed == 1 && stats.SendDropped[NET_INET_SEND_DROP_REFUSED] == 1);
    CHECK(TakeError(fixture, &sending) == OS_EHOSTUNREACHABLE);
    CHECK(fixture->Modules.Inet->WaitMask == 0 && NetUdpGetSendsInFlight(fixture->Modules.Udp) == 1);
    FinishTransmits(fixture);
    CHECK(NetUdpGetSendsInFlight(fixture->Modules.Udp) == 0 && InetStats(fixture).SendsCompleted == 1);
    CloseSocket(fixture, &sending);
    CloseSocket(fixture, &waiting);
    Stop(fixture);
}

// A new socket gets the record of a closed one, whose datagrams still wait for a
// silent host. They fail later, and the new socket gets neither their error nor
// their end.
static void
TestResultOfClosedSocket(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   closed;
    TestSocket_t   next;
    NetInetStats_t stats;
    uint32_t       i;

    LearnPeer(fixture);
    OpenSocket(fixture, &closed, 1);
    for (i = 0; i < 2; i++) {
        CHECK(ClientSend(&closed, (uint8_t[4]) { 10, 0, 0, 20 }, 7000, 8, 0));
    }
    SendReady(fixture, &closed);
    Drain(fixture);
    CloseSocket(fixture, &closed);

    OpenSocket(fixture, &next, 2);
    CHECK(next.Ref.Slot == closed.Ref.Slot);
    CHECK(ClientSend(&next, g_peerAddress, 1000, 8, 0));
    SendReady(fixture, &next);
    Drain(fixture);
    CHECK(fixture->Modules.Inet->Records[next.Ref.Slot].Udp.SendsInFlight == 1);

    // Nobody answers the two ARP requests.
    for (i = 0; i < 2; i++) {
        fixture->Now += SECOND;
        Drain(fixture);
    }
    CHECK(fixture->Modules.Inet->Records[next.Ref.Slot].Udp.SendsInFlight == 1);
    stats = InetStats(fixture);
    CHECK(stats.SendsFailed == 0 && stats.SendsCompleted == 0 && TakeError(fixture, &next) == OS_EOK);
    FinishTransmits(fixture);
    CHECK(InetStats(fixture).SendsCompleted == 1);
    CHECK(fixture->Modules.Inet->Records[next.Ref.Slot].Udp.SendsInFlight == 0);
    CloseSocket(fixture, &next);
    Stop(fixture);
}

// The queue of a neighbor holds four datagrams. A fifth drops the oldest, which
// is counted and is no error of its socket.
static void
TestSendQueueFull(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   first;
    TestSocket_t   second;
    NetInetStats_t stats;
    uint32_t       i;

    OpenSocket(fixture, &first, 1);
    OpenSocket(fixture, &second, 2);
    for (i = 0; i < 4; i++) {
        CHECK(ClientSend(&first, g_peerAddress, 1000 + i, 8, 0));
    }
    SendReady(fixture, &first);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendsAccepted == 4 && stats.SendsFailed == 0);

    CHECK(ClientSend(&second, g_peerAddress, 2000, 8, 0));
    SendReady(fixture, &second);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendsAccepted == 5 && stats.SendsFailed == 1 && stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 0);
    CHECK(TakeError(fixture, &first) == OS_EOK && TakeError(fixture, &second) == OS_EOK);
    CHECK(fixture->Modules.Inet->Records[first.Ref.Slot].Udp.SendsInFlight == 3);

    // One more drops the next oldest. The four that are left leave in order.
    CHECK(ClientSend(&second, g_peerAddress, 2001, 8, 0));
    SendReady(fixture, &second);
    Drain(fixture);
    // The waiting frames leave through the four control places of the bridge, and
    // the ARP request has one of them until it ends.
    FinishTransmits(fixture);
    AnswerArp(fixture);
    CHECK(fixture->SentCount == 5);
    CHECK(SentPort(fixture, 1) == 1002 && SentPort(fixture, 2) == 1003);
    CHECK(SentPort(fixture, 3) == 2000 && SentPort(fixture, 4) == 2001);
    FinishTransmits(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendsCompleted == 4 && stats.SendsFailed == 2);
    CHECK(TakeError(fixture, &first) == OS_EOK);
    CloseSocket(fixture, &first);
    CloseSocket(fixture, &second);
    Stop(fixture);
}

// A datagram that ends with an error keeps the error.
static void
TestSendFailsLater(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetInetStats_t stats;
    uint32_t       i;

    OpenSocket(fixture, &socket, 1);
    CHECK(ClientSend(&socket, g_peerAddress, 7000, 8, 0));
    SendReady(fixture, &socket);
    Drain(fixture);
    // ARP never gets an answer, and gives up.
    for (i = 0; i < 20; i++) {
        fixture->Now += SECOND;
        Drain(fixture);
        FinishTransmits(fixture);
    }
    stats = InetStats(fixture);
    CHECK(stats.SendsAccepted == 1 && stats.SendsFailed == 1 && stats.SendsCompleted == 0);
    CHECK(TakeError(fixture, &socket) == OS_EHOSTUNREACHABLE);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

static void
TestReceive(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    NetInetStats_t  stats;
    struct sockaddr source;
    uint8_t         frame[MAX_FRAME];
    uint8_t         payload[MAX_FRAME];
    uint8_t         expected[MAX_FRAME];
    uint8_t         received[MAX_FRAME];
    uint32_t        length;
    uint32_t        frameLength;
    uint32_t        wakes;

    OpenSocket(fixture, &socket, 77);
    CHECK_OK(Bind(fixture, &socket, 1, (uint8_t[4]) { 0 }, 5000));
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    fixture->EventCount = 0;

    // The second datagram wraps around the end of the ring.
    FillPayload(payload, 300, 40);
    MoveToEnd(socket.Receive, HEADER_SIZE + ADDRESS_SIZE + 8 + 8 + HEADER_SIZE + ADDRESS_SIZE + 100);
    frameLength = MakeDatagram(frame, 7000, 5000, payload, 8);
    OfferOnly(fixture, frame, frameLength);
    frameLength = MakeDatagram(frame, 7001, 5000, payload, 300);
    OfferOnly(fixture, frame, frameLength);
    Drain(fixture);
    // Both arrive in one pass, and the socket hears of them once, at the end
    // of the pass.
    CHECK(fixture->EventCount == 1 && CountEvents(fixture, 77, NET_INET_EVENT_RECEIVED) == 1);
    stats = InetStats(fixture);
    CHECK(stats.Received == 2 && stats.Notifications == 1);

    CHECK(ClientReceive(&socket, &source, received, &length));
    FillPayload(expected, 8, 40);
    CHECK(length == 8 && memcmp(received, expected, 8) == 0);
    CHECK(source.sa_family == AF_INET && source.sa_len == sizeof(source));
    CHECK(ReadBe16((uint8_t*)&source.sa_data[0]) == 7000 && memcmp(&source.sa_data[2], g_peerAddress, 4) == 0);
    CHECK(ClientReceive(&socket, &source, received, &length));
    FillPayload(expected, 300, 40);
    CHECK(length == 300 && memcmp(received, expected, 300) == 0);
    CHECK(ReadBe16((uint8_t*)&source.sa_data[0]) == 7001);
    CHECK(!ClientReceive(&socket, &source, received, &length));

    // A reader that sleeps on the pipe is woken once, and one that does not
    // is not.
    wakes = atomic_load(&NetTestDsWakes);
    Offer(fixture, frame, frameLength);
    CHECK(atomic_load(&NetTestDsWakes) == wakes);
    CHECK(ClientReceive(&socket, &source, received, &length));
    atomic_store(&socket.Receive->consumer_wait_word, 1);
    Offer(fixture, frame, frameLength);
    CHECK(atomic_load(&NetTestDsWakes) == wakes + 1);
    CHECK(ClientReceive(&socket, &source, received, &length));

    // An empty datagram is delivered with a zero-length payload.
    Offer(fixture, frame, MakeDatagram(frame, 7002, 5000, payload, 0));
    CHECK(ClientReceive(&socket, &source, received, &length));
    CHECK(length == 0 && ReadBe16((uint8_t*)&source.sa_data[0]) == 7002);

    // A datagram larger than the pipe is dropped as full without copying
    // payload bytes, and the pipe remains usable afterwards.
    {
        NetPacketStats_t before;
        NetPacketStats_t after;
        uint32_t         oversized = MakeDatagram(frame, 7003, 5000, payload, PIPE_CAPACITY);

        NetPacketGetStats(NetCoreGetPackets(fixture->Core), &before);
        Offer(fixture, frame, oversized);
        NetPacketGetStats(NetCoreGetPackets(fixture->Core), &after);
        CHECK(after.CopiedBytes - before.CopiedBytes == UDP_START + UDP_SIZE);
        stats = InetStats(fixture);
        CHECK(stats.ReceiveDropped[NET_INET_RECEIVE_DROP_FULL] == 1 && stats.Received == 5);
    }

    // A full pipe drops the datagram without copying its payload.
    frameLength = MakeDatagram(frame, 7001, 5000, payload, 300);
    Offer(fixture, frame, frameLength);
    Offer(fixture, frame, frameLength);
    {
        NetPacketStats_t before;
        NetPacketStats_t after;

        NetPacketGetStats(NetCoreGetPackets(fixture->Core), &before);
        Offer(fixture, frame, frameLength);
        NetPacketGetStats(NetCoreGetPackets(fixture->Core), &after);
        CHECK(after.CopiedBytes - before.CopiedBytes == UDP_START + UDP_SIZE);
    }
    stats = InetStats(fixture);
    CHECK(stats.ReceiveDropped[NET_INET_RECEIVE_DROP_FULL] == 2 && stats.Received == 7);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// A failed internal copy or invalid payload is dropped before reserving or
// publishing a pipe packet, and the next datagram can still be received
// normally.
static void
TestReceiveCopyFailure(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    socket;
    NetInetStats_t  stats;
    struct sockaddr source;
    uint8_t         frame[MAX_FRAME];
    uint8_t         payload[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uint8_t         received[MAX_FRAME];
    uint32_t        frameLength;
    uint32_t        length;

    OpenSocket(fixture, &socket, 77);
    CHECK_OK(Bind(fixture, &socket, 1, (uint8_t[4]) { 0 }, 5000));
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    fixture->EventCount = 0;

    frameLength = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));
    OfferOnly(fixture, frame, frameLength);
    // One ERROR line for this datagram, and one for the overlap below.
    fixture->ExpectedErrors = 2;
    NetInetTestFailReceiveCopy = true;
    Drain(fixture);
    NetInetTestFailReceiveCopy = false;

    stats = InetStats(fixture);
    CHECK(stats.ReceiveDropped[NET_INET_RECEIVE_DROP_INTERNAL] == 1 && stats.Received == 0);
    CHECK(fixture->EventCount == 0 && FreeBytes(socket.Receive) == PIPE_CAPACITY);
    CHECK(!ClientReceive(&socket, &source, received, &length));

    // A payload whose storage overlaps the receive pipe is caught by
    // NetPacketCheckCopy before reserving space in the pipe.
    {
        NetPacketConfig_t   config;
        NetPacketContext_t* localPackets = NULL;
        NetPacketRef_t      overlapping = NET_PACKET_REF_INVALID;
        NetStorageReturn_t  ret;
        NetUdpDatagram_t    datagram = { 0 };

        NetPacketConfigDefault(&config);
        CHECK_OK(NetPacketContextCreate(&config, &localPackets));
        CHECK_OK(NetPacketImport(localPackets, socket.Receive->buffer, sizeof(payload), 1, &overlapping));
        NetAddressFromIpv4(g_peerAddress, &datagram.Source);
        datagram.SourcePort = 7000;
        NetInetOnReceive(&fixture->Modules.Inet->Records[socket.Ref.Slot], fixture->Now,
                         localPackets, &overlapping, &datagram);
        CHECK(!NetPacketRefIsValid(&overlapping));
        CHECK_OK(NetStorageNextReturn(localPackets, fixture->Now, &ret));
        CHECK_OK(NetStorageCompleteReturn(localPackets, &ret));
        CHECK_OK(NetPacketContextDestroy(localPackets));
    }

    stats = InetStats(fixture);
    CHECK(stats.ReceiveDropped[NET_INET_RECEIVE_DROP_INTERNAL] == 2 && stats.Received == 0);
    CHECK(fixture->EventCount == 0 && FreeBytes(socket.Receive) == PIPE_CAPACITY);
    CHECK(!ClientReceive(&socket, &source, received, &length));

    Offer(fixture, frame, frameLength);
    CHECK(ClientReceive(&socket, &source, received, &length));
    CHECK(length == sizeof(payload) && memcmp(received, payload, sizeof(payload)) == 0);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// Datagrams for two sockets that arrive in one pass give each socket one
// notification at the end of that pass, and none before it ends.
static void
TestNotifyAtPassEnd(void)
{
    Fixture_t*      fixture = Start();
    TestSocket_t    first;
    TestSocket_t    second;
    uint8_t         frame[MAX_FRAME];
    uint8_t         payload[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uint32_t        length;

    OpenSocket(fixture, &first, 41);
    OpenSocket(fixture, &second, 42);
    CHECK_OK(Bind(fixture, &first, 1, (uint8_t[4]) { 0 }, 5000));
    CHECK(Result(fixture, &first, 1) == OS_EOK);
    CHECK_OK(Bind(fixture, &second, 2, (uint8_t[4]) { 0 }, 5001));
    CHECK(Result(fixture, &second, 2) == OS_EOK);
    fixture->EventCount = 0;

    length = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));
    OfferOnly(fixture, frame, length);
    OfferOnly(fixture, frame, length);
    OfferOnly(fixture, frame, length);
    length = MakeDatagram(frame, 7000, 5001, payload, sizeof(payload));
    OfferOnly(fixture, frame, length);
    CHECK(!NetCoreRunPass(fixture->Core));
    CHECK(InetStats(fixture).Received == 4 && fixture->EventCount == 2);
    CHECK(CountEvents(fixture, 41, NET_INET_EVENT_RECEIVED) == 1);
    CHECK(CountEvents(fixture, 42, NET_INET_EVENT_RECEIVED) == 1);
    Drain(fixture);
    CHECK(fixture->EventCount == 2 && InetStats(fixture).Notifications == 2);
    CloseSocket(fixture, &first);
    CloseSocket(fixture, &second);
    Stop(fixture);
}

// Sockets marked more than once before the notifications are sent are
// reported once each, and only sockets that got datagrams are reported.
static void
TestNotifyOncePerSocket(void)
{
    Fixture_t*   fixture = Start();
    NetInet_t*   inet = fixture->Modules.Inet;
    TestSocket_t first;
    TestSocket_t second;
    TestSocket_t third;

    OpenSocket(fixture, &first, 31);
    OpenSocket(fixture, &second, 32);
    OpenSocket(fixture, &third, 33);
    fixture->EventCount = 0;
    inet->NotifyMask |= NetInetBit(first.Ref.Slot);
    inet->NotifyMask |= NetInetBit(third.Ref.Slot);
    inet->NotifyMask |= NetInetBit(first.Ref.Slot);
    NetInetNotifyReceived(inet);
    CHECK(fixture->EventCount == 2 && inet->NotifyMask == 0);
    CHECK(CountEvents(fixture, 31, NET_INET_EVENT_RECEIVED) == 1 && CountEvents(fixture, 33, NET_INET_EVENT_RECEIVED) == 1);
    CHECK(CountEvents(fixture, 32, NET_INET_EVENT_RECEIVED) == 0 && InetStats(fixture).Notifications == 2);
    CloseSocket(fixture, &first);
    CloseSocket(fixture, &second);
    CloseSocket(fixture, &third);
    Stop(fixture);
}

// A pipe whose shared capacity changed is not used again, for sending or for
// receiving.
static void
TestBrokenPipe(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    NetInetStats_t stats;
    uint8_t        frame[MAX_FRAME];
    uint8_t        payload[8] = { 0 };
    uint32_t       length;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    CHECK_OK(Bind(fixture, &socket, 1, (uint8_t[4]) { 0 }, 5000));
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    socket.Receive->capacity = PIPE_CAPACITY / 2;
    length = MakeDatagram(frame, 7000, 5000, payload, sizeof(payload));
    Offer(fixture, frame, length);
    stats = InetStats(fixture);
    CHECK(stats.ReceiveDropped[NET_INET_RECEIVE_DROP_BROKEN_PIPE] == 1 && stats.BrokenPipes == 1);
    socket.Receive->capacity = PIPE_CAPACITY;
    Offer(fixture, frame, length);
    CHECK(InetStats(fixture).ReceiveDropped[NET_INET_RECEIVE_DROP_BROKEN_PIPE] == 2);

    // The send pipe of the socket is left alone as well.
    CHECK(ClientSend(&socket, g_peerAddress, 7000, 8, 0));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 0 && FreeBytes(socket.Send) < PIPE_CAPACITY);
    CHECK(InetStats(fixture).BrokenPipes == 1);
    CloseSocket(fixture, &socket);

    // A send pipe that changed breaks the socket too.
    OpenSocket(fixture, &socket, 2);
    CHECK(ClientSend(&socket, g_peerAddress, 7000, 8, 0));
    socket.Send->capacity = PIPE_CAPACITY * 2;
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 0 && InetStats(fixture).BrokenPipes == 2);
    socket.Send->capacity = PIPE_CAPACITY;
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// Runs one work item of the layer and nothing else. No pass ends, so what the item
// left in the masks can be looked at.
static void
RunLayerOnce(Fixture_t* fixture)
{
    const NetSchedulerSource_t* source = NULL;
    uint32_t                    i;

    for (i = 0; i < fixture->Core->ModuleCount; i++) {
        if (fixture->Core->Modules[i].Context == fixture->Modules.Inet) {
            source = &fixture->Core->Modules[i].Work;
        }
    }
    CHECK(source != NULL && NetTestHasWork(source, fixture->Now));
    NetTestRunOne(source, fixture->Now);
}

// A close stores its state before it marks the socket, and wakes the worker only
// if the socket had no mark. From then on every call finds no socket, and its UDP
// socket is gone before Released runs.
static void
TestClose(void)
{
    Fixture_t*         fixture = Start();
    NetInet_t*         inet = fixture->Modules.Inet;
    TestSocket_t       socket;
    TestSocket_t       next;
    NetInetSocketRef_t none;
    uint64_t           id;
    oserr_t            status;
    uint8_t            bytes[4];
    uint16_t           port;
    uint32_t           wakes;

    OpenSocket(fixture, &socket, 5);
    CHECK_OK(Bind(fixture, &socket, 1, g_ourAddress, 5000));
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    fixture->EventCount = 0;

    wakes = atomic_load(&fixture->Wakes);
    fixture->WatchedState = &inet->Records[socket.Ref.Slot].State;
    CHECK_OK(NetInetSocketClose(inet, &socket.Ref));
    fixture->WatchedState = NULL;
    CHECK(atomic_load(&fixture->Wakes) == wakes + 1 && fixture->StateAtWake == NET_INET_RECORD_CLOSING);

    CHECK_STATUS(OS_ENOENT, NetInetSocketClose(inet, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, Bind(fixture, &socket, 2, g_ourAddress, 5001));
    CHECK_STATUS(OS_ENOENT, Connect(fixture, &socket, 3, g_peerAddress, 7000));
    CHECK_STATUS(OS_ENOENT, NetInetSocketListen(inet, &socket.Ref, 4, 1));
    CHECK_STATUS(OS_ENOENT, NetInetSocketTakeResult(inet, &socket.Ref, &id, &status));
    CHECK_STATUS(OS_ENOENT, NetInetSocketNextIncoming(inet, &socket.Ref, &none));
    CHECK_STATUS(OS_ENOENT, NetInetSocketSendReady(inet, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(atomic_load(&fixture->Wakes) == wakes + 1 && fixture->ReleasedCount == 0);
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 1 && fixture->UdpSocketsAtRelease == 0 && fixture->EventCount == 0);
    FreePipes(&socket);

    // The port is free again. A close uses the mark that is there.
    OpenSocket(fixture, &next, 6);
    CHECK_OK(Bind(fixture, &next, 1, g_ourAddress, 5000));
    CHECK(Result(fixture, &next, 1) == OS_EOK);
    wakes = atomic_load(&fixture->Wakes);
    SendReady(fixture, &next);
    CHECK_OK(NetInetSocketClose(inet, &next.Ref));
    CHECK(atomic_load(&fixture->Wakes) == wakes + 1);
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 2);
    FreePipes(&next);
    Stop(fixture);
}

// A socket that is closed while its bind waits and a datagram is held is
// released once, after its UDP socket is gone, and no result is reported.
static void
TestCloseWithWork(void)
{
    NetInetConfig_t config = TestInetConfig();
    Fixture_t*      fixture;
    TestSocket_t    socket;
    TestSocket_t    other;
    NetInetStats_t  stats;
    uint64_t        bit;
    uint32_t        i;

    config.SendsPerSocket = 1;
    fixture = StartWith(&config, TEST_DATA_PLACES);
    OpenSocket(fixture, &socket, 5);
    for (i = 0; i < 3; i++) {
        CHECK(ClientSend(&socket, g_peerAddress, 7000, 8, 0));
    }
    SendReady(fixture, &socket);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendsAccepted == 1 && stats.SendsHeld == 1);

    CHECK_OK(Bind(fixture, &socket, 1, (uint8_t[4]) { 0 }, 5000));
    SendReady(fixture, &socket);
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));

    // The worker finds the bits of the socket in every mask. They go with it.
    bit = NetInetBit(socket.Ref.Slot);
    fixture->Modules.Inet->TakenMask |= bit;
    fixture->Modules.Inet->NotifyMask |= bit;
    CHECK((fixture->Modules.Inet->WaitMask & bit) != 0);
    CHECK((atomic_load(&fixture->Modules.Inet->ReadyMask) & bit) != 0);
    RunLayerOnce(fixture);
    CHECK(fixture->ReleasedCount == 1);
    CHECK((fixture->Modules.Inet->WaitMask & bit) == 0 && (fixture->Modules.Inet->TakenMask & bit) == 0);
    CHECK((fixture->Modules.Inet->NotifyMask & bit) == 0);
    CHECK((atomic_load(&fixture->Modules.Inet->ReadyMask) & bit) == 0);
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 1 && fixture->Released[0] == 5);
    CHECK(CountEvents(fixture, 5, NET_INET_EVENT_RESULT) == 0);
    CHECK(CountEvents(fixture, 5, NET_INET_EVENT_RECEIVED) == 0);
    FreePipes(&socket);

    // A ready bit that lands after the release, which SendReady can do when it
    // races the release, finds a free record and is ignored.
    atomic_fetch_or(&fixture->Modules.Inet->ReadyMask, bit);
    Drain(fixture);
    CHECK(InetStats(fixture).SendsAccepted == 1);

    // The slot is used again, and nothing of the old socket reaches it.
    OpenSocket(fixture, &other, 6);
    CHECK(other.Ref.Slot == socket.Ref.Slot);
    CHECK(fixture->Modules.Inet->Records[other.Ref.Slot].Udp.HeldState == NET_INET_HELD_NONE);
    AnswerArp(fixture);
    FinishTransmits(fixture);
    CHECK(InetStats(fixture).SendsAccepted == 1);
    CloseSocket(fixture, &other);
    Stop(fixture);
}

/**
 * The request slot. The stream sockets have their tests further down.
 */

static int
RequestState(Fixture_t* fixture, const TestSocket_t* socket)
{
    return atomic_load(&fixture->Modules.Inet->Records[socket->Ref.Slot].Request.State);
}

// A full send pipe does not keep a request out. Both use one mark, so the worker
// is woken once. The request runs first, and the datagrams follow without a mark
// of their own.
static void
TestRequestWithFullPipe(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    uint32_t     count = 0;
    uint32_t     wakes;
    uint32_t     i;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 5);
    while (ClientSend(&socket, g_peerAddress, 7000, 100, (uint8_t)count)) {
        count++;
    }
    CHECK(count > TEST_SENDS_PER_SOCKET);

    // The mark for the datagrams is still set when the request comes.
    wakes = atomic_load(&fixture->Wakes);
    SendReady(fixture, &socket);
    CHECK_OK(Bind(fixture, &socket, 1, g_ourAddress, 5000));
    CHECK(atomic_load(&fixture->Wakes) == wakes + 1);
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    CHECK(CountEvents(fixture, 5, NET_INET_EVENT_RESULT) == 1);
    CHECK(fixture->SentCount == TEST_SENDS_PER_SOCKET);
    // The datagrams that waited for room are sent while the first ones finish.
    while (fixture->Finished < fixture->SentCount) {
        FinishTransmits(fixture);
    }
    CHECK(fixture->SentCount == count);
    for (i = 0; i < count; i++) {
        CheckSent(&fixture->Sent[i], 5000, 7000, 100, (uint8_t)i);
    }

    // The mark of a request alone wakes the worker, which must find the request
    // then. It also stands for the datagram that is in the pipe by then.
    fixture->SentCount = 0;
    fixture->Finished = 0;
    wakes = atomic_load(&fixture->Wakes);
    fixture->WatchedState = &fixture->Modules.Inet->Records[socket.Ref.Slot].Request.State;
    CHECK_OK(Connect(fixture, &socket, 2, g_peerAddress, 7001));
    fixture->WatchedState = NULL;
    CHECK(atomic_load(&fixture->Wakes) == wakes + 1 && fixture->StateAtWake == NET_INET_REQUEST_QUEUED);
    CHECK(ClientSend(&socket, NULL, 0, 8, 3));
    CHECK(Result(fixture, &socket, 2) == OS_EOK);
    CHECK(fixture->SentCount == 1);
    CheckSent(&fixture->Sent[0], 5000, 7001, 8, 3);
    FinishTransmits(fixture);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// A mark for a datagram makes the worker look at a slot that a caller still
// writes. It leaves the slot alone and sends the datagram.
static void
TestRequestPreparing(void)
{
    Fixture_t*       fixture = Start();
    NetInet_t*       inet = fixture->Modules.Inet;
    TestSocket_t     socket;
    NetInetRecord_t* record;
    uint64_t         id;
    oserr_t          status;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 5);
    record = &inet->Records[socket.Ref.Slot];
    atomic_store(&record->Request.State, NET_INET_REQUEST_PREPARING);
    CHECK(ClientSend(&socket, g_peerAddress, 7000, 8, 1));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_PREPARING);
    CHECK(fixture->EventCount == 0 && fixture->SentCount == 1);
    CHECK_STATUS(OS_EBUSY, Connect(fixture, &socket, 1, g_peerAddress, 7001));
    CHECK_STATUS(OS_ENOENT, NetInetSocketTakeResult(inet, &socket.Ref, &id, &status));

    // The caller goes on, and the worker runs the whole request.
    record->Request.Type = NET_INET_REQUEST_CONNECT;
    record->Request.Id = 9;
    NetAddressFromIpv4(g_peerAddress, &record->Request.Address);
    record->Request.Port = 7002;
    atomic_store(&record->Request.State, NET_INET_REQUEST_QUEUED);
    NetInetMarkSocket(inet, &inet->ReadyMask, socket.Ref.Slot);
    CHECK(Result(fixture, &socket, 9) == OS_EOK);
    CHECK(fixture->EventCount == 1);
    CHECK(ClientSend(&socket, NULL, 0, 8, 2));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 2);
    CheckSent(&fixture->Sent[1], 0, 7002, 8, 2);
    FinishTransmits(fixture);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// A result that was not taken keeps the slot. A new request is refused and
// changes nothing, and a mark does not run the old one again.
static void
TestRequestReady(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    uint8_t      bytes[4];
    uint16_t     port;

    OpenSocket(fixture, &socket, 5);
    CHECK_OK(Bind(fixture, &socket, 1, g_ourAddress, 5000));
    Drain(fixture);
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_READY && fixture->EventCount == 1);
    CHECK_STATUS(OS_EBUSY, Bind(fixture, &socket, 2, g_ourAddress, 5001));
    CHECK_STATUS(OS_EBUSY, Connect(fixture, &socket, 3, g_peerAddress, 7000));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_READY && fixture->EventCount == 1);
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_IDLE);
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK_OK(Connect(fixture, &socket, 4, g_peerAddress, 7000));
    CHECK(Result(fixture, &socket, 4) == OS_EOK);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// A request that is QUEUED when its socket is closed never runs, and the next
// socket of the slot starts with a free slot.
static void
TestRequestClosed(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  socket;
    TestSocket_t  next;
    NetUdpStats_t stats;

    OpenSocket(fixture, &socket, 5);
    CHECK_OK(Bind(fixture, &socket, 1, g_ourAddress, 5000));
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_QUEUED);
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 1);
    NetUdpGetStats(fixture->Modules.Udp, &stats);
    CHECK(fixture->EventCount == 0 && stats.Sockets == 0);
    FreePipes(&socket);

    OpenSocket(fixture, &next, 6);
    CHECK(next.Ref.Slot == socket.Ref.Slot && RequestState(fixture, &next) == NET_INET_REQUEST_IDLE);
    SendReady(fixture, &next);
    Drain(fixture);
    CHECK(fixture->EventCount == 0);
    CHECK_OK(Bind(fixture, &next, 2, g_ourAddress, 5000));
    CHECK(Result(fixture, &next, 2) == OS_EOK);
    CloseSocket(fixture, &next);
    Stop(fixture);
}

// A shutdown releases every socket, and refuses new ones.
static void
TestShutdown(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t sockets[3];
    TestSocket_t late;
    uint32_t     i;

    for (i = 0; i < 3; i++) {
        OpenSocket(fixture, &sockets[i], 10 + i);
    }
    CHECK_OK(Bind(fixture, &sockets[0], 1, (uint8_t[4]) { 0 }, 5000));
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(fixture->ReleasedCount == 3 && InetStats(fixture).Sockets == 0);
    CHECK_STATUS(OS_ENOTCONNECTED, TryOpenSocket(fixture, &late, 20));
    FreePipes(&late);
    for (i = 0; i < 3; i++) {
        FreePipes(&sockets[i]);
    }
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// The hook of NetInetSocketOpen has no context, so what it needs is kept here.
typedef struct OpenCrossing {
    Fixture_t* Fixture;
    // The call of the hook that starts the shutdown, and the calls so far.
    uint32_t   At;
    uint32_t   Calls;
} OpenCrossing_t;

static OpenCrossing_t g_openCrossing;

// Starts the shutdown of the stack in the middle of an open. The record that is
// being opened keeps the stack.
static void
ShutdownInOpen(void)
{
    if (++g_openCrossing.Calls == g_openCrossing.At) {
        CHECK_STATUS(OS_EBUSY, NetCoreShutdown(g_openCrossing.Fixture->Core));
    }
}

// The shutdown starts while a socket is opened. Before the first look of the open
// at the layer the open fails and gives its record back. Before the second one it
// succeeds, and the worker is woken to close the socket.
static void
TestOpenCrossesShutdown(void)
{
    static const enum NetInetSocketKind kinds[2] = { NET_INET_SOCKET_DATAGRAM, NET_INET_SOCKET_STREAM };
    Fixture_t*                          fixture;
    TestSocket_t                        socket;
    uint32_t                            wakes;
    uint32_t                            i;
    oserr_t                             status;

    for (i = 0; i < 4; i++) {
        fixture = Start();
        wakes = atomic_load(&fixture->Wakes);
        g_openCrossing = (OpenCrossing_t) { .Fixture = fixture, .At = 1 + (i % 2) };
        NetInetTestBeforeOpen = ShutdownInOpen;
        status = TryOpenKind(fixture, kinds[i / 2], &socket, 5);
        NetInetTestBeforeOpen = NULL;
        CHECK(fixture->ReleasedCount == 0);
        if (g_openCrossing.At == 1) {
            CHECK_STATUS(OS_ENOTCONNECTED, status);
            CHECK(InetStats(fixture).Sockets == 0 && atomic_load(&fixture->Wakes) == wakes);
            CHECK_OK(NetCoreShutdown(fixture->Core));
            CHECK(fixture->ReleasedCount == 0);
        } else {
            CHECK_OK(status);
            CHECK(InetStats(fixture).Sockets == 1 && atomic_load(&fixture->Wakes) == wakes + 1);
            CHECK_OK(NetCoreShutdown(fixture->Core));
            CHECK(fixture->ReleasedCount == 1 && fixture->Released[0] == 5);
            CHECK_STATUS(OS_ENOENT, NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
        }
        FreePipes(&socket);
        Stop(fixture);
    }
}

// The shutdown starts between the two steps of a close, when the socket is
// CLOSING and has no mark yet. The mark then closes it. A close that comes after
// the shutdown finds no socket. Either way the socket is released once.
static void
TestCloseCrossesShutdown(void)
{
    Fixture_t*   fixture = Start();
    NetInet_t*   inet = fixture->Modules.Inet;
    TestSocket_t sockets[4];
    uint64_t     held;
    uint32_t     keys = 0;
    uint32_t     i;

    for (i = 0; i < 4; i++) {
        CHECK_OK(TryOpenKind(fixture, i % 2 == 0 ? NET_INET_SOCKET_DATAGRAM : NET_INET_SOCKET_STREAM, &sockets[i],
                             i));
    }
    for (i = 0; i < 2; i++) {
        CHECK_OK(NetInetSocketClose(inet, &sockets[i].Ref));
    }
    held = atomic_exchange(&inet->ReadyMask, 0);
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(fixture->Core));
    CHECK(fixture->ReleasedCount == 2 && InetStats(fixture).Sockets == 2);
    for (i = 2; i < 4; i++) {
        CHECK_STATUS(OS_ENOENT, NetInetSocketClose(inet, &sockets[i].Ref));
    }
    atomic_store(&inet->ReadyMask, held);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(fixture->ReleasedCount == 4);
    for (i = 0; i < 4; i++) {
        keys |= 1U << fixture->Released[i];
        FreePipes(&sockets[i]);
    }
    CHECK(keys == 0xF);
    Stop(fixture);
}

/**
 * Stream sockets. The test plays the peer: it builds the segments with the
 * sequence numbers it holds itself, and reads what the stack sent from the
 * adapter.
 */

#define FIN 0x01
#define SYN 0x02
#define RST 0x04
#define ACK 0x10

#define TCP_SIZE    20
#define PEER_PORT   7000
#define PEER_ISN    0x10000000U
#define PEER_WINDOW 5000
#define PEER_MSS    1200
#define MILLISECOND 1000000ULL

// One connection as the peer sees it. Next is the next sequence number of the
// peer, and Ack the next one it expects from the stack.
typedef struct Peer {
    uint16_t LocalPort;
    uint16_t RemotePort;
    uint32_t Next;
    uint32_t Ack;
} Peer_t;

static uint32_t
ReadBe32(const uint8_t* bytes)
{
    return ((uint32_t)ReadBe16(&bytes[0]) << 16) | ReadBe16(&bytes[2]);
}

static void
WriteBe32(uint8_t* bytes, uint32_t value)
{
    WriteBe16(&bytes[0], (uint16_t)(value >> 16));
    WriteBe16(&bytes[2], (uint16_t)(value & 0xFFFF));
}

// Builds a segment from the peer to this host. A SYN carries the MSS option.
static uint32_t
MakeSegment(uint8_t* frame, const Peer_t* peer, uint32_t sequence, uint8_t flags, const uint8_t* text,
            uint32_t textLength)
{
    // The pseudo header and the segment behind it, for the checksum. The spare
    // byte pads a segment of an odd length.
    uint8_t  sum[12 + MAX_FRAME + 1] = { 0 };
    uint8_t* ip = &frame[ETHERNET_SIZE];
    uint8_t* tcp = &ip[IPV4_SIZE];
    uint32_t header = (flags & SYN) != 0 ? TCP_SIZE + 4 : TCP_SIZE;
    uint32_t length = header + textLength;
    uint32_t total = IPV4_SIZE + length;

    memset(frame, 0, MAX_FRAME);
    PutEthernet(frame, g_ourLink, g_peerLink, 0x0800);
    ip[0] = 0x45;
    WriteBe16(&ip[2], (uint16_t)total);
    ip[8] = 50;
    ip[9] = NET_IP_PROTOCOL_TCP;
    memcpy(&ip[12], g_peerAddress, 4);
    memcpy(&ip[16], g_ourAddress, 4);
    WriteBe16(&ip[10], Checksum(ip, IPV4_SIZE));

    WriteBe16(&tcp[0], peer->RemotePort);
    WriteBe16(&tcp[2], peer->LocalPort);
    WriteBe32(&tcp[4], sequence);
    WriteBe32(&tcp[8], (flags & ACK) != 0 ? peer->Ack : 0);
    tcp[12] = (uint8_t)((header / 4) << 4);
    tcp[13] = flags;
    WriteBe16(&tcp[14], PEER_WINDOW);
    if ((flags & SYN) != 0) {
        tcp[20] = 2;
        tcp[21] = 4;
        WriteBe16(&tcp[22], PEER_MSS);
    }
    if (textLength != 0) {
        memcpy(&tcp[header], text, textLength);
    }
    memcpy(&sum[0], &ip[12], 8);
    sum[9] = NET_IP_PROTOCOL_TCP;
    WriteBe16(&sum[10], (uint16_t)length);
    memcpy(&sum[12], tcp, length);
    WriteBe16(&tcp[16], Checksum(sum, 12 + length + (length & 1)));
    return ETHERNET_SIZE + total < 60 ? 60 : ETHERNET_SIZE + total;
}

// Hands a segment of the peer to the stack without running it. The text is
// that of FillPayload.
static void
PeerOffer(Fixture_t* fixture, const Peer_t* peer, uint32_t sequence, uint8_t flags, uint32_t textLength, uint8_t seed)
{
    uint8_t frame[MAX_FRAME];
    uint8_t text[MAX_FRAME];

    FillPayload(text, textLength, seed);
    OfferOnly(fixture, frame, MakeSegment(frame, peer, sequence, flags, text, textLength));
}

// Sends the next segment of the peer and moves its sequence number on.
static void
PeerSend(Fixture_t* fixture, Peer_t* peer, uint8_t flags, uint32_t textLength, uint8_t seed)
{
    PeerOffer(fixture, peer, peer->Next, flags, textLength, seed);
    peer->Next += textLength + ((flags & (SYN | FIN)) != 0 ? 1 : 0);
    Drain(fixture);
}

static const uint8_t*
SentTcp(const Fixture_t* fixture, uint32_t index)
{
    const uint8_t* ip = &fixture->Sent[index].Bytes[ETHERNET_SIZE];

    CHECK(index < fixture->SentCount && ip[9] == NET_IP_PROTOCOL_TCP);
    CHECK(memcmp(&ip[12], g_ourAddress, 4) == 0 && memcmp(&ip[16], g_peerAddress, 4) == 0);
    return &fixture->Sent[index].Bytes[ETHERNET_SIZE + IPV4_SIZE];
}

// Checks the flags, the sequence number and the text of a sent segment. The
// text is that of FillPayload.
static void
CheckSegment(const Fixture_t* fixture, uint32_t index, uint8_t flags, uint32_t sequence, uint32_t length, uint8_t seed)
{
    const uint8_t* tcp = SentTcp(fixture, index);
    uint32_t       header = (uint32_t)(tcp[12] >> 4) * 4;
    uint8_t        expected[MAX_FRAME];

    // PSH says nothing about the state of the connection.
    CHECK((tcp[13] & (FIN | SYN | RST | ACK)) == flags);
    CHECK(ReadBe32(&tcp[4]) == sequence);
    CHECK(fixture->Sent[index].Length == ETHERNET_SIZE + IPV4_SIZE + header + length);
    FillPayload(expected, length, seed);
    CHECK(memcmp(&tcp[header], expected, length) == 0);
}

// Reports every transmit and forgets the frames.
static void
ClearSent(Fixture_t* fixture)
{
    FinishTransmits(fixture);
    fixture->SentCount = 0;
    fixture->Finished = 0;
}

// Moves the clock in steps of 100 ms. The frames sent meanwhile are forgotten.
static void
RunFor(Fixture_t* fixture, uint64_t nanoseconds)
{
    uint64_t end = fixture->Now + nanoseconds;

    while (fixture->Now < end) {
        fixture->Now += 100 * MILLISECOND;
        Drain(fixture);
        ClearSent(fixture);
    }
}

static NetTcpStats_t
TcpStats(Fixture_t* fixture)
{
    NetTcpStats_t stats;

    NetTcpGetStats(fixture->Modules.Tcp, &stats);
    return stats;
}

static NetInetRecord_t*
RecordOf(Fixture_t* fixture, const TestSocket_t* socket)
{
    return &fixture->Modules.Inet->Records[socket->Ref.Slot];
}

static void
OpenStream(Fixture_t* fixture, TestSocket_t* socket, uint64_t key)
{
    CHECK_OK(TryOpenKind(fixture, NET_INET_SOCKET_STREAM, socket, key));
}

// Starts a connect and reads the SYN.
static void
StartConnect(Fixture_t* fixture, TestSocket_t* socket, uint64_t requestId, Peer_t* peerOut)
{
    const uint8_t* tcp;

    CHECK_OK(Connect(fixture, socket, requestId, g_peerAddress, PEER_PORT));
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    tcp = SentTcp(fixture, 0);
    CHECK((tcp[13] & (FIN | SYN | RST | ACK)) == SYN && ReadBe16(&tcp[2]) == PEER_PORT);
    CHECK(ReadBe16(&tcp[14]) == PIPE_CAPACITY);
    peerOut->LocalPort = ReadBe16(&tcp[0]);
    peerOut->RemotePort = PEER_PORT;
    peerOut->Next = PEER_ISN;
    peerOut->Ack = ReadBe32(&tcp[4]) + 1;
    ClearSent(fixture);
}

// Opens a socket and connects it. The frames of the handshake are forgotten.
static void
OpenConnected(Fixture_t* fixture, TestSocket_t* socket, uint64_t key, Peer_t* peerOut)
{
    OpenStream(fixture, socket, key);
    StartConnect(fixture, socket, 1, peerOut);
    PeerSend(fixture, peerOut, SYN | ACK, 0, 0);
    CHECK(Result(fixture, socket, 1) == OS_EOK);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, ACK, peerOut->Ack, 0, 0);
    ClearSent(fixture);
    fixture->EventCount = 0;
}

// Writes the bytes of FillPayload into the send pipe, as many as fit.
static uint32_t
ClientWrite(TestSocket_t* socket, uint32_t length, uint8_t seed)
{
    streambuffer_rw_options_t options = { .flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL };
    uint8_t                   bytes[PIPE_CAPACITY * 2];

    CHECK(length <= sizeof(bytes));
    FillPayload(bytes, length, seed);
    return (uint32_t)streambuffer_stream_out(socket->Send, bytes, length, &options);
}

// Reads what the receive pipe has, at most limit bytes, and checks that they
// are those of FillPayload.
static uint32_t
ClientRead(TestSocket_t* socket, uint32_t limit, uint8_t seed)
{
    streambuffer_rw_options_t options = { .flags = STREAMBUFFER_NO_BLOCK | STREAMBUFFER_ALLOW_PARTIAL };
    uint8_t                   bytes[PIPE_CAPACITY];
    uint8_t                   expected[PIPE_CAPACITY];
    uint32_t                  length;

    CHECK(limit <= sizeof(bytes));
    length = (uint32_t)streambuffer_stream_in(socket->Receive, bytes, limit, &options);
    FillPayload(expected, length, seed);
    CHECK(memcmp(bytes, expected, length) == 0);
    return length;
}

static bool
IsEnded(streambuffer_t* pipe)
{
    return streambuffer_has_option(pipe, STREAMBUFFER_ENDED) != 0;
}

// Closes a socket that TCP releases without help of the peer.
static void
CloseStream(Fixture_t* fixture, TestSocket_t* socket)
{
    CloseSocket(fixture, socket);
    ClearSent(fixture);
}

// Closes a connected socket in both directions, with the peer playing along.
static void
FinishStream(Fixture_t* fixture, TestSocket_t* socket, Peer_t* peer)
{
    uint32_t released = fixture->ReleasedCount;

    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket->Ref));
    Drain(fixture);
    peer->Ack++;
    PeerSend(fixture, peer, FIN | ACK, 0, 0);
    ClearSent(fixture);
    CHECK(fixture->ReleasedCount == released + 1 && fixture->Released[released] == socket->Key);
    FreePipes(socket);
}

// A stream socket that is never used opens no TCP socket and is released by its
// close.
static void
TestStreamOpenAndClose(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    uint8_t      bytes[4];
    uint16_t     port;

    OpenStream(fixture, &socket, 1);
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(TcpStats(fixture).Sockets == 0 && InetStats(fixture).Sockets == 1);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == 0);
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CloseStream(fixture, &socket);
    CHECK(fixture->ReleasedCount == 1 && fixture->EventCount == 0);
    Stop(fixture);
}

static void
TestStreamBind(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    TestSocket_t other;
    uint8_t      bytes[4];
    uint16_t     port;

    OpenStream(fixture, &socket, 1);
    OpenStream(fixture, &other, 2);
    CHECK_OK(Bind(fixture, &socket, 1, g_ourAddress, 5000));
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    CHECK(CountEvents(fixture, 1, NET_INET_EVENT_RESULT) == 1);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == 5000 && memcmp(bytes, g_ourAddress, 4) == 0);
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK_OK(Bind(fixture, &socket, 2, g_ourAddress, 5001));
    CHECK(Result(fixture, &socket, 2) == OS_EINVALPARAMS);
    CHECK_OK(Bind(fixture, &other, 3, g_ourAddress, 5000));
    CHECK(Result(fixture, &other, 3) == OS_EADDRINUSE);

    // The port tables of TCP and UDP are apart, and a close frees the port.
    CHECK(TcpStats(fixture).Sockets == 2);
    CloseStream(fixture, &socket);
    CHECK(TcpStats(fixture).Sockets == 1);
    CHECK_OK(Bind(fixture, &other, 4, g_ourAddress, 5000));
    CHECK(Result(fixture, &other, 4) == OS_EOK);
    CloseStream(fixture, &other);
    Stop(fixture);
}

// The result of a connect comes with the end of the handshake, and the peer is
// only published then.
static void
TestStreamConnect(void)
{
    Fixture_t*   fixture = Start();
    NetInet_t*   inet = fixture->Modules.Inet;
    TestSocket_t socket;
    Peer_t       peer;
    uint64_t     id;
    oserr_t      status;
    uint8_t      bytes[4];
    uint16_t     port;

    LearnPeer(fixture);
    OpenStream(fixture, &socket, 1);
    CHECK_OK(Bind(fixture, &socket, 1, (uint8_t[4]) { 0 }, 5000));
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    fixture->EventCount = 0;
    StartConnect(fixture, &socket, 2, &peer);
    CHECK(peer.LocalPort == 5000);

    CHECK(fixture->EventCount == 0);
    CHECK_STATUS(OS_ENOENT, NetInetSocketTakeResult(inet, &socket.Ref, &id, &status));
    CHECK_STATUS(OS_EBUSY, Connect(fixture, &socket, 3, g_peerAddress, PEER_PORT));
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == 5000 && memcmp(bytes, g_ourAddress, 4) == 0);
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));

    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(fixture->EventCount == 1 && CountEvents(fixture, 1, NET_INET_EVENT_RESULT) == 1);
    CHECK(Result(fixture, &socket, 2) == OS_EOK);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK(port == PEER_PORT && memcmp(bytes, g_peerAddress, 4) == 0);

    // A connection takes no second connect and no bind, and stays as it is.
    CHECK_OK(Connect(fixture, &socket, 4, g_peerAddress, PEER_PORT));
    CHECK(Result(fixture, &socket, 4) == OS_EISCONNECTED);
    CHECK_OK(Bind(fixture, &socket, 5, g_ourAddress, 5001));
    CHECK(Result(fixture, &socket, 5) == OS_EINVALPARAMS);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK(port == PEER_PORT);
    ClearSent(fixture);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// Checks a socket whose handshake failed: the status is the result, nothing is
// left for SO_ERROR, both pipes are ended, and it takes no second connect.
static void
CheckConnectFailed(Fixture_t* fixture, TestSocket_t* socket, oserr_t status)
{
    uint8_t  bytes[4];
    uint16_t port;

    CHECK(Result(fixture, socket, 1) == status);
    CHECK(CountEvents(fixture, socket->Key, NET_INET_EVENT_RESULT) == 1);
    CHECK(CountEvents(fixture, socket->Key, NET_INET_EVENT_ENDED) == 0);
    CHECK(TakeError(fixture, socket) == OS_EOK);
    CHECK(IsEnded(socket->Send) && IsEnded(socket->Receive));
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK_OK(Connect(fixture, socket, 2, g_peerAddress, PEER_PORT));
    CHECK(Result(fixture, socket, 2) == OS_EINVALPARAMS);
    SendReady(fixture, socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 0);
    CloseStream(fixture, socket);
}

static void
TestStreamConnectFails(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;

    // The link address of the peer never comes.
    OpenStream(fixture, &socket, 1);
    CHECK_OK(Connect(fixture, &socket, 1, g_peerAddress, PEER_PORT));
    RunFor(fixture, 30 * SECOND);
    CheckConnectFailed(fixture, &socket, OS_EHOSTUNREACHABLE);

    LearnPeer(fixture);
    OpenStream(fixture, &socket, 2);
    StartConnect(fixture, &socket, 1, &peer);
    PeerSend(fixture, &peer, RST | ACK, 0, 0);
    CheckConnectFailed(fixture, &socket, OS_ECONNREFUSED);

    // The peer never answers.
    OpenStream(fixture, &socket, 3);
    StartConnect(fixture, &socket, 1, &peer);
    RunFor(fixture, 30 * SECOND);
    CheckConnectFailed(fixture, &socket, OS_ETIMEOUT);

    // A connect that TCP refuses at once changes nothing, so the next one can
    // succeed.
    OpenStream(fixture, &socket, 4);
    CHECK_OK(Connect(fixture, &socket, 1, (uint8_t[4]) { 192, 0, 2, 1 }, PEER_PORT));
    CHECK(Result(fixture, &socket, 1) == OS_ENETUNREACH);
    CHECK_OK(Connect(fixture, &socket, 2, g_peerAddress, 0));
    CHECK(Result(fixture, &socket, 2) == OS_EINVALPARAMS);
    CHECK_OK(Connect(fixture, &socket, 3, (uint8_t[4]) { 10, 0, 0, 255 }, PEER_PORT));
    CHECK(Result(fixture, &socket, 3) == OS_EPERMISSIONS);
    CHECK(!IsEnded(socket.Send) && !IsEnded(socket.Receive));
    StartConnect(fixture, &socket, 4, &peer);
    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(Result(fixture, &socket, 4) == OS_EOK);
    ClearSent(fixture);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// A close while the handshake runs drops the connection and its result.
static void
TestStreamConnectClosed(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenStream(fixture, &socket, 1);
    StartConnect(fixture, &socket, 1, &peer);
    CloseSocket(fixture, &socket);
    CHECK(fixture->EventCount == 0 && fixture->SentCount == 0);
    CHECK(TcpStats(fixture).Sockets == 0 && InetStats(fixture).Sockets == 0);

    // The answer of the peer finds no connection and is reset.
    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, RST, peer.Ack, 0, 0);
    ClearSent(fixture);

    // The same after the SYN of the peer crossed ours, where the peer hears of
    // the end.
    OpenStream(fixture, &socket, 2);
    StartConnect(fixture, &socket, 1, &peer);
    PeerSend(fixture, &peer, SYN, 0, 0);
    ClearSent(fixture);
    CloseSocket(fixture, &socket);
    CHECK(fixture->EventCount == 0 && fixture->SentCount == 1);
    CHECK((SentTcp(fixture, 0)[13] & RST) != 0);
    CHECK(TcpStats(fixture).Sockets == 0);
    Stop(fixture);
}

// A connect that waits for its handshake runs once, however often its socket is
// marked, and it keeps the slot.
static void
TestStreamRequestPending(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenStream(fixture, &socket, 1);
    StartConnect(fixture, &socket, 1, &peer);
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_PENDING);
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_PENDING);
    CHECK(fixture->EventCount == 0 && fixture->SentCount == 0);
    CHECK_STATUS(OS_EBUSY, NetInetSocketListen(fixture->Modules.Inet, &socket.Ref, 2, 1));
    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(fixture->EventCount == 1 && Result(fixture, &socket, 1) == OS_EOK);
    ClearSent(fixture);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// A stream socket that is closed while its request is QUEUED never connects.
// One whose handshake ends between the close and its work item reports nothing.
static void
TestStreamRequestClosed(void)
{
    Fixture_t*       fixture = Start();
    NetInet_t*       inet = fixture->Modules.Inet;
    TestSocket_t     socket;
    NetInetRecord_t* record;
    Peer_t           peer;
    uint64_t         held;

    LearnPeer(fixture);
    OpenStream(fixture, &socket, 1);
    CHECK_OK(Connect(fixture, &socket, 1, g_peerAddress, PEER_PORT));
    CHECK_OK(NetInetSocketClose(inet, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, NetInetSocketListen(inet, &socket.Ref, 2, 1));
    record = RecordOf(fixture, &socket);
    CHECK(atomic_load(&record->State) == NET_INET_RECORD_CLOSING);
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_QUEUED);
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 1 && fixture->EventCount == 0 && fixture->SentCount == 0);
    CHECK(TcpStats(fixture).Sockets == 0);
    FreePipes(&socket);

    // The mark for the close is held back until the peer answered.
    OpenStream(fixture, &socket, 2);
    StartConnect(fixture, &socket, 1, &peer);
    CHECK_OK(NetInetSocketClose(inet, &socket.Ref));
    held = atomic_exchange(&inet->ReadyMask, 0);
    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(record->Stream.State == NET_INET_STREAM_CONNECTED && fixture->EventCount == 0);
    CHECK(RequestState(fixture, &socket) == NET_INET_REQUEST_PENDING);
    ClearSent(fixture);
    atomic_store(&inet->ReadyMask, held);
    Drain(fixture);
    peer.Ack++;
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    ClearSent(fixture);
    CHECK(fixture->ReleasedCount == 2 && fixture->EventCount == 0);
    FreePipes(&socket);

    // The same with a peer that refuses.
    OpenStream(fixture, &socket, 3);
    StartConnect(fixture, &socket, 1, &peer);
    CHECK_OK(NetInetSocketClose(inet, &socket.Ref));
    held = atomic_exchange(&inet->ReadyMask, 0);
    PeerSend(fixture, &peer, RST | ACK, 0, 0);
    CHECK(record->Stream.State == NET_INET_STREAM_FAILED && fixture->EventCount == 0);
    atomic_store(&inet->ReadyMask, held);
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 3 && fixture->EventCount == 0 && fixture->SentCount == 0);
    FreePipes(&socket);
    Stop(fixture);
}

// Several sockets are closed at once, each with a request that waits. None of the
// requests runs, however late the worker serves its socket.
static void
TestRequestsOfClosingSockets(void)
{
    Fixture_t*    fixture = Start();
    TestSocket_t  sockets[4];
    NetUdpStats_t stats;
    uint32_t      keys = 0;
    uint32_t      i;

    LearnPeer(fixture);
    for (i = 0; i < 4; i++) {
        if (i < 2) {
            OpenSocket(fixture, &sockets[i], i);
        } else {
            OpenStream(fixture, &sockets[i], i);
        }
    }
    CHECK_OK(Bind(fixture, &sockets[0], 1, g_ourAddress, 5000));
    CHECK_OK(Connect(fixture, &sockets[1], 1, g_peerAddress, PEER_PORT));
    CHECK_OK(Connect(fixture, &sockets[2], 1, g_peerAddress, PEER_PORT));
    CHECK_OK(NetInetSocketListen(fixture->Modules.Inet, &sockets[3].Ref, 1, 1));
    for (i = 0; i < 4; i++) {
        CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &sockets[i].Ref));
    }
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 4 && InetStats(fixture).Sockets == 0);
    CHECK(fixture->EventCount == 0 && fixture->SentCount == 0);
    NetUdpGetStats(fixture->Modules.Udp, &stats);
    CHECK(stats.Sockets == 0 && TcpStats(fixture).Sockets == 0);
    for (i = 0; i < 4; i++) {
        keys |= 1U << fixture->Released[i];
        FreePipes(&sockets[i]);
    }
    CHECK(keys == 0xF);
    Stop(fixture);
}

// The bytes of the client reach the wire in order, also across the end of the
// pipe, and a burst wakes the worker once.
static void
TestStreamSend(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     before;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    MoveToEnd(socket.Send, 100);
    CHECK(ClientWrite(&socket, 150, 1) == 150);
    CHECK(ClientWrite(&socket, 150, 151) == 150);
    before = atomic_load(&fixture->Wakes);
    SendReady(fixture, &socket);
    SendReady(fixture, &socket);
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, ACK, peer.Ack, 300, 1);
    ClearSent(fixture);
    peer.Ack += 300;
    PeerSend(fixture, &peer, ACK, 0, 0);
    FinishStream(fixture, &socket, &peer);

    // Bytes that were written before the handshake ended leave after it, and
    // need no second call.
    OpenStream(fixture, &socket, 2);
    CHECK(ClientWrite(&socket, 40, 9) == 40);
    SendReady(fixture, &socket);
    StartConnect(fixture, &socket, 1, &peer);
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 0);
    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    CheckSegment(fixture, fixture->SentCount - 1, ACK, peer.Ack, 40, 9);
    ClearSent(fixture);
    peer.Ack += 40;
    PeerSend(fixture, &peer, ACK, 0, 0);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// Sent bytes keep their room until the peer acknowledges them. A writer is only
// woken when one sleeps.
static void
TestStreamSendRoom(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     wakes;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    CHECK(ClientWrite(&socket, PIPE_CAPACITY + 10, 0) == PIPE_CAPACITY);
    SendReady(fixture, &socket);
    Drain(fixture);
    ClearSent(fixture);
    CHECK(FreeBytes(socket.Send) == 0);

    // A partial acknowledgment gives back its part and wakes nobody.
    wakes = atomic_load(&NetTestDsWakes);
    peer.Ack += 256;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(FreeBytes(socket.Send) == 256 && atomic_load(&NetTestDsWakes) == wakes);
    // One that repeats the number gives back nothing.
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(FreeBytes(socket.Send) == 256);

    // A writer that sleeps on the full pipe is woken once.
    atomic_store(&socket.Send->producer_wait_word, 1);
    peer.Ack += 256;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(FreeBytes(socket.Send) == 512 && atomic_load(&NetTestDsWakes) == wakes + 1);
    peer.Ack += 512;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(FreeBytes(socket.Send) == PIPE_CAPACITY && atomic_load(&NetTestDsWakes) == wakes + 1);
    ClearSent(fixture);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// A lost segment is sent again from the pipe, also across the end of the ring
// and from the middle of what was sent.
static void
TestStreamRetransmit(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    MoveToEnd(socket.Send, 120);
    CHECK(ClientWrite(&socket, 200, 3) == 200);
    SendReady(fixture, &socket);
    Drain(fixture);
    CheckSegment(fixture, 0, ACK, peer.Ack, 200, 3);
    ClearSent(fixture);

    fixture->Now += SECOND;
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, ACK, peer.Ack, 200, 3);
    ClearSent(fixture);

    // The peer got the first 50 bytes only. The rest is counted from there.
    peer.Ack += 50;
    PeerSend(fixture, &peer, ACK, 0, 0);
    ClearSent(fixture);
    fixture->Now += 4 * SECOND;
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, ACK, peer.Ack, 150, 53);
    ClearSent(fixture);
    peer.Ack += 150;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(FreeBytes(socket.Send) == PIPE_CAPACITY);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// Received bytes are readable in order, also across the end of the pipe, and
// the socket hears of a pass once.
static void
TestStreamReceive(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     wakes;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    MoveToEnd(socket.Receive, 100);
    wakes = atomic_load(&NetTestDsWakes);
    PeerOffer(fixture, &peer, peer.Next, ACK, 150, 0);
    PeerOffer(fixture, &peer, peer.Next + 150, ACK, 60, 150);
    peer.Next += 210;
    CHECK(!NetCoreRunPass(fixture->Core));
    CHECK(fixture->EventCount == 1 && CountEvents(fixture, 1, NET_INET_EVENT_RECEIVED) == 1);
    CHECK(atomic_load(&NetTestDsWakes) == wakes);
    CHECK(ClientRead(&socket, PIPE_CAPACITY, 0) == 210);

    // A sleeping reader is woken once.
    atomic_store(&socket.Receive->consumer_wait_word, 1);
    PeerSend(fixture, &peer, ACK, 10, 5);
    PeerSend(fixture, &peer, ACK, 10, 15);
    CHECK(atomic_load(&NetTestDsWakes) == wakes + 1);
    CHECK(ClientRead(&socket, PIPE_CAPACITY, 5) == 20);
    ClearSent(fixture);

    // A segment without text tells the client nothing.
    fixture->EventCount = 0;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(fixture->EventCount == 0);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// Bytes that arrive ahead of a gap are in the pipe but not readable. The gap
// closes with one event for all of them.
static void
TestStreamReceiveOutOfOrder(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    MoveToEnd(socket.Receive, 130);
    PeerOffer(fixture, &peer, peer.Next + 200, ACK, 50, 200);
    PeerOffer(fixture, &peer, peer.Next + 100, ACK, 100, 100);
    Drain(fixture);
    CHECK(fixture->EventCount == 0 && ClientRead(&socket, PIPE_CAPACITY, 0) == 0);
    PeerSend(fixture, &peer, ACK, 100, 0);
    peer.Next += 150;
    CHECK(fixture->EventCount == 1 && CountEvents(fixture, 1, NET_INET_EVENT_RECEIVED) == 1);
    CHECK(ClientRead(&socket, PIPE_CAPACITY, 0) == 250);
    ClearSent(fixture);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// When the peer closes its side, the client reads what is left and then the
// end. It can still send.
static void
TestStreamPeerCloses(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     wakes;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    PeerSend(fixture, &peer, ACK, 30, 0);
    CHECK(!IsEnded(socket.Receive));
    wakes = atomic_load(&NetTestDsWakes);
    atomic_store(&socket.Receive->consumer_wait_word, 1);
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    CHECK(atomic_load(&NetTestDsWakes) == wakes + 1);
    CHECK(CountEvents(fixture, 1, NET_INET_EVENT_ENDED) == 1);
    CHECK(IsEnded(socket.Receive) && !IsEnded(socket.Send));
    CHECK(ClientRead(&socket, PIPE_CAPACITY, 0) == 30 && ClientRead(&socket, PIPE_CAPACITY, 0) == 0);
    CHECK(TakeError(fixture, &socket) == OS_EOK);
    ClearSent(fixture);

    CHECK(ClientWrite(&socket, 20, 7) == 20);
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, ACK, peer.Ack, 20, 7);
    ClearSent(fixture);
    peer.Ack += 20;
    PeerSend(fixture, &peer, ACK, 0, 0);

    // The last acknowledgment releases the socket. No TIME-WAIT follows on this
    // side.
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
    Drain(fixture);
    CHECK(fixture->SentCount == 1 && fixture->ReleasedCount == 0);
    CheckSegment(fixture, 0, FIN | ACK, peer.Ack, 0, 0);
    peer.Ack++;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(fixture->ReleasedCount == 1 && TcpStats(fixture).Sockets == 0);
    FreePipes(&socket);
    Stop(fixture);
}

// Both sides closed, and the client still has the socket. Its calls do nothing
// and log nothing, and the close is done at once.
static void
TestStreamBothClosed(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    ClearSent(fixture);
    CHECK_OK(NetInetSocketShutdown(fixture->Modules.Inet, &socket.Ref, NET_INET_SHUTDOWN_SEND));
    Drain(fixture);
    CheckSegment(fixture, 0, FIN | ACK, peer.Ack, 0, 0);
    ClearSent(fixture);
    peer.Ack++;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(TcpStats(fixture).Sockets == 1 && fixture->ReleasedCount == 0);

    SendReady(fixture, &socket);
    CHECK_OK(NetInetSocketReceiveCredit(fixture->Modules.Inet, &socket.Ref));
    CHECK_OK(NetInetSocketShutdown(fixture->Modules.Inet, &socket.Ref, NET_INET_SHUTDOWN_BOTH));
    Drain(fixture);
    CHECK(fixture->SentCount == 0 && TakeError(fixture, &socket) == OS_EOK);
    CloseSocket(fixture, &socket);
    CHECK(fixture->SentCount == 0 && TcpStats(fixture).Sockets == 0);
    Stop(fixture);
}

// Checks a connection that an error ended: the error, both ends, no peer, one
// ENDED event, and a close that is done at once.
static void
CheckAborted(Fixture_t* fixture, TestSocket_t* socket, oserr_t status)
{
    uint8_t  bytes[4];
    uint16_t port;

    CHECK(CountEvents(fixture, socket->Key, NET_INET_EVENT_ENDED) == 1);
    CHECK(IsEnded(socket->Send) && IsEnded(socket->Receive));
    CHECK(TakeError(fixture, socket) == status && TakeError(fixture, socket) == OS_EOK);
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK_OK(GetAddress(fixture, socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port != 0);
    ClearSent(fixture);
    CHECK(ClientWrite(socket, 10, 0) == 0);
    SendReady(fixture, socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 0);
    CloseSocket(fixture, socket);
    CHECK(fixture->SentCount == 0 && TcpStats(fixture).Sockets == 0);
}

static void
TestStreamReset(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     wakes;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    CHECK(ClientWrite(&socket, 100, 0) == 100);
    SendReady(fixture, &socket);
    PeerSend(fixture, &peer, ACK, 25, 0);
    ClearSent(fixture);

    // A writer and a reader that sleep are both woken, and the bytes that were
    // received before the reset can still be read.
    wakes = atomic_load(&NetTestDsWakes);
    atomic_store(&socket.Receive->consumer_wait_word, 1);
    atomic_store(&socket.Send->producer_wait_word, 1);
    PeerSend(fixture, &peer, RST, 0, 0);
    CHECK(atomic_load(&NetTestDsWakes) == wakes + 2);
    CHECK(ClientRead(&socket, PIPE_CAPACITY, 0) == 25 && ClientRead(&socket, PIPE_CAPACITY, 0) == 0);
    CHECK(InetStats(fixture).StreamAborted == 1);
    CheckAborted(fixture, &socket, OS_ECONNRESET);
    CHECK(InetStats(fixture).StreamClosedWithReset == 0);

    // The peer goes silent.
    OpenConnected(fixture, &socket, 2, &peer);
    CHECK(ClientWrite(&socket, 100, 0) == 100);
    SendReady(fixture, &socket);
    RunFor(fixture, 60 * SECOND);
    CheckAborted(fixture, &socket, OS_ETIMEOUT);
    Stop(fixture);
}

// The close of a stream socket runs in a work item that nothing but the layer
// asks for. The passes are counted one by one here, as the worker runs them: it
// goes to sleep after a pass that returned false.
static void
TestStreamCloseWithoutWake(void)
{
    NetInetConfig_t config = TestInetConfig();
    Fixture_t*      fixture;
    TestSocket_t    socket;
    TestSocket_t    sockets[TEST_SOCKETS + 4];
    Peer_t          peer;
    uint32_t        before;
    uint32_t        passes = 0;
    uint32_t        i;
    bool            busy;

    config.MaxSockets = TEST_SOCKETS + 4;
    fixture = StartWith(&config, 16);
    LearnPeer(fixture);
    OpenStream(fixture, &socket, 1);
    CHECK_OK(Bind(fixture, &socket, 1, g_ourAddress, 5000));
    CHECK(Result(fixture, &socket, 1) == OS_EOK);

    // Only the close itself wakes the worker, and one pass does everything.
    before = atomic_load(&fixture->Wakes);
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    CHECK(!NetCoreRunPass(fixture->Core));
    CHECK(fixture->ReleasedCount == 1 && TcpStats(fixture).Sockets == 0);
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    FreePipes(&socket);

    // The FIN of a connection leaves in that pass as well.
    OpenConnected(fixture, &socket, 2, &peer);
    before = atomic_load(&fixture->Wakes);
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
    CHECK(!NetCoreRunPass(fixture->Core));
    CHECK(fixture->SentCount == 1 && atomic_load(&fixture->Wakes) == before + 1);
    CheckSegment(fixture, 0, FIN | ACK, peer.Ack, 0, 0);
    ClearSent(fixture);
    peer.Ack++;
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    ClearSent(fixture);
    CHECK(fixture->ReleasedCount == 2);
    FreePipes(&socket);

    // More closes than one pass can run. A pass that leaves some for the next
    // one says so.
    for (i = 0; i < config.MaxSockets; i++) {
        OpenStream(fixture, &sockets[i], 10 + i);
    }
    for (i = 0; i < config.MaxSockets; i++) {
        CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &sockets[i].Ref));
    }
    before = atomic_load(&fixture->Wakes);
    do {
        busy = NetCoreRunPass(fixture->Core);
        passes++;
        CHECK(busy || fixture->ReleasedCount == 2 + config.MaxSockets);
    } while (fixture->ReleasedCount != 2 + config.MaxSockets);
    CHECK(passes > 1 && atomic_load(&fixture->Wakes) == before);
    for (i = 0; i < config.MaxSockets; i++) {
        FreePipes(&sockets[i]);
    }
    Stop(fixture);
}

// Bytes that are left at the close are sent, then the FIN. The pipes are used
// until the peer acknowledged both, and Released runs once.
static void
TestStreamCloseSends(void)
{
    Fixture_t*       fixture = Start();
    NetInet_t*       inet = fixture->Modules.Inet;
    TestSocket_t     socket;
    TestSocket_t     other;
    NetInetRecord_t* record;
    Peer_t           peer;
    uint8_t          bytes[4];
    uint16_t         port;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    record = RecordOf(fixture, &socket);
    // The client wrote and exited, so nobody told the stack of the bytes.
    CHECK(ClientWrite(&socket, 80, 5) == 80);
    CHECK_OK(NetInetSocketClose(inet, &socket.Ref));
    Drain(fixture);
    CHECK(atomic_load(&record->State) == NET_INET_RECORD_CLOSING && fixture->ReleasedCount == 0);
    CHECK(record->Stream.State == NET_INET_STREAM_DRAINING && InetStats(fixture).Sockets == 1);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, FIN | ACK, peer.Ack, 80, 5);
    ClearSent(fixture);

    // The socket is gone for every caller.
    CHECK_STATUS(OS_ENOENT, NetInetSocketClose(inet, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, NetInetSocketSendReady(inet, &socket.Ref));
    CHECK_STATUS(OS_ENOENT, Connect(fixture, &socket, 9, g_peerAddress, PEER_PORT));
    CHECK_STATUS(OS_ENOENT, GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));

    // A lost FIN and its bytes are read from the pipe again.
    fixture->Now += SECOND;
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, FIN | ACK, peer.Ack, 80, 5);
    ClearSent(fixture);

    // The bytes without the FIN are not enough. Nobody can take the record.
    peer.Ack += 80;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(fixture->ReleasedCount == 0);
    OpenStream(fixture, &other, 2);
    CHECK(other.Ref.Slot != socket.Ref.Slot);
    CloseStream(fixture, &other);
    CHECK(fixture->ReleasedCount == 1);

    peer.Ack++;
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(fixture->ReleasedCount == 2 && fixture->Released[1] == 1);
    CHECK(InetStats(fixture).Sockets == 0 && atomic_load(&record->State) == NET_INET_RECORD_FREE);
    FreePipes(&socket);

    // TCP goes on without the pipes until the peer closes too, and TIME-WAIT
    // is over.
    CHECK(TcpStats(fixture).Sockets == 1);
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    RunFor(fixture, 61 * SECOND);
    CHECK(TcpStats(fixture).Sockets == 0 && fixture->ReleasedCount == 2);
    Stop(fixture);
}

// A client that left bytes unread resets the connection.
static void
TestStreamCloseUnread(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    PeerSend(fixture, &peer, ACK, 10, 0);
    CHECK(ClientRead(&socket, 9, 0) == 9);
    ClearSent(fixture);
    CloseSocket(fixture, &socket);
    CHECK(fixture->SentCount == 1 && (SentTcp(fixture, 0)[13] & RST) != 0);
    CHECK(InetStats(fixture).StreamClosedWithReset == 1 && TcpStats(fixture).Sockets == 0);
    Stop(fixture);
}

// An error while the last bytes are being sent releases the socket too, and
// only once.
static void
TestStreamCloseThenReset(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     round;

    LearnPeer(fixture);
    for (round = 0; round < 3; round++) {
        OpenConnected(fixture, &socket, round, &peer);
        CHECK(ClientWrite(&socket, 80, 5) == 80);
        CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
        Drain(fixture);
        ClearSent(fixture);
        CHECK(fixture->ReleasedCount == round);
        if (round == 0) {
            PeerSend(fixture, &peer, RST, 0, 0);
        } else if (round == 1) {
            // Text that nobody can read any more.
            PeerSend(fixture, &peer, ACK, 10, 0);
        } else {
            RunFor(fixture, 60 * SECOND);
        }
        CHECK(fixture->ReleasedCount == round + 1 && fixture->Released[round] == round);
        CHECK(fixture->EventCount == 0 && InetStats(fixture).Sockets == 0);
        CHECK(TcpStats(fixture).Sockets == 0);
        ClearSent(fixture);
        FreePipes(&socket);
    }
    Stop(fixture);
}

// Sets the ready and the credit bit of a slot the way SendReady and
// ReceiveCredit do when they were overtaken by the release of the socket.
static void
SetLateBit(Fixture_t* fixture, uint32_t slot)
{
    atomic_fetch_or(&fixture->Modules.Inet->ReadyMask, NetInetBit(slot));
    atomic_fetch_or(&fixture->Modules.Inet->CreditMask, NetInetBit(slot));
    Drain(fixture);
}

// The bits of a socket go with it, and a ready bit that lands later does
// nothing, whatever the record is used for by then.
static void
TestStreamCloseBits(void)
{
    Fixture_t*       fixture = Start();
    NetInet_t*       inet = fixture->Modules.Inet;
    TestSocket_t     socket;
    TestSocket_t     next;
    NetInetRecord_t* record;
    NetInetStats_t   stats;
    Peer_t           peer;
    uint64_t         bit;
    uint32_t         slot;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    slot = socket.Ref.Slot;
    record = &inet->Records[slot];
    bit = NetInetBit(slot);

    // The worker finds the bits of the socket in every mask. None is left when it
    // closed the TCP socket.
    inet->TakenMask |= bit;
    inet->TakenCreditMask |= bit;
    inet->NotifyMask |= bit;
    atomic_fetch_or(&inet->ReadyMask, bit);
    atomic_fetch_or(&inet->CreditMask, bit);
    CHECK_OK(NetInetSocketClose(inet, &socket.Ref));
    CHECK(atomic_load(&record->State) == NET_INET_RECORD_CLOSING);
    RunLayerOnce(fixture);
    CHECK(atomic_load(&record->State) == NET_INET_RECORD_CLOSING && fixture->ReleasedCount == 0);
    CHECK(inet->TakenMask == 0 && inet->NotifyMask == 0 && atomic_load(&inet->ReadyMask) == 0);
    CHECK(inet->TakenCreditMask == 0 && atomic_load(&inet->CreditMask) == 0);

    // A record that waits for the last acknowledgment is not closed again. The
    // late bits bring the pass whose end sends the FIN.
    CHECK(fixture->SentCount == 0);
    SetLateBit(fixture, slot);
    CHECK(fixture->SentCount == 1 && record->Stream.State == NET_INET_STREAM_DRAINING);
    SetLateBit(fixture, slot);
    CHECK(fixture->SentCount == 1 && fixture->ReleasedCount == 0);
    CHECK(atomic_load(&record->State) == NET_INET_RECORD_CLOSING);
    peer.Ack++;
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    ClearSent(fixture);
    CHECK(fixture->ReleasedCount == 1 && fixture->EventCount == 0);
    FreePipes(&socket);

    // The bits that were set since the close go when the record is freed.
    record = NetInetTakeIncomingRecord(inet);
    CHECK(record == &inet->Records[slot]);
    inet->TakenMask = inet->TakenCreditMask = inet->WaitMask = inet->NotifyMask = bit;
    atomic_store(&inet->ReadyMask, bit);
    atomic_store(&inet->CreditMask, bit);
    NetInetReturnRecord(inet, record);
    CHECK(inet->TakenMask == 0 && inet->TakenCreditMask == 0 && inet->WaitMask == 0 && inet->NotifyMask == 0);
    CHECK(atomic_load(&inet->ReadyMask) == 0 && atomic_load(&inet->CreditMask) == 0);

    // A free record, and one that another thread is just opening.
    SetLateBit(fixture, slot);
    CHECK(atomic_load(&record->State) == NET_INET_RECORD_FREE);
    atomic_store(&record->State, NET_INET_RECORD_OPENING);
    SetLateBit(fixture, slot);
    CHECK(atomic_load(&record->State) == NET_INET_RECORD_OPENING && fixture->ReleasedCount == 1);
    atomic_store(&record->State, NET_INET_RECORD_FREE);

    // The next socket of the slot: unused, connecting and connected.
    OpenStream(fixture, &next, 2);
    CHECK(next.Ref.Slot == slot);
    SetLateBit(fixture, slot);
    CHECK(record->Stream.State == NET_INET_STREAM_NONE);
    StartConnect(fixture, &next, 1, &peer);
    SetLateBit(fixture, slot);
    CHECK(record->Stream.State == NET_INET_STREAM_CONNECTING && fixture->SentCount == 0);
    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(Result(fixture, &next, 1) == OS_EOK);
    ClearSent(fixture);
    fixture->EventCount = 0;
    SetLateBit(fixture, slot);
    CHECK(record->Stream.State == NET_INET_STREAM_CONNECTED && fixture->SentCount == 0);
    CHECK(fixture->EventCount == 0 && fixture->ReleasedCount == 1);
    FinishStream(fixture, &next, &peer);

    // A datagram socket in the slot.
    OpenSocket(fixture, &next, 3);
    CHECK(next.Ref.Slot == slot);
    stats = InetStats(fixture);
    SetLateBit(fixture, slot);
    CHECK(InetStats(fixture).SendsAccepted == stats.SendsAccepted && fixture->SentCount == 0);
    CloseSocket(fixture, &next);
    Stop(fixture);
}

// Changes one thing in the shared header of a pipe.
enum PipeFault {
    FAULT_SEND_CAPACITY = 0,
    FAULT_RECEIVE_CAPACITY,
    // The send pipe forgets bytes that wait for their acknowledgment.
    FAULT_SEND_INDEX,
    // The receive pipe shows less room than was advertised.
    FAULT_RECEIVE_INDEX,
    FAULT_COUNT
};

// A pipe whose header was changed resets the connection. The error reaches the
// client, and nobody sleeps on the pipes for ever.
static void
TestStreamBrokenPipe(void)
{
    Fixture_t*     fixture = Start();
    TestSocket_t   socket;
    Peer_t         peer;
    uint32_t       fault;
    uint32_t       i;
    bool           reset;

    LearnPeer(fixture);
    for (fault = 0; fault < FAULT_COUNT; fault++) {
        OpenConnected(fixture, &socket, fault, &peer);
        CHECK(ClientWrite(&socket, 100, 0) == 100);
        SendReady(fixture, &socket);
        Drain(fixture);
        ClearSent(fixture);
        switch (fault) {
            case FAULT_SEND_CAPACITY:
                socket.Send->capacity = PIPE_CAPACITY / 2;
                peer.Ack += 100;
                PeerSend(fixture, &peer, ACK, 0, 0);
                break;
            case FAULT_RECEIVE_CAPACITY:
                socket.Receive->capacity = PIPE_CAPACITY * 2;
                PeerSend(fixture, &peer, ACK, 10, 0);
                break;
            case FAULT_SEND_INDEX:
                atomic_store(&socket.Send->producer_comitted_index, atomic_load(&socket.Send->consumer_index) + 40);
                peer.Ack += 100;
                PeerSend(fixture, &peer, ACK, 0, 0);
                break;
            default:
                atomic_fetch_add(&socket.Receive->producer_index, PIPE_CAPACITY - 5);
                PeerSend(fixture, &peer, ACK, 10, 0);
                break;
        }
        CHECK(InetStats(fixture).BrokenPipes == fault + 1);
        for (i = 0, reset = false; i < fixture->SentCount; i++) {
            reset = reset || (SentTcp(fixture, i)[13] & RST) != 0;
        }
        CHECK(reset);
        CHECK(IsEnded(socket.Send) && IsEnded(socket.Receive));
        CHECK(CountEvents(fixture, fault, NET_INET_EVENT_ENDED) == 1);
        CHECK(TakeError(fixture, &socket) == OS_EPROTOCOL);
        ClearSent(fixture);

        // Nothing is counted or sent again on the way out.
        SendReady(fixture, &socket);
        CloseSocket(fixture, &socket);
        CHECK(InetStats(fixture).BrokenPipes == fault + 1 && fixture->SentCount == 0);
    }

    // A pipe that broke while the connection was idle is found by the close.
    // The rest of the bytes cannot be sent, so the peer gets a reset.
    OpenConnected(fixture, &socket, 50, &peer);
    socket.Send->capacity = PIPE_CAPACITY / 2;
    CloseSocket(fixture, &socket);
    CHECK(fixture->SentCount == 1 && (SentTcp(fixture, 0)[13] & RST) != 0);
    CHECK(InetStats(fixture).StreamClosedWithReset == 1 && InetStats(fixture).BrokenPipes == FAULT_COUNT + 1);
    ClearSent(fixture);

    // A connect does not start on a broken pipe.
    OpenStream(fixture, &socket, 51);
    socket.Receive->capacity = PIPE_CAPACITY / 2;
    CHECK_OK(Connect(fixture, &socket, 1, g_peerAddress, PEER_PORT));
    CHECK(Result(fixture, &socket, 1) == OS_EPROTOCOL && fixture->SentCount == 0);
    CloseStream(fixture, &socket);
    Stop(fixture);
}

// Calls the pipe function with the given number, the way TCP does.
static oserr_t
CallPipeFunction(const NetTcpHandlers_t* handlers, uint32_t function)
{
    NetTcpSpan_t spans[NET_TCP_MAX_SPANS];
    uint32_t     value;

    switch (function) {
        case 0: return handlers->SendLength(handlers->Context, &value);
        case 1: return handlers->SendSpans(handlers->Context, 0, 10, spans, &value);
        case 2: return handlers->SendConsume(handlers->Context, 10);
        case 3: return handlers->ReceiveSpace(handlers->Context, &value);
        case 4: return handlers->ReceiveSpans(handlers->Context, 0, 10, spans, &value);
        default: return handlers->ReceiveCommit(handlers->Context, 10);
    }
}

// Each of the six pipe functions checks the capacity itself, before it moves an
// index, and none uses the pipes again once they are broken.
static void
TestStreamPipeFunctions(void)
{
    Fixture_t*              fixture = Start();
    TestSocket_t            socket;
    NetInetRecord_t*        record;
    const NetTcpHandlers_t* handlers;
    streambuffer_t*         pipe;
    Peer_t                  peer;
    uint32_t                before;
    uint32_t                function;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    record = RecordOf(fixture, &socket);
    handlers = &fixture->Modules.Tcp->Records[record->Stream.Socket.Slot].Handlers;
    CHECK(ClientWrite(&socket, 100, 0) == 100);
    for (function = 0; function < 6; function++) {
        pipe = function < 3 ? socket.Send : socket.Receive;
        before = InetStats(fixture).BrokenPipes;
        pipe->capacity = PIPE_CAPACITY * 2;
        CHECK_STATUS(OS_EPROTOCOL, CallPipeFunction(handlers, function));
        CHECK(InetStats(fixture).BrokenPipes == before + 1);
        pipe->capacity = PIPE_CAPACITY;
        CHECK_STATUS(OS_EPROTOCOL, CallPipeFunction(handlers, function));
        CHECK(InetStats(fixture).BrokenPipes == before + 1);
        CHECK(FreeBytes(socket.Send) == PIPE_CAPACITY - 100 && FreeBytes(socket.Receive) == PIPE_CAPACITY);
        record->PipeState = NET_INET_PIPES_USABLE;
        if (function != 2 && function != 5) {
            CHECK_OK(CallPipeFunction(handlers, function));
        }
    }

    // The pipes are good again, so the bytes leave with the close.
    peer.Ack += 100;
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// Room that the client made reaches the peer when it was told, once for several
// calls, and only when it is worth a segment.
static void
TestStreamCredit(void)
{
    Fixture_t*   fixture = Start();
    NetInet_t*   inet = fixture->Modules.Inet;
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     before;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    PeerSend(fixture, &peer, ACK, PIPE_CAPACITY, 0);
    fixture->Now += SECOND / 25;
    Drain(fixture);
    CHECK(fixture->SentCount == 1 && ReadBe16(&SentTcp(fixture, 0)[14]) == 0);
    ClearSent(fixture);

    // Without credit the peer hears nothing.
    CHECK(ClientRead(&socket, 512, 0) == 512);
    Drain(fixture);
    CHECK(fixture->SentCount == 0);

    // The bytes in the send pipe were not reported, so they stay there.
    CHECK(ClientWrite(&socket, 10, 3) == 10);
    before = atomic_load(&fixture->Wakes);
    CHECK_OK(NetInetSocketReceiveCredit(inet, &socket.Ref));
    CHECK_OK(NetInetSocketReceiveCredit(inet, &socket.Ref));
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    CHECK(!NetCoreRunPass(fixture->Core));
    CHECK(fixture->SentCount == 1 && TcpStats(fixture).WindowUpdates == 1);
    CheckSegment(fixture, 0, ACK, peer.Ack, 0, 0);
    CHECK(ReadBe16(&SentTcp(fixture, 0)[14]) == 512);
    CHECK(atomic_load(&inet->CreditMask) == 0 && inet->TakenCreditMask == 0);
    ClearSent(fixture);

    // A little more room is not worth a segment, and neither is none.
    CHECK(ClientRead(&socket, 100, 0) == 100);
    CHECK_OK(NetInetSocketReceiveCredit(inet, &socket.Ref));
    Drain(fixture);
    CHECK_OK(NetInetSocketReceiveCredit(inet, &socket.Ref));
    Drain(fixture);
    CHECK(fixture->SentCount == 0 && TcpStats(fixture).WindowUpdates == 1);

    // Credit and bytes to send in one work item.
    CHECK(ClientRead(&socket, 412, 100) == 412);
    CHECK_OK(NetInetSocketReceiveCredit(inet, &socket.Ref));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, ACK, peer.Ack, 10, 3);
    CHECK(ReadBe16(&SentTcp(fixture, 0)[14]) == PIPE_CAPACITY);
    ClearSent(fixture);
    peer.Ack += 10;
    PeerSend(fixture, &peer, ACK, 0, 0);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// Credit of two sockets that the worker takes together is served without
// another event.
static void
TestStreamCreditTurns(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t sockets[2];
    Peer_t       peers[2];
    uint32_t     i;

    LearnPeer(fixture);
    for (i = 0; i < 2; i++) {
        OpenConnected(fixture, &sockets[i], i, &peers[i]);
        PeerSend(fixture, &peers[i], ACK, PIPE_CAPACITY, 0);
        fixture->Now += SECOND / 25;
        Drain(fixture);
        ClearSent(fixture);
        CHECK(ClientRead(&sockets[i], PIPE_CAPACITY, 0) == PIPE_CAPACITY);
    }
    for (i = 0; i < 2; i++) {
        CHECK_OK(NetInetSocketReceiveCredit(fixture->Modules.Inet, &sockets[i].Ref));
    }
    CHECK(!NetCoreRunPass(fixture->Core));
    CHECK(fixture->SentCount == 2 && TcpStats(fixture).WindowUpdates == 2);
    ClearSent(fixture);
    for (i = 0; i < 2; i++) {
        FinishStream(fixture, &sockets[i], &peers[i]);
    }
    Stop(fixture);
}

// Credit without a connection does nothing, and a datagram socket has none.
static void
TestStreamCreditIgnored(void)
{
    Fixture_t*   fixture = Start();
    NetInet_t*   inet = fixture->Modules.Inet;
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    CHECK_STATUS(OS_ENOTSUPPORTED, NetInetSocketReceiveCredit(inet, &socket.Ref));
    CHECK(atomic_load(&inet->CreditMask) == 0);
    CloseSocket(fixture, &socket);
    CHECK_STATUS(OS_ENOENT, NetInetSocketReceiveCredit(inet, &socket.Ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketReceiveCredit(inet, NULL));

    OpenStream(fixture, &socket, 2);
    CHECK_OK(NetInetSocketReceiveCredit(inet, &socket.Ref));
    Drain(fixture);
    StartConnect(fixture, &socket, 1, &peer);
    CHECK_OK(NetInetSocketReceiveCredit(inet, &socket.Ref));
    Drain(fixture);
    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    PeerSend(fixture, &peer, RST, 0, 0);
    ClearSent(fixture);
    CHECK_OK(NetInetSocketReceiveCredit(inet, &socket.Ref));
    Drain(fixture);
    CHECK(fixture->SentCount == 0 && TcpStats(fixture).WindowUpdates == 0);
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

static oserr_t
Shutdown(Fixture_t* fixture, TestSocket_t* socket, enum NetInetShutdown directions)
{
    return NetInetSocketShutdown(fixture->Modules.Inet, &socket->Ref, directions);
}

// The end of the stream follows the last byte of the client. The other
// direction goes on, and the close has nothing left to send.
static void
TestStreamShutdownSend(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     before;
    uint32_t     wakes;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    // The client wrote, and nobody told the stack yet.
    CHECK(ClientWrite(&socket, 100, 4) == 100);
    atomic_store(&socket.Send->producer_wait_word, 1);
    before = atomic_load(&fixture->Wakes);
    wakes = atomic_load(&NetTestDsWakes);
    CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_SEND));
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    CHECK(!NetCoreRunPass(fixture->Core));
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, FIN | ACK, peer.Ack, 100, 4);
    ClearSent(fixture);

    // A writer that sleeps is woken and no byte is taken any more.
    CHECK(IsEnded(socket.Send) && !IsEnded(socket.Receive));
    CHECK(atomic_load(&NetTestDsWakes) == wakes + 1);
    CHECK(ClientWrite(&socket, 10, 0) == 0);
    CHECK(fixture->EventCount == 0);
    peer.Ack += 101;
    PeerSend(fixture, &peer, ACK, 40, 0);
    CHECK(CountEvents(fixture, 1, NET_INET_EVENT_RECEIVED) == 1);
    CHECK(ClientRead(&socket, PIPE_CAPACITY, 0) == 40);
    RunFor(fixture, SECOND);

    // Asking again does nothing.
    CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_SEND));
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(fixture->SentCount == 0);
    CHECK(TakeError(fixture, &socket) == OS_EOK);

    CloseSocket(fixture, &socket);
    CHECK(fixture->SentCount == 0 && InetStats(fixture).StreamClosedWithReset == 0);
    Stop(fixture);
}

// After the receive side is shut down the client reads what was there. Later
// bytes are acknowledged and dropped, and the peer can send more of them than
// the pipe holds.
static void
TestStreamShutdownReceive(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     wakes;
    uint32_t     i;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    MoveToEnd(socket.Receive, 200);
    PeerSend(fixture, &peer, ACK, 30, 0);
    fixture->EventCount = 0;
    wakes = atomic_load(&NetTestDsWakes);
    atomic_store(&socket.Receive->consumer_wait_word, 1);
    CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_RECEIVE));
    Drain(fixture);
    CHECK(atomic_load(&NetTestDsWakes) == wakes + 1);
    CHECK(fixture->EventCount == 1 && CountEvents(fixture, 1, NET_INET_EVENT_ENDED) == 1);
    CHECK(IsEnded(socket.Receive) && !IsEnded(socket.Send));
    // The peer hears nothing of it.
    for (i = 0; i < fixture->SentCount; i++) {
        CHECK((SentTcp(fixture, i)[13] & (FIN | RST)) == 0);
    }

    // Out of order as well, with more bytes than the pipe has room for.
    PeerOffer(fixture, &peer, peer.Next + 100, ACK, 100, 0);
    Drain(fixture);
    PeerSend(fixture, &peer, ACK, 100, 0);
    peer.Next += 100;
    for (i = 0; i < 10; i++) {
        ClearSent(fixture);
        PeerSend(fixture, &peer, ACK, 300, 0);
        RunFor(fixture, SECOND / 10);
    }
    ClearSent(fixture);
    PeerSend(fixture, &peer, ACK, 700, 0);
    fixture->Now += SECOND / 25;
    Drain(fixture);
    CHECK(fixture->SentCount == 1);
    CHECK(ReadBe32(&SentTcp(fixture, 0)[8]) == peer.Next);
    CHECK(ReadBe16(&SentTcp(fixture, 0)[14]) == PIPE_CAPACITY - 30);
    CHECK(InetStats(fixture).StreamBytesDiscarded == 3900);
    CHECK(fixture->EventCount == 1);

    CHECK(ClientRead(&socket, PIPE_CAPACITY, 0) == 30 && ClientRead(&socket, PIPE_CAPACITY, 0) == 0);
    CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_RECEIVE));
    Drain(fixture);
    CHECK(fixture->EventCount == 1);
    ClearSent(fixture);

    // The client still sends, and dropped bytes are no reason for a reset.
    CHECK(ClientWrite(&socket, 20, 7) == 20);
    SendReady(fixture, &socket);
    Drain(fixture);
    CheckSegment(fixture, 0, ACK, peer.Ack, 20, 7);
    ClearSent(fixture);
    peer.Ack += 20;
    PeerSend(fixture, &peer, ACK, 0, 0);
    FinishStream(fixture, &socket, &peer);
    CHECK(InetStats(fixture).StreamClosedWithReset == 0);
    Stop(fixture);
}

// A receive pipe that is full when its side is shut down has no room for the
// bytes that are dropped, so the peer stays stopped until the client reads.
static void
TestStreamShutdownFull(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenConnected(fixture, &socket, 1, &peer);
    PeerSend(fixture, &peer, ACK, PIPE_CAPACITY, 0);
    CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_RECEIVE));
    fixture->Now += SECOND / 25;
    Drain(fixture);
    CHECK(fixture->SentCount == 1 && ReadBe16(&SentTcp(fixture, 0)[14]) == 0);
    ClearSent(fixture);

    // A probe of the peer gets the same answer.
    PeerOffer(fixture, &peer, peer.Next, ACK, 1, 0);
    Drain(fixture);
    CHECK(fixture->SentCount == 1 && ReadBe16(&SentTcp(fixture, 0)[14]) == 0);
    CHECK(ReadBe32(&SentTcp(fixture, 0)[8]) == peer.Next);
    ClearSent(fixture);

    CHECK(ClientRead(&socket, PIPE_CAPACITY, 0) == PIPE_CAPACITY && ClientRead(&socket, 1, 0) == 0);
    CHECK_OK(NetInetSocketReceiveCredit(fixture->Modules.Inet, &socket.Ref));
    Drain(fixture);
    CHECK(fixture->SentCount == 1 && ReadBe16(&SentTcp(fixture, 0)[14]) == PIPE_CAPACITY);
    ClearSent(fixture);
    PeerSend(fixture, &peer, ACK, 20, 0);
    CHECK(InetStats(fixture).StreamBytesDiscarded == 20 && ClientRead(&socket, 1, 0) == 0);
    ClearSent(fixture);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// Both directions in one call, and in two calls before the worker runs. An
// error after that is still kept for the client.
static void
TestStreamShutdownBoth(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    Peer_t       peer;
    uint32_t     round;

    LearnPeer(fixture);
    for (round = 0; round < 2; round++) {
        OpenConnected(fixture, &socket, round, &peer);
        if (round == 0) {
            CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
        } else {
            CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_SEND));
            CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_RECEIVE));
        }
        Drain(fixture);
        CHECK(fixture->SentCount == 1);
        CheckSegment(fixture, 0, FIN | ACK, peer.Ack, 0, 0);
        CHECK(IsEnded(socket.Send) && IsEnded(socket.Receive));
        CHECK(CountEvents(fixture, round, NET_INET_EVENT_ENDED) == 1);
        ClearSent(fixture);
        PeerSend(fixture, &peer, RST, 0, 0);
        CHECK(TakeError(fixture, &socket) == OS_ECONNRESET);
        CloseSocket(fixture, &socket);
    }

    // A pipe that broke resets the connection, also when its bytes are dropped.
    OpenConnected(fixture, &socket, 5, &peer);
    CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_RECEIVE));
    Drain(fixture);
    socket.Receive->capacity = PIPE_CAPACITY / 2;
    PeerSend(fixture, &peer, ACK, 10, 0);
    CHECK(TakeError(fixture, &socket) == OS_EPROTOCOL && InetStats(fixture).BrokenPipes == 1);
    CHECK(IsEnded(socket.Send));
    CloseSocket(fixture, &socket);
    Stop(fixture);
}

// Only a connection can be shut down.
static void
TestStreamShutdownState(void)
{
    Fixture_t*   fixture = Start();
    NetInet_t*   inet = fixture->Modules.Inet;
    TestSocket_t socket;
    Peer_t       peer;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    CHECK_STATUS(OS_ENOTSUPPORTED, Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
    CloseSocket(fixture, &socket);
    CHECK_STATUS(OS_ENOENT, Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketShutdown(inet, NULL, NET_INET_SHUTDOWN_BOTH));

    OpenStream(fixture, &socket, 2);
    CHECK_STATUS(OS_EINVALPARAMS, Shutdown(fixture, &socket, (enum NetInetShutdown)0));
    CHECK_STATUS(OS_EINVALPARAMS, Shutdown(fixture, &socket, (enum NetInetShutdown)4));
    CHECK_STATUS(OS_ENOTCONNECTED, Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
    StartConnect(fixture, &socket, 1, &peer);
    CHECK_STATUS(OS_ENOTCONNECTED, Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
    PeerSend(fixture, &peer, SYN | ACK, 0, 0);
    CHECK(Result(fixture, &socket, 1) == OS_EOK);
    ClearSent(fixture);
    fixture->EventCount = 0;

    // The reset arrives before the worker takes the request. The error counts,
    // and it is reported once.
    PeerOffer(fixture, &peer, peer.Next, RST, 0, 0);
    {
        NetInetRecord_t* record = RecordOf(fixture, &socket);
        CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
        atomic_store(&inet->ReadyMask, 0);
        Drain(fixture);
        CHECK(record->Stream.State == NET_INET_STREAM_FAILED);
        atomic_store(&inet->ReadyMask, NetInetBit(socket.Ref.Slot));
        Drain(fixture);
        CHECK(atomic_load(&record->ShutdownRequests) == 0);
        CHECK(record->Stream.Receive == NET_INET_STREAM_RECEIVE_DELIVER);
    }
    CHECK(fixture->EventCount == 1 && CountEvents(fixture, 2, NET_INET_EVENT_ENDED) == 1);
    CHECK_STATUS(OS_ENOTCONNECTED, Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
    CHECK(TakeError(fixture, &socket) == OS_ECONNRESET);
    CloseSocket(fixture, &socket);

    // A request that a close overtook does not reach the next socket of the
    // slot.
    OpenConnected(fixture, &socket, 3, &peer);
    ClearSent(fixture);
    CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
    CHECK_OK(NetInetSocketClose(inet, &socket.Ref));
    Drain(fixture);
    CHECK(atomic_load(&RecordOf(fixture, &socket)->ShutdownRequests) == NET_INET_SHUTDOWN_BOTH);
    peer.Ack++;
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    ClearSent(fixture);
    CHECK(fixture->Released[fixture->ReleasedCount - 1] == 3);
    CHECK(CountEvents(fixture, 3, NET_INET_EVENT_ENDED) == 0);
    FreePipes(&socket);
    OpenStream(fixture, &socket, 4);
    CHECK(socket.Ref.Slot == 0 && atomic_load(&RecordOf(fixture, &socket)->ShutdownRequests) == 0);
    CloseStream(fixture, &socket);
    OpenConnected(fixture, &socket, 5, &peer);
    SendReady(fixture, &socket);
    Drain(fixture);
    CHECK(!IsEnded(socket.Send) && !IsEnded(socket.Receive) && fixture->SentCount == 0);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// A shutdown of the stack releases a stream socket in every state. TCP is
// silent by then, so a closing socket is given up by the layer.
static void
TestStreamStackShutdown(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t sockets[5];
    Peer_t       peer;
    uint32_t     keys = 0;
    uint32_t     i;

    LearnPeer(fixture);
    OpenConnected(fixture, &sockets[0], 0, &peer);
    CHECK(ClientWrite(&sockets[0], 80, 5) == 80);
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &sockets[0].Ref));
    Drain(fixture);
    ClearSent(fixture);
    OpenConnected(fixture, &sockets[1], 1, &peer);
    OpenStream(fixture, &sockets[2], 2);
    StartConnect(fixture, &sockets[2], 1, &peer);
    OpenStream(fixture, &sockets[3], 3);
    // This one was closed, and its close has not run yet.
    OpenConnected(fixture, &sockets[4], 4, &peer);
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &sockets[4].Ref));
    CHECK(fixture->ReleasedCount == 0);

    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(fixture->ReleasedCount == 5 && InetStats(fixture).Sockets == 0);
    CHECK(fixture->SentCount == 0);
    for (i = 0; i < 5; i++) {
        keys |= 1U << fixture->Released[i];
        FreePipes(&sockets[i]);
    }
    CHECK(keys == 0x1F);
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

/**
 * Listeners and incoming connections.
 */

#define LISTEN_PORT 8000

static oserr_t
Listen(Fixture_t* fixture, TestSocket_t* socket, uint64_t requestId, uint32_t backlog)
{
    return NetInetSocketListen(fixture->Modules.Inet, &socket->Ref, requestId, backlog);
}

static void
OpenListener(Fixture_t* fixture, TestSocket_t* socket, uint64_t key, uint16_t port, uint32_t backlog)
{
    OpenStream(fixture, socket, key);
    CHECK_OK(Bind(fixture, socket, 1, (uint8_t[4]) { 0 }, port));
    CHECK(Result(fixture, socket, 1) == OS_EOK);
    CHECK_OK(Listen(fixture, socket, 2, backlog));
    CHECK(Result(fixture, socket, 2) == OS_EOK);
    fixture->EventCount = 0;
}

// Sends the SYN of a new connection of the peer.
static void
PeerConnects(Fixture_t* fixture, Peer_t* peerOut, uint16_t localPort, uint16_t remotePort)
{
    *peerOut = (Peer_t) { .LocalPort = localPort, .RemotePort = remotePort, .Next = PEER_ISN };
    PeerSend(fixture, peerOut, SYN, 0, 0);
}

static oserr_t
NextIncoming(Fixture_t* fixture, const TestSocket_t* listener, NetInetSocketRef_t* refOut)
{
    return NetInetSocketNextIncoming(fixture->Modules.Inet, &listener->Ref, refOut);
}

// Makes the pipes for a connection and hands them over, without running the
// stack.
static oserr_t
TryOpenIncoming(Fixture_t* fixture, const NetInetSocketRef_t* incoming, TestSocket_t* socket, uint64_t key)
{
    NetInetPipe_t send;
    NetInetPipe_t receive;

    memset(socket, 0, sizeof(*socket));
    socket->Send = NewPipe(STREAMBUFFER_MULTIPLE_WRITERS);
    socket->Receive = NewPipe(STREAMBUFFER_MULTIPLE_READERS);
    socket->Key = key;
    socket->Ref = *incoming;
    send = (NetInetPipe_t) { .Stream = socket->Send, .Capacity = PIPE_CAPACITY };
    receive = (NetInetPipe_t) { .Stream = socket->Receive, .Capacity = PIPE_CAPACITY };
    return NetInetSocketOpenIncoming(fixture->Modules.Inet, incoming, key, &send, &receive);
}

// Checks the SYN-ACK of an incoming connection and lets the peer take it.
static void
TakeSynAck(Fixture_t* fixture, Peer_t* peer)
{
    const uint8_t* tcp = SentTcp(fixture, 0);

    CHECK(fixture->SentCount == 1);
    CHECK((tcp[13] & (FIN | SYN | RST | ACK)) == (SYN | ACK) && ReadBe32(&tcp[8]) == peer->Next);
    CHECK(ReadBe16(&tcp[0]) == peer->LocalPort && ReadBe16(&tcp[2]) == peer->RemotePort);
    CHECK(ReadBe16(&tcp[14]) == PIPE_CAPACITY);
    peer->Ack = ReadBe32(&tcp[4]) + 1;
    ClearSent(fixture);
}

// Takes a connection from the listener, opens it and finishes its handshake.
static void
AcceptIncoming(Fixture_t* fixture, const TestSocket_t* listener, TestSocket_t* socket, uint64_t key, Peer_t* peer)
{
    NetInetSocketRef_t ref;

    CHECK_OK(NextIncoming(fixture, listener, &ref));
    CHECK_OK(TryOpenIncoming(fixture, &ref, socket, key));
    Drain(fixture);
    TakeSynAck(fixture, peer);
    PeerSend(fixture, peer, ACK, 0, 0);
    CHECK(Result(fixture, socket, 0) == OS_EOK);
    CHECK(CountEvents(fixture, key, NET_INET_EVENT_ACCEPTABLE) == 1);
}

// Checks an incoming connection whose handshake failed, and closes it.
static void
CheckIncomingFailed(Fixture_t* fixture, TestSocket_t* socket, oserr_t status)
{
    uint8_t  bytes[4];
    uint16_t port;

    CHECK(Result(fixture, socket, 0) == status);
    CHECK(CountEvents(fixture, socket->Key, NET_INET_EVENT_ACCEPTABLE) == 1);
    CHECK(CountEvents(fixture, socket->Key, NET_INET_EVENT_ENDED) == 0);
    CHECK(IsEnded(socket->Send) && IsEnded(socket->Receive));
    CHECK(TakeError(fixture, socket) == OS_EOK);
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK_STATUS(OS_ENOTCONNECTED, Shutdown(fixture, socket, NET_INET_SHUTDOWN_BOTH));
    ClearSent(fixture);
    CloseSocket(fixture, socket);
    CHECK(fixture->SentCount == 0);
}

static int
StateOf(Fixture_t* fixture, uint32_t slot)
{
    return atomic_load(&fixture->Modules.Inet->Records[slot].State);
}

static void
TestListen(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t socket;
    TestSocket_t other;
    Peer_t       peer;
    uint8_t      bytes[4];
    uint16_t     port;

    LearnPeer(fixture);
    OpenSocket(fixture, &socket, 1);
    CHECK_STATUS(OS_ENOTSUPPORTED, Listen(fixture, &socket, 1, 4));
    CloseSocket(fixture, &socket);
    CHECK_STATUS(OS_ENOENT, Listen(fixture, &socket, 1, 4));

    // A listener without a bind gets a port. One request at a time.
    OpenStream(fixture, &socket, 2);
    CHECK_OK(Listen(fixture, &socket, 5, 1));
    CHECK_STATUS(OS_EBUSY, Listen(fixture, &socket, 6, 1));
    CHECK(Result(fixture, &socket, 5) == OS_EOK);
    CHECK(CountEvents(fixture, 2, NET_INET_EVENT_RESULT) == 1);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == 41000);
    CHECK_STATUS(OS_ENOTCONNECTED, GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK_STATUS(OS_ENOTCONNECTED, Shutdown(fixture, &socket, NET_INET_SHUTDOWN_BOTH));
    SendReady(fixture, &socket);
    Drain(fixture);

    // With a backlog of 1 the second SYN is dropped. A new backlog takes it.
    PeerConnects(fixture, &peer, 41000, 7001);
    PeerConnects(fixture, &peer, 41000, 7002);
    CHECK(TcpStats(fixture).Dropped[NET_TCP_DROP_BACKLOG] == 1 && InetStats(fixture).StreamIncoming == 1);
    CHECK_OK(Listen(fixture, &socket, 7, 2));
    CHECK(Result(fixture, &socket, 7) == OS_EOK);
    PeerConnects(fixture, &peer, 41000, 7002);
    CHECK(InetStats(fixture).StreamIncoming == 2);

    CHECK_OK(Connect(fixture, &socket, 8, g_peerAddress, PEER_PORT));
    CHECK(Result(fixture, &socket, 8) == OS_EISCONNECTED);
    CloseStream(fixture, &socket);
    CHECK(InetStats(fixture).Sockets == 0 && TcpStats(fixture).Sockets == 0);

    // A connection cannot listen, and a port in use is refused.
    OpenConnected(fixture, &socket, 3, &peer);
    CHECK_OK(Listen(fixture, &socket, 9, 1));
    CHECK(Result(fixture, &socket, 9) == OS_EINVALPARAMS);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    FinishStream(fixture, &socket, &peer);
    OpenListener(fixture, &socket, 4, LISTEN_PORT, 1);
    OpenStream(fixture, &other, 5);
    CHECK_OK(Bind(fixture, &other, 1, (uint8_t[4]) { 0 }, LISTEN_PORT));
    CHECK(Result(fixture, &other, 1) == OS_EADDRINUSE);
    CloseStream(fixture, &other);
    CloseStream(fixture, &socket);
    Stop(fixture);
}

// The peer is answered once the pipes exist, and the new socket is a connection
// like any other after the handshake.
static void
TestIncoming(void)
{
    Fixture_t*         fixture = Start();
    NetInet_t*         inet = fixture->Modules.Inet;
    TestSocket_t       listener;
    TestSocket_t       socket;
    NetInetSocketRef_t ref;
    NetInetSocketRef_t none;
    Peer_t             peer;
    uint64_t           id;
    oserr_t            status;
    uint8_t            bytes[4];
    uint16_t           port;
    uint32_t           before;

    LearnPeer(fixture);
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 4);
    CHECK_STATUS(OS_ENOENT, NextIncoming(fixture, &listener, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketNextIncoming(inet, &listener.Ref, NULL));
    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    CHECK(fixture->SentCount == 0 && InetStats(fixture).StreamIncoming == 1);
    CHECK(fixture->EventCount == 1 && CountEvents(fixture, 1, NET_INET_EVENT_INCOMING) == 1);

    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    CHECK_STATUS(OS_ENOENT, NextIncoming(fixture, &listener, &none));
    CHECK(StateOf(fixture, ref.Slot) == NET_INET_RECORD_OFFERED);

    // The reference is no socket yet, and other references open nothing.
    CHECK_STATUS(OS_ENOENT, NetInetSocketClose(inet, &ref));
    none = (NetInetSocketRef_t) { .Slot = ref.Slot, .Generation = ref.Generation + 1 };
    CHECK_STATUS(OS_ENOENT, NetInetSocketRefuseIncoming(inet, &none));
    CHECK_STATUS(OS_ENOENT, NetInetSocketRefuseIncoming(inet, &listener.Ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketRefuseIncoming(inet, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketRefuseIncoming(inet, &(NetInetSocketRef_t) { TEST_SOCKETS, 1 }));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpenIncoming(inet, &ref, 2, NULL, NULL));
    Drain(fixture);
    CHECK(StateOf(fixture, ref.Slot) == NET_INET_RECORD_OFFERED);

    before = atomic_load(&fixture->Wakes);
    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 2));
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    CHECK_STATUS(OS_ENOENT, NetInetSocketRefuseIncoming(inet, &ref));
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
    CHECK(port == LISTEN_PORT && memcmp(bytes, g_ourAddress, 4) == 0);
    CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_PEER, bytes, &port));
    CHECK(port == 7001 && memcmp(bytes, g_peerAddress, 4) == 0);
    CHECK(!NetCoreRunPass(fixture->Core));
    TakeSynAck(fixture, &peer);

    // The handshake holds the result slot.
    CHECK_STATUS(OS_ENOENT, NetInetSocketTakeResult(inet, &socket.Ref, &id, &status));
    CHECK_STATUS(OS_EBUSY, Listen(fixture, &socket, 9, 1));
    CHECK(fixture->EventCount == 1);

    // Bytes that come with the last acknowledgment are there with the result.
    PeerSend(fixture, &peer, ACK, 50, 6);
    CHECK(CountEvents(fixture, 2, NET_INET_EVENT_ACCEPTABLE) == 1);
    CHECK(CountEvents(fixture, 2, NET_INET_EVENT_RECEIVED) == 1);
    CHECK(CountEvents(fixture, 1, NET_INET_EVENT_ACCEPTABLE) == 0);
    CHECK(Result(fixture, &socket, 0) == OS_EOK);
    CHECK(ClientRead(&socket, PIPE_CAPACITY, 6) == 50);
    ClearSent(fixture);
    CHECK(ClientWrite(&socket, 30, 2) == 30);
    SendReady(fixture, &socket);
    Drain(fixture);
    CheckSegment(fixture, 0, ACK, peer.Ack, 30, 2);
    ClearSent(fixture);
    peer.Ack += 30;
    PeerSend(fixture, &peer, ACK, 0, 0);

    // The listener goes, the connection stays.
    CloseStream(fixture, &listener);
    CHECK(InetStats(fixture).Sockets == 1);
    FinishStream(fixture, &socket, &peer);
    Stop(fixture);
}

// Handshakes that fail after the caller made the pipes.
static void
TestIncomingFails(void)
{
    Fixture_t*         fixture = Start();
    TestSocket_t       listener;
    TestSocket_t       socket;
    TestSocket_t       other;
    NetInetSocketRef_t ref;
    Peer_t             peer;

    LearnPeer(fixture);
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 4);

    // The peer resets.
    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 2));
    Drain(fixture);
    TakeSynAck(fixture, &peer);
    PeerSend(fixture, &peer, RST, 0, 0);
    CheckIncomingFailed(fixture, &socket, OS_ECONNRESET);

    // It never answers the SYN-ACK.
    PeerConnects(fixture, &peer, LISTEN_PORT, 7002);
    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 3));
    RunFor(fixture, 30 * SECOND);
    CheckIncomingFailed(fixture, &socket, OS_ETIMEOUT);

    // It resets while the connection is offered, so TCP has it no more.
    PeerConnects(fixture, &peer, LISTEN_PORT, 7003);
    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    PeerSend(fixture, &peer, RST, 0, 0);
    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 4));
    CheckIncomingFailed(fixture, &socket, OS_ENOENT);

    // The client changes a pipe before the worker uses it.
    PeerConnects(fixture, &peer, LISTEN_PORT, 7004);
    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 5));
    socket.Receive->capacity = PIPE_CAPACITY / 2;
    CheckIncomingFailed(fixture, &socket, OS_EPROTOCOL);
    CHECK(InetStats(fixture).StreamAborted == 0);

    // The record of this socket held a request before a new connection gets it.
    // The handshake of the connection reports request ID 0.
    OpenSocket(fixture, &other, 6);
    CHECK_OK(Bind(fixture, &other, 9, g_ourAddress, 5000));
    CHECK(Result(fixture, &other, 9) == OS_EOK);
    CloseSocket(fixture, &other);
    PeerConnects(fixture, &peer, LISTEN_PORT, 7005);
    AcceptIncoming(fixture, &listener, &socket, 7, &peer);
    CHECK(socket.Ref.Slot == other.Ref.Slot);
    FinishStream(fixture, &socket, &peer);
    CloseStream(fixture, &listener);
    CHECK(TcpStats(fixture).Sockets == 1);
    Stop(fixture);
}

// TCP drops a connection that waits too long. The caller learns of it when it
// opens or refuses it.
static void
TestIncomingLate(void)
{
    Fixture_t*         fixture = Start();
    TestSocket_t       listener;
    TestSocket_t       socket;
    NetInetSocketRef_t refs[2];
    Peer_t             peer;

    LearnPeer(fixture);
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 4);
    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    PeerConnects(fixture, &peer, LISTEN_PORT, 7002);
    CHECK_OK(NextIncoming(fixture, &listener, &refs[0]));
    RunFor(fixture, 11 * SECOND);
    CHECK(TcpStats(fixture).IncomingExpired == 2 && TcpStats(fixture).Sockets == 1);
    CHECK_OK(NextIncoming(fixture, &listener, &refs[1]));
    CHECK_OK(TryOpenIncoming(fixture, &refs[0], &socket, 2));
    CheckIncomingFailed(fixture, &socket, OS_ENOENT);
    CHECK_OK(NetInetSocketRefuseIncoming(fixture->Modules.Inet, &refs[1]));
    Drain(fixture);
    CHECK(InetStats(fixture).Sockets == 1 && fixture->SentCount == 0);
    CloseStream(fixture, &listener);
    Stop(fixture);
}

// A refused connection sends nothing, gives its record and its place in the
// backlog back, and the peer can try again.
static void
TestIncomingRefused(void)
{
    Fixture_t*         fixture = Start();
    NetInet_t*         inet = fixture->Modules.Inet;
    TestSocket_t       listener;
    TestSocket_t       socket;
    NetInetSocketRef_t ref;
    NetInetSocketRef_t again;
    Peer_t             peer;
    uint32_t           before;

    LearnPeer(fixture);
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 1);
    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    before = atomic_load(&fixture->Wakes);
    CHECK_OK(NetInetSocketRefuseIncoming(inet, &ref));
    CHECK(atomic_load(&fixture->Wakes) == before + 1);
    CHECK(StateOf(fixture, ref.Slot) == NET_INET_RECORD_REFUSED);
    CHECK_STATUS(OS_ENOENT, NetInetSocketRefuseIncoming(inet, &ref));
    CHECK_STATUS(OS_ENOENT, TryOpenIncoming(fixture, &ref, &socket, 2));
    FreePipes(&socket);
    CHECK(!NetCoreRunPass(fixture->Core));
    CHECK(StateOf(fixture, ref.Slot) == NET_INET_RECORD_FREE);
    CHECK(fixture->SentCount == 0 && fixture->ReleasedCount == 0);
    CHECK(TcpStats(fixture).IncomingRefused == 1 && TcpStats(fixture).Sockets == 1);

    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    CHECK_OK(NextIncoming(fixture, &listener, &again));
    CHECK(again.Slot == ref.Slot && again.Generation != ref.Generation);
    CHECK_STATUS(OS_ENOENT, NetInetSocketRefuseIncoming(inet, &ref));
    CHECK_OK(NetInetSocketRefuseIncoming(inet, &again));
    Drain(fixture);
    CloseStream(fixture, &listener);
    Stop(fixture);
}

// Without a free record a connection is refused inside the event, and the caller
// hears nothing of it.
static void
TestIncomingNoRecord(void)
{
    Fixture_t*         fixture = Start();
    TestSocket_t       listener;
    TestSocket_t       socket;
    TestSocket_t       fill[TEST_SOCKETS - 1];
    NetInetSocketRef_t ref;
    Peer_t             peer;
    uint32_t           i;

    LearnPeer(fixture);
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 4);
    for (i = 0; i < TEST_SOCKETS - 1; i++) {
        OpenSocket(fixture, &fill[i], 10 + i);
    }
    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    CHECK(fixture->EventCount == 0 && fixture->SentCount == 0);
    CHECK_STATUS(OS_ENOENT, NextIncoming(fixture, &listener, &ref));
    CHECK(InetStats(fixture).StreamIncomingRefused == 1 && InetStats(fixture).StreamIncoming == 0);
    CHECK(TcpStats(fixture).IncomingRefused == 1 && TcpStats(fixture).Sockets == 1);

    CloseSocket(fixture, &fill[0]);
    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    CHECK(CountEvents(fixture, 1, NET_INET_EVENT_INCOMING) == 1);

    // The connection holds the last record.
    CHECK_STATUS(OS_EBUSY, TryOpenSocket(fixture, &socket, 50));
    FreePipes(&socket);
    AcceptIncoming(fixture, &listener, &socket, 2, &peer);
    FinishStream(fixture, &socket, &peer);
    for (i = 1; i < TEST_SOCKETS - 1; i++) {
        CloseSocket(fixture, &fill[i]);
    }
    CloseStream(fixture, &listener);
    Stop(fixture);
}

// Each listener only gives out its own connections, and one that is accepted
// makes room in the backlog.
static void
TestIncomingTwoListeners(void)
{
    Fixture_t*         fixture = Start();
    TestSocket_t       first;
    TestSocket_t       second;
    TestSocket_t       sockets[3];
    NetInetSocketRef_t ref;
    Peer_t             peers[4];
    uint32_t           i;

    LearnPeer(fixture);
    OpenListener(fixture, &first, 1, LISTEN_PORT, 1);
    OpenListener(fixture, &second, 2, LISTEN_PORT + 1, 1);
    PeerConnects(fixture, &peers[1], LISTEN_PORT + 1, 7002);
    CHECK_STATUS(OS_ENOENT, NextIncoming(fixture, &first, &ref));
    PeerConnects(fixture, &peers[0], LISTEN_PORT, 7001);
    CHECK(CountEvents(fixture, 1, NET_INET_EVENT_INCOMING) == 1);
    CHECK(CountEvents(fixture, 2, NET_INET_EVENT_INCOMING) == 1);
    AcceptIncoming(fixture, &first, &sockets[0], 10, &peers[0]);
    AcceptIncoming(fixture, &second, &sockets[1], 11, &peers[1]);
    PeerConnects(fixture, &peers[2], LISTEN_PORT, 7003);
    AcceptIncoming(fixture, &first, &sockets[2], 12, &peers[2]);
    CHECK_STATUS(OS_ENOENT, NextIncoming(fixture, &first, &ref));

    // Closing one leaves the connection of the other alone.
    PeerConnects(fixture, &peers[3], LISTEN_PORT, 7004);
    CloseStream(fixture, &second);
    CHECK_OK(NextIncoming(fixture, &first, &ref));
    CHECK_OK(NetInetSocketRefuseIncoming(fixture->Modules.Inet, &ref));
    Drain(fixture);
    CloseStream(fixture, &first);
    CHECK(InetStats(fixture).Sockets == 3);
    for (i = 0; i < 3; i++) {
        FinishStream(fixture, &sockets[i], &peers[i]);
    }
    Stop(fixture);
}

// The listener closes with a connection in every state on the way to the
// caller. The numbers of the sockets are their keys.
static void
TestListenerCloses(void)
{
    Fixture_t*         fixture = Start();
    NetInet_t*         inet = fixture->Modules.Inet;
    TestSocket_t       listener;
    TestSocket_t       opened;
    TestSocket_t       accepting;
    TestSocket_t       late;
    NetInetSocketRef_t refs[4];
    NetInetSocketRef_t refused;
    Peer_t             peers[6];
    uint32_t           i;
    uint32_t           incoming = 0;

    LearnPeer(fixture);
    // INCOMING only: two of them, both go with the listener.
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 4);
    PeerConnects(fixture, &peers[0], LISTEN_PORT, 7001);
    PeerConnects(fixture, &peers[1], LISTEN_PORT, 7002);
    CHECK(InetStats(fixture).Sockets == 3);
    CloseSocket(fixture, &listener);
    CHECK(InetStats(fixture).Sockets == 0 && TcpStats(fixture).Sockets == 0);
    CHECK(fixture->ReleasedCount == 1);

    // REFUSED before the worker ran, with the close behind it and before it.
    for (i = 0; i < 2; i++) {
        OpenListener(fixture, &listener, 2, LISTEN_PORT, 4);
        PeerConnects(fixture, &peers[0], LISTEN_PORT, 7001);
        CHECK_OK(NextIncoming(fixture, &listener, &refused));
        if (i == 0) {
            CHECK_OK(NetInetSocketRefuseIncoming(inet, &refused));
            CHECK_OK(NetInetSocketClose(inet, &listener.Ref));
        } else {
            CHECK_OK(NetInetSocketClose(inet, &listener.Ref));
            Drain(fixture);
            CHECK(StateOf(fixture, refused.Slot) == NET_INET_RECORD_OFFERED);
            CHECK(InetStats(fixture).Sockets == 1 && TcpStats(fixture).Sockets == 0);
            CHECK_OK(NetInetSocketRefuseIncoming(inet, &refused));
        }
        Drain(fixture);
        FreePipes(&listener);
        CHECK(InetStats(fixture).Sockets == 0 && TcpStats(fixture).Sockets == 0);
        CHECK(fixture->ReleasedCount == 2 + i);
    }

    // One of each: accepting, opened but not served, offered, and waiting.
    OpenListener(fixture, &listener, 3, LISTEN_PORT, 4);
    for (i = 0; i < 4; i++) {
        PeerConnects(fixture, &peers[i], LISTEN_PORT, (uint16_t)(7001 + i));
    }
    for (i = 0; i < 3; i++) {
        CHECK_OK(NextIncoming(fixture, &listener, &refs[i]));
    }
    CHECK_OK(TryOpenIncoming(fixture, &refs[0], &accepting, 30));
    Drain(fixture);
    TakeSynAck(fixture, &peers[0]);
    CHECK_OK(TryOpenIncoming(fixture, &refs[1], &opened, 31));
    CHECK_OK(NetInetSocketClose(inet, &listener.Ref));
    // The close runs before the open is served.
    atomic_fetch_and(&inet->ReadyMask, ~NetInetBit(refs[1].Slot));
    Drain(fixture);
    FreePipes(&listener);
    for (i = 0; i < TEST_SOCKETS; i++) {
        incoming += StateOf(fixture, i) == NET_INET_RECORD_INCOMING ? 1 : 0;
    }
    CHECK(incoming == 0 && StateOf(fixture, refs[2].Slot) == NET_INET_RECORD_OFFERED);
    CHECK(InetStats(fixture).Sockets == 3 && TcpStats(fixture).Sockets == 1);

    // The one whose handshake runs is not touched.
    PeerSend(fixture, &peers[0], ACK, 0, 0);
    CHECK(Result(fixture, &accepting, 0) == OS_EOK);
    SendReady(fixture, &opened);
    CheckIncomingFailed(fixture, &opened, OS_ENOENT);
    CHECK_OK(TryOpenIncoming(fixture, &refs[2], &late, 32));
    CheckIncomingFailed(fixture, &late, OS_ENOENT);
    FinishStream(fixture, &accepting, &peers[0]);
    CHECK(InetStats(fixture).Sockets == 0);
    Stop(fixture);
}

// A socket that is closed before the worker gave TCP its pipes, and one that is
// closed in the middle of the handshake.
static void
TestIncomingClosedEarly(void)
{
    Fixture_t*         fixture = Start();
    TestSocket_t       listener;
    TestSocket_t       socket;
    NetInetSocketRef_t ref;
    Peer_t             peer;
    uint64_t           held;
    uint32_t           round;

    LearnPeer(fixture);
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 4);
    for (round = 0; round < 2; round++) {
        PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
        CHECK_OK(NextIncoming(fixture, &listener, &ref));
        if (round == 1) {
            // TCP lost the connection meanwhile.
            PeerSend(fixture, &peer, RST, 0, 0);
        }
        CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 2));
        CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
        Drain(fixture);
        CHECK(fixture->ReleasedCount == round + 1 && fixture->Released[round] == 2);
        CHECK(fixture->SentCount == 0 && TcpStats(fixture).Sockets == 1);
        CHECK(CountEvents(fixture, 2, NET_INET_EVENT_ACCEPTABLE) == 0);
        FreePipes(&socket);
    }
    CHECK(TcpStats(fixture).IncomingRefused == 1);

    PeerConnects(fixture, &peer, LISTEN_PORT, 7002);
    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 3));
    Drain(fixture);
    TakeSynAck(fixture, &peer);
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 2);
    PeerSend(fixture, &peer, ACK, 0, 0);
    CheckSegment(fixture, fixture->SentCount - 1, FIN | ACK, peer.Ack, 0, 0);
    peer.Ack++;
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    CHECK(fixture->ReleasedCount == 3 && CountEvents(fixture, 3, NET_INET_EVENT_ACCEPTABLE) == 0);
    FreePipes(&socket);
    ClearSent(fixture);

    // The handshake ends between the close and its work item.
    PeerConnects(fixture, &peer, LISTEN_PORT, 7003);
    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 4));
    Drain(fixture);
    TakeSynAck(fixture, &peer);
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
    held = atomic_exchange(&fixture->Modules.Inet->ReadyMask, 0);
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(RecordOf(fixture, &socket)->Stream.State == NET_INET_STREAM_CONNECTED && fixture->ReleasedCount == 3);
    atomic_store(&fixture->Modules.Inet->ReadyMask, held);
    Drain(fixture);
    peer.Ack++;
    PeerSend(fixture, &peer, FIN | ACK, 0, 0);
    CHECK(fixture->ReleasedCount == 4 && CountEvents(fixture, 4, NET_INET_EVENT_ACCEPTABLE) == 0);
    FreePipes(&socket);
    ClearSent(fixture);
    CloseStream(fixture, &listener);
    Stop(fixture);
}

/**
 * What takes the record of a connection while NextIncoming looks at it.
 */
enum OfferRaceKind {
    // Nothing. The record is free.
    OFFER_RACE_FREED = 0,
    // A connection of another listener.
    OFFER_RACE_OTHER_LISTENER,
    // A connection of a new listener in the slot of the closed one, so only the
    // generation tells the two apart.
    OFFER_RACE_SAME_SLOT,
    OFFER_RACE_COUNT
};

// The hook of NextIncoming has no context, so what it needs is kept here.
typedef struct OfferRace {
    Fixture_t*         Fixture;
    enum OfferRaceKind Kind;
    TestSocket_t       First;
    TestSocket_t       Second;
    TestSocket_t       Third;
    Peer_t             Peer;
} OfferRace_t;

static OfferRace_t g_offerRace;

// Closes the first listener between the look of NextIncoming at its connection
// and the exchange that takes it. The third socket takes the slot of that
// listener, so the next connection gets the record of the old one.
static void
ReplaceIncoming(void)
{
    Fixture_t* fixture = g_offerRace.Fixture;

    // Once is enough.
    NetInetTestBeforeOffer = NULL;
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &g_offerRace.First.Ref));
    Drain(fixture);
    if (g_offerRace.Kind == OFFER_RACE_OTHER_LISTENER) {
        OpenStream(fixture, &g_offerRace.Third, 3);
        PeerConnects(fixture, &g_offerRace.Peer, LISTEN_PORT + 1, 7002);
    } else if (g_offerRace.Kind == OFFER_RACE_SAME_SLOT) {
        OpenListener(fixture, &g_offerRace.Third, 3, LISTEN_PORT, 4);
        CHECK(g_offerRace.Third.Ref.Slot == g_offerRace.First.Ref.Slot);
        PeerConnects(fixture, &g_offerRace.Peer, LISTEN_PORT, 7002);
    }
}

// The listener closes while NextIncoming looks at a connection of it. The record
// is free then, or it holds a connection of another listener. That one must not
// be handed out for the closed listener, and its record must not be lost.
static void
TestIncomingStaleListener(void)
{
    Fixture_t*         fixture;
    NetInetSocketRef_t ref;
    uint32_t           kind;

    for (kind = 0; kind < OFFER_RACE_COUNT; kind++) {
        memset(&g_offerRace, 0, sizeof(g_offerRace));
        fixture = g_offerRace.Fixture = Start();
        g_offerRace.Kind = (enum OfferRaceKind)kind;
        LearnPeer(fixture);
        OpenListener(fixture, &g_offerRace.Second, 2, LISTEN_PORT + 1, 4);
        OpenListener(fixture, &g_offerRace.First, 1, LISTEN_PORT, 4);
        PeerConnects(fixture, &g_offerRace.Peer, LISTEN_PORT, 7001);
        CHECK(StateOf(fixture, 2) == NET_INET_RECORD_INCOMING);

        NetInetTestBeforeOffer = ReplaceIncoming;
        CHECK_STATUS(OS_ENOENT, NextIncoming(fixture, &g_offerRace.First, &ref));
        CHECK(NetInetTestBeforeOffer == NULL);
        FreePipes(&g_offerRace.First);
        if (kind == OFFER_RACE_FREED) {
            CHECK(StateOf(fixture, 2) == NET_INET_RECORD_FREE);
        } else {
            CHECK(StateOf(fixture, 2) == NET_INET_RECORD_REFUSED && InetStats(fixture).StreamIncoming == 2);
            Drain(fixture);
            CHECK(StateOf(fixture, 2) == NET_INET_RECORD_FREE && TcpStats(fixture).IncomingRefused == 1);
            CloseStream(fixture, &g_offerRace.Third);
        }
        CloseStream(fixture, &g_offerRace.Second);
        CHECK(InetStats(fixture).Sockets == 0 && TcpStats(fixture).Sockets == 0);
        Stop(fixture);
    }
}

// A shutdown during the handshake is done by TCP after it.
static void
TestIncomingShutdown(void)
{
    Fixture_t*         fixture = Start();
    TestSocket_t       listener;
    TestSocket_t       socket;
    NetInetSocketRef_t ref;
    Peer_t             peer;

    LearnPeer(fixture);
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 4);
    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    CHECK_OK(NextIncoming(fixture, &listener, &ref));
    // The worker opens the connection and closes its send side in one item.
    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, 2));
    CHECK_OK(Shutdown(fixture, &socket, NET_INET_SHUTDOWN_SEND));
    Drain(fixture);
    CHECK(IsEnded(socket.Send) && !IsEnded(socket.Receive));
    TakeSynAck(fixture, &peer);
    PeerSend(fixture, &peer, ACK, 0, 0);
    CHECK(Result(fixture, &socket, 0) == OS_EOK);
    CHECK(fixture->SentCount == 1);
    CheckSegment(fixture, 0, FIN | ACK, peer.Ack, 0, 0);
    ClearSent(fixture);
    FinishStream(fixture, &socket, &peer);
    CloseStream(fixture, &listener);
    Stop(fixture);
}

// A shutdown of the stack ends listeners and connections on the way. One that
// the caller holds keeps the stack alive until it is opened or given back. The
// worker closes a socket that is opened this late.
static void
TestIncomingStackShutdown(void)
{
    Fixture_t*         fixture = Start();
    TestSocket_t       listener;
    TestSocket_t       opened;
    TestSocket_t       late;
    NetInetSocketRef_t refs[3];
    Peer_t             peer;
    uint32_t           i;

    LearnPeer(fixture);
    OpenListener(fixture, &listener, 1, LISTEN_PORT, 4);
    for (i = 0; i < 4; i++) {
        PeerConnects(fixture, &peer, LISTEN_PORT, (uint16_t)(7001 + i));
    }
    for (i = 0; i < 3; i++) {
        CHECK_OK(NextIncoming(fixture, &listener, &refs[i]));
    }
    CHECK_OK(TryOpenIncoming(fixture, &refs[0], &opened, 2));
    CHECK_STATUS(OS_EBUSY, NetCoreShutdown(fixture->Core));
    CHECK(fixture->ReleasedCount == 2 && InetStats(fixture).Sockets == 2);
    CHECK_OK(TryOpenIncoming(fixture, &refs[1], &late, 3));
    CHECK_OK(NetInetSocketRefuseIncoming(fixture->Modules.Inet, &refs[2]));
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(fixture->ReleasedCount == 3 && fixture->Released[2] == 3 && fixture->SentCount == 0);
    CHECK(CountEvents(fixture, 3, NET_INET_EVENT_ACCEPTABLE) == 0);
    FreePipes(&listener);
    FreePipes(&opened);
    FreePipes(&late);
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

/**
 * Threads. The worker runs passes on a thread of its own and reports every
 * transmit at once. Other threads open sockets, bind them, send datagrams and
 * close them, as the socket manager and its clients do.
 */

#define THREADS          4
#define ROUNDS           25
#define THREAD_DATAGRAMS 6

typedef struct Threads {
    Fixture_t*  Fixture;
    atomic_bool Stop;
    atomic_uint Released;
    atomic_uint Results;
} Threads_t;

static Threads_t g_threads;

static void
ThreadNotify(void* context, uint64_t key, enum NetInetEvent event)
{
    if (event == NET_INET_EVENT_RESULT) {
        atomic_fetch_add(&g_threads.Results, 1);
    }
}

static void
ThreadReleased(void* context, uint64_t key)
{
    atomic_fetch_add(&g_threads.Released, 1);
}

static void*
WorkerMain(void* argument)
{
    Fixture_t* fixture = g_threads.Fixture;

    while (!atomic_load(&g_threads.Stop)) {
        NetCoreRunPass(fixture->Core);
        // Finishing a frame runs the stack, which can send more of them. The
        // finished ones are dropped from the record, so it never fills up.
        while (fixture->Finished < fixture->SentCount) {
            FinishSome(fixture, 1);
            memmove(&fixture->Sent[0], &fixture->Sent[1], (fixture->SentCount - 1) * sizeof(SentFrame_t));
            fixture->SentCount--;
            fixture->Finished--;
        }
        sched_yield();
    }
    return NULL;
}

static void*
SocketMain(void* argument)
{
    Fixture_t*   fixture = g_threads.Fixture;
    uint32_t     index = (uint32_t)(uintptr_t)argument;
    TestSocket_t socket;
    uint64_t     id;
    oserr_t      status;
    uint8_t      bytes[4];
    uint16_t     port;
    uint32_t     round;
    uint32_t     i;

    for (round = 0; round < ROUNDS; round++) {
        CHECK_OK(TryOpenSocket(fixture, &socket, index));
        // This mark makes the worker look at the request slot while the bind is
        // written into it.
        CHECK_OK(NetInetSocketSendReady(fixture->Modules.Inet, &socket.Ref));
        CHECK_OK(Bind(fixture, &socket, round, (uint8_t[4]) { 0 }, (uint16_t)(6000 + index)));
        while (NetInetSocketTakeResult(fixture->Modules.Inet, &socket.Ref, &id, &status) != OS_EOK) {
            sched_yield();
        }
        CHECK(id == round && status == OS_EOK);
        // The worker published the address before it stored the result, so
        // this thread sees the bound port once it took the result.
        CHECK_OK(GetAddress(fixture, &socket, NET_INET_ADDRESS_LOCAL, bytes, &port));
        CHECK(port == 6000 + index && memcmp(bytes, (uint8_t[4]) { 0 }, 4) == 0);
        for (i = 0; i < THREAD_DATAGRAMS; i++) {
            while (!ClientSend(&socket, g_peerAddress, 7000, 16, (uint8_t)i)) {
                sched_yield();
            }
            CHECK_OK(NetInetSocketSendReady(fixture->Modules.Inet, &socket.Ref));
        }
        CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket.Ref));
        // The pipes stay mapped until the worker released the socket.
        while (atomic_load_explicit(&fixture->Modules.Inet->Records[socket.Ref.Slot].State, memory_order_acquire) !=
               NET_INET_RECORD_FREE) {
            sched_yield();
        }
        FreePipes(&socket);
    }
    return NULL;
}

static void
TestThreads(void)
{
    NetInetHooks_t hooks = { .Notify = ThreadNotify, .Released = ThreadReleased };
    pthread_t      worker;
    pthread_t      threads[THREADS];
    NetInetStats_t stats;
    uint32_t       i;

    memset(&g_threads, 0, sizeof(g_threads));
    g_threads.Fixture = Start();
    LearnPeer(g_threads.Fixture);
    // The fixture hooks are replaced before any socket exists.
    hooks.Context = &g_threads;
    CHECK_OK(NetInetSetHooks(g_threads.Fixture->Modules.Inet, &hooks));
    CHECK(pthread_create(&worker, NULL, WorkerMain, NULL) == 0);
    for (i = 0; i < THREADS; i++) {
        CHECK(pthread_create(&threads[i], NULL, SocketMain, (void*)(uintptr_t)i) == 0);
    }
    for (i = 0; i < THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    atomic_store(&g_threads.Stop, true);
    CHECK(pthread_join(worker, NULL) == 0);

    FinishTransmits(g_threads.Fixture);
    stats = InetStats(g_threads.Fixture);
    CHECK(atomic_load(&g_threads.Released) == THREADS * ROUNDS);
    CHECK(atomic_load(&g_threads.Results) == THREADS * ROUNDS);
    CHECK(stats.Sockets == 0);
    CHECK(stats.SendsAccepted + stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] <= THREADS * ROUNDS * THREAD_DATAGRAMS);
    CHECK(stats.SendDropped[NET_INET_SEND_DROP_MALFORMED] == 0 && stats.SendDropped[NET_INET_SEND_DROP_REFUSED] == 0);
    // UDP does not report the end of a datagram to a socket that was closed
    // before it, so only UDP itself knows every end.
    CHECK(stats.SendsCompleted + stats.SendsFailed <= stats.SendsAccepted);
    {
        NetUdpStats_t udp;
        NetUdpGetStats(g_threads.Fixture->Modules.Udp, &udp);
        CHECK(udp.SendsAccepted == stats.SendsAccepted && udp.SendsInFlight == 0);
        CHECK(udp.SendsCompleted + udp.SendsFailed == udp.SendsAccepted);
    }
    Stop(g_threads.Fixture);
}

/**
 * Threads that open and close sockets while the stack shuts down. The thread of
 * the test is the worker. Every round has a stack of its own.
 */

#define SHUTDOWN_THREADS 2
#define SHUTDOWN_KEYS    4096

// ThreadSanitizer makes a round slower, so it gets fewer of them.
#if __has_feature(thread_sanitizer)
#define SHUTDOWN_ROUNDS 100
#else
#define SHUTDOWN_ROUNDS 400
#endif

typedef struct ShutdownRace {
    Fixture_t*  Fixture;
    atomic_uint Opened;
    atomic_uint Finished;
    atomic_uint Released[SHUTDOWN_KEYS];
} ShutdownRace_t;

static ShutdownRace_t g_shutdownRace;

static void
ShutdownReleased(void* context, uint64_t key)
{
    CHECK(key < SHUTDOWN_KEYS && atomic_fetch_add(&g_shutdownRace.Released[key], 1) == 0);
}

// Opens and closes sockets until the stack refuses a new one. The shutdown can
// close a socket before this thread does.
static void*
ShutdownSocketMain(void* argument)
{
    Fixture_t*   fixture = g_shutdownRace.Fixture;
    uint32_t     index = (uint32_t)(uintptr_t)argument;
    TestSocket_t socket;
    uint32_t     key = index;
    oserr_t      status;

    for (;;) {
        CHECK(key < SHUTDOWN_KEYS);
        status = TryOpenKind(fixture, key % 4 < 2 ? NET_INET_SOCKET_DATAGRAM : NET_INET_SOCKET_STREAM, &socket, key);
        if (status != OS_EOK) {
            break;
        }
        atomic_fetch_add(&g_shutdownRace.Opened, 1);
        status = NetInetSocketClose(fixture->Modules.Inet, &socket.Ref);
        CHECK(status == OS_EOK || status == OS_ENOENT);
        while (atomic_load(&g_shutdownRace.Released[key]) == 0) {
            sched_yield();
        }
        FreePipes(&socket);
        key += SHUTDOWN_THREADS;
    }
    CHECK_STATUS(OS_ENOTCONNECTED, status);
    FreePipes(&socket);
    atomic_fetch_add(&g_shutdownRace.Finished, 1);
    return NULL;
}

// No socket is left behind, and each is released once, wherever the shutdown
// meets the open or the close.
static void
TestShutdownThreads(void)
{
    NetInetHooks_t hooks = { .Released = ShutdownReleased };
    pthread_t      threads[SHUTDOWN_THREADS];
    uint32_t       released;
    uint32_t       round;
    uint32_t       i;

    for (round = 0; round < SHUTDOWN_ROUNDS; round++) {
        memset(&g_shutdownRace, 0, sizeof(g_shutdownRace));
        g_shutdownRace.Fixture = Start();
        CHECK_OK(NetInetSetHooks(g_shutdownRace.Fixture->Modules.Inet, &hooks));
        for (i = 0; i < SHUTDOWN_THREADS; i++) {
            CHECK(pthread_create(&threads[i], NULL, ShutdownSocketMain, (void*)(uintptr_t)i) == 0);
        }
        // The shutdown starts a little later in every round.
        while (atomic_load(&g_shutdownRace.Opened) < 1 + round % 8) {
            NetCoreRunPass(g_shutdownRace.Fixture->Core);
        }
        while (atomic_load(&g_shutdownRace.Finished) != SHUTDOWN_THREADS) {
            (void)NetCoreShutdown(g_shutdownRace.Fixture->Core);
        }
        for (i = 0; i < SHUTDOWN_THREADS; i++) {
            CHECK(pthread_join(threads[i], NULL) == 0);
        }
        Stop(g_shutdownRace.Fixture);
        released = 0;
        for (i = 0; i < SHUTDOWN_KEYS; i++) {
            released += atomic_load(&g_shutdownRace.Released[i]);
        }
        CHECK(released == atomic_load(&g_shutdownRace.Opened));
    }
}

/**
 * Threads with stream sockets. The worker runs the passes and plays the peer.
 * Each socket thread opens, connects, uses and closes one socket after another.
 * A second thread reads while it writes, and both sleep on the pipes the way a
 * client does. The remote port of a connection says how the peer treats it.
 */

#define STREAM_THREADS 4
#define STREAM_KINDS   7
#define STREAM_ROUNDS  (3 * STREAM_KINDS)
#define STREAM_BYTES   3000
#define STREAM_SOCKETS (STREAM_THREADS * STREAM_ROUNDS)
#define STREAM_PEERS   16
// The bytes that the peer sends after the client shut both sides down.
#define STREAM_LATE_BYTES 300
// How long a thread may sleep on a pipe or wait for the stack, in seconds. A
// longer wait is a wake or a release that got lost.
#define STREAM_PATIENCE 60

enum StreamPort {
    // Sends every byte back. The client closes first.
    STREAM_PORT_ECHO = 7100,
    // Resets the connection once the reader and the writer sleep.
    STREAM_PORT_RESET,
    // Never answers.
    STREAM_PORT_SILENT,
    // Takes the bytes and sends nothing back.
    STREAM_PORT_SINK,
    // Sends every byte back and then closes first.
    STREAM_PORT_CLOSES,
    // Sends every byte back. The client shuts its send side down after the last
    // one and reads until the peer closes too.
    STREAM_PORT_HALF,
    // The client shuts both sides down from two threads while a third one sleeps
    // in a read. The peer sends some bytes before it closes too.
    STREAM_PORT_STOP
};

// One connection of the peer. The bytes to send back are in Echo, the first of
// them at the sequence number PEER_ISN + 1. EchoEnd is where they end, and
// Unacknowledged the oldest one the stack has not acknowledged.
typedef struct StreamPeer {
    bool     Used;
    Peer_t   Peer;
    uint32_t Unacknowledged;
    uint32_t Window;
    uint32_t EchoEnd;
    uint32_t Received;
    // The peer answers nothing until the clients of the socket sleep.
    bool     Held;
    bool     AckDue;
    bool     FinTaken;
    bool     FinSent;
    uint8_t  Echo[STREAM_BYTES];
} StreamPeer_t;

// The socket of one socket thread, shared with its reader and with the wake of
// the pipes. ErrorWord is the wait word of the thread that asks for the error
// when its pipe ends, and ErrorPipe that pipe. ErrorTaken says that it did.
typedef struct StreamClient {
    TestSocket_t             Socket;
    enum StreamPort          Port;
    _Atomic(_Atomic(int)*)   ErrorWord;
    _Atomic(streambuffer_t*) ErrorPipe;
    atomic_bool              ErrorTaken;
} StreamClient_t;

typedef struct StreamThreads {
    Fixture_t*     Fixture;
    atomic_bool    Stop;
    atomic_uint    Released[STREAM_SOCKETS];
    StreamClient_t Clients[STREAM_THREADS];
    uint32_t       Ticks;
    uint32_t       Resets;
    uint32_t       Sinks;
    StreamPeer_t   Peers[STREAM_PEERS];
} StreamThreads_t;

static StreamThreads_t g_streams;
// While set, a libds call may sleep. The other tests run on one thread, where a
// sleep would never end.
static atomic_bool     g_maySleep;
static atomic_uint     g_wakeCount;

extern oserr_t __real_dswait(OSFutexParameters_t* parameters, OSAsyncContext_t* context);
extern void    __real_dswake(OSFutexParameters_t* parameters);
extern oserr_t __wrap_dswait(OSFutexParameters_t* parameters, OSAsyncContext_t* context);
extern void    __wrap_dswake(OSFutexParameters_t* parameters);

static time_t
Seconds(void)
{
    struct timespec now;

    CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
    return now.tv_sec;
}

// Sleeps like the futex of the kernel: not at all when the word changed, and
// otherwise until a wake. A wake of another word ends the sleep as well, and
// libds then looks at the pipe and sleeps again. The change of the word alone
// ends no sleep, so a missing wake is seen.
oserr_t
__wrap_dswait(OSFutexParameters_t* parameters, OSAsyncContext_t* context)
{
    time_t   end = Seconds() + STREAM_PATIENCE;
    uint32_t wakes = atomic_load(&g_wakeCount);

    if (!atomic_load(&g_maySleep)) {
        return __real_dswait(parameters, context);
    }
    if (atomic_load(parameters->Futex0) != parameters->Expected0) {
        return OS_EOK;
    }
    while (atomic_load(&g_wakeCount) == wakes) {
        CHECK(Seconds() < end);
        sched_yield();
    }
    return OS_EOK;
}

// Counts the wake. When it tells a client of the end of its pipe, the worker
// waits here until that client asked for the error. So the client always looks
// at the moment where an error that is stored too late would be missing.
void
__wrap_dswake(OSFutexParameters_t* parameters)
{
    StreamClient_t* client;
    time_t          end;
    uint32_t        i;

    __real_dswake(parameters);
    atomic_fetch_add(&g_wakeCount, 1);
    if (!atomic_load(&g_maySleep)) {
        return;
    }
    for (i = 0; i < STREAM_THREADS; i++) {
        client = &g_streams.Clients[i];
        if (atomic_load(&client->ErrorWord) != parameters->Futex0 ||
            !streambuffer_has_option(atomic_load(&client->ErrorPipe), STREAMBUFFER_ENDED)) {
            continue;
        }
        end = Seconds() + STREAM_PATIENCE;
        while (!atomic_load(&client->ErrorTaken)) {
            CHECK(Seconds() < end);
            sched_yield();
        }
    }
}

static void
StreamNotify(void* context, uint64_t key, enum NetInetEvent event)
{
    CHECK(key < STREAM_SOCKETS);
}

static void
StreamReleased(void* context, uint64_t key)
{
    CHECK(key < STREAM_SOCKETS && atomic_fetch_add(&g_streams.Released[key], 1) == 0);
}

/**
 * The peer. Only the worker thread runs this.
 */

// Hands one segment of the peer to the stack and lets it run, so the receive
// buffer is free for the next one.
static void
StreamOffer(StreamPeer_t* peer, uint32_t sequence, uint8_t flags, const uint8_t* text, uint32_t length)
{
    uint8_t frame[MAX_FRAME];

    OfferOnly(g_streams.Fixture, frame, MakeSegment(frame, &peer->Peer, sequence, flags, text, length));
    NetCoreRunPass(g_streams.Fixture->Core);
}

static StreamPeer_t*
FindStreamPeer(uint16_t localPort, uint16_t remotePort)
{
    uint32_t i;

    for (i = 0; i < STREAM_PEERS; i++) {
        if (g_streams.Peers[i].Used && g_streams.Peers[i].Peer.LocalPort == localPort &&
            g_streams.Peers[i].Peer.RemotePort == remotePort) {
            return &g_streams.Peers[i];
        }
    }
    return NULL;
}

static void
AcceptStream(uint16_t localPort, uint16_t remotePort, uint32_t sequence)
{
    StreamPeer_t* peer = FindStreamPeer(localPort, remotePort);
    uint32_t      i;

    for (i = 0; peer == NULL && i < STREAM_PEERS; i++) {
        if (!g_streams.Peers[i].Used) {
            peer = &g_streams.Peers[i];
        }
    }
    CHECK(peer != NULL);
    memset(peer, 0, sizeof(*peer));
    peer->Used = true;
    peer->Peer = (Peer_t) {
        .LocalPort = localPort, .RemotePort = remotePort, .Next = PEER_ISN + 1, .Ack = sequence + 1
    };
    peer->Unacknowledged = peer->Peer.Next;
    peer->EchoEnd = peer->Peer.Next;
    peer->Held = remotePort != STREAM_PORT_SINK && remotePort != STREAM_PORT_STOP;
    StreamOffer(peer, PEER_ISN, SYN | ACK, NULL, 0);
}

// Takes the text of a segment that the peer did not have yet.
static void
TakeStreamText(StreamPeer_t* peer, uint32_t sequence, const uint8_t* text, uint32_t length)
{
    uint32_t known = peer->Peer.Ack - sequence;

    if (length == 0) {
        return;
    }
    peer->AckDue = true;
    if (known >= length) {
        return;
    }
    length -= known;
    CHECK(peer->Received + length <= STREAM_BYTES);
    if (peer->Peer.RemotePort != STREAM_PORT_SINK) {
        memcpy(&peer->Echo[peer->Received], &text[known], length);
        peer->EchoEnd += length;
    }
    peer->Received += length;
    peer->Peer.Ack += length;
}

// Reads one frame that the stack sent.
static void
TakeStreamFrame(const SentFrame_t* sent)
{
    const uint8_t* tcp = &sent->Bytes[ETHERNET_SIZE + IPV4_SIZE];
    uint32_t       header = (uint32_t)(tcp[12] >> 4) * 4;
    uint32_t       length;
    uint32_t       sequence = ReadBe32(&tcp[4]);
    uint16_t       localPort = ReadBe16(&tcp[0]);
    uint16_t       remotePort = ReadBe16(&tcp[2]);
    StreamPeer_t*  peer;

    if (ReadBe16(&sent->Bytes[12]) == 0x0806) {
        AnswerArp(g_streams.Fixture);
        return;
    }
    if (remotePort == STREAM_PORT_SILENT) {
        return;
    }
    if ((tcp[13] & SYN) != 0) {
        AcceptStream(localPort, remotePort, sequence);
        return;
    }
    peer = FindStreamPeer(localPort, remotePort);
    if (peer == NULL) {
        return;
    }
    if ((tcp[13] & RST) != 0) {
        // The clients read everything before they close, so the stack has no
        // other reason for a reset than bytes that came after the close.
        CHECK(remotePort == STREAM_PORT_STOP);
        peer->Used = false;
        return;
    }
    length = ReadBe16(&sent->Bytes[ETHERNET_SIZE + 2]) - IPV4_SIZE - header;
    peer->Unacknowledged = ReadBe32(&tcp[8]);
    peer->Window = ReadBe16(&tcp[14]);
    TakeStreamText(peer, sequence, &tcp[header], length);
    if ((tcp[13] & FIN) != 0) {
        peer->AckDue = true;
        if (!peer->FinTaken && sequence + length == peer->Peer.Ack) {
            peer->FinTaken = true;
            peer->Peer.Ack++;
            if (remotePort == STREAM_PORT_SINK) {
                // The close came right after the write, and no byte was lost.
                CHECK(peer->Received == 500);
                g_streams.Sinks++;
            } else if (remotePort == STREAM_PORT_HALF) {
                CHECK(peer->Received == STREAM_BYTES);
            } else if (remotePort == STREAM_PORT_STOP) {
                FillPayload(peer->Echo, STREAM_LATE_BYTES, 0);
                peer->EchoEnd += STREAM_LATE_BYTES;
            }
        }
    }
}

// Tells if a client sleeps on each pipe of the socket of a connection.
static bool
ClientsSleep(const StreamPeer_t* peer)
{
    NetInet_t*       inet = g_streams.Fixture->Modules.Inet;
    NetInetRecord_t* record;
    uint32_t         i;

    for (i = 0; i < TEST_SOCKETS; i++) {
        record = &inet->Records[i];
        if (atomic_load(&record->State) == NET_INET_RECORD_OPEN &&
            (uint16_t)atomic_load(&record->PublishedLocal) == peer->Peer.LocalPort &&
            (uint16_t)atomic_load(&record->PublishedPeer) == peer->Peer.RemotePort) {
            return (atomic_load(&record->Send.Stream->producer_wait_word) & 1) != 0 &&
                   (atomic_load(&record->Receive.Stream->consumer_wait_word) & 1) != 0;
        }
    }
    return false;
}

// Sends the next segment that is due on a connection, if there is one.
static void
RunStreamPeer(StreamPeer_t* peer)
{
    uint32_t inFlight = peer->Peer.Next - peer->Unacknowledged;
    uint32_t length = peer->EchoEnd - peer->Peer.Next;
    uint32_t sequence = peer->Peer.Next;

    if (peer->Received == 0 && !peer->FinTaken) {
        return;
    }
    if (peer->Held) {
        if (!ClientsSleep(peer)) {
            return;
        }
        peer->Held = false;
        if (peer->Peer.RemotePort == STREAM_PORT_RESET) {
            g_streams.Resets++;
            peer->Used = false;
            StreamOffer(peer, sequence, RST, NULL, 0);
            return;
        }
    }

    if (!peer->FinSent && length != 0) {
        if (inFlight < peer->Window) {
            length = length > 300 ? 300 : length;
            length = length > peer->Window - inFlight ? peer->Window - inFlight : length;
            peer->AckDue = false;
            peer->Peer.Next += length;
            StreamOffer(peer, sequence, ACK, &peer->Echo[sequence - (PEER_ISN + 1)], length);
            return;
        }
        // The window is closed. The answer to an old sequence number carries the
        // room that the reader made meanwhile.
        if (g_streams.Ticks % 16 == 0) {
            StreamOffer(peer, sequence - 1, ACK, NULL, 0);
            return;
        }
    }
    if (!peer->FinSent && length == 0 && inFlight == 0 &&
        (peer->FinTaken || (peer->Peer.RemotePort == STREAM_PORT_CLOSES && peer->Received == STREAM_BYTES))) {
        peer->FinSent = true;
        peer->AckDue = false;
        peer->Peer.Next++;
        peer->EchoEnd++;
        StreamOffer(peer, sequence, FIN | ACK, NULL, 0);
        return;
    }
    if (peer->AckDue) {
        peer->AckDue = false;
        StreamOffer(peer, sequence, ACK, NULL, 0);
        return;
    }
    if (peer->FinSent && peer->FinTaken && inFlight == 0) {
        peer->Used = false;
    }
}

static void*
StreamWorkerMain(void* argument)
{
    Fixture_t*  fixture = g_streams.Fixture;
    SentFrame_t sent;
    uint32_t    i;

    while (!atomic_load(&g_streams.Stop)) {
        NetCoreRunPass(fixture->Core);
        while (fixture->SentCount != 0) {
            sent = fixture->Sent[0];
            fixture->SentCount--;
            memmove(&fixture->Sent[0], &fixture->Sent[1], fixture->SentCount * sizeof(SentFrame_t));
            NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, sent.Cookie, OS_EOK);
            TakeStreamFrame(&sent);
        }
        for (i = 0; i < STREAM_PEERS; i++) {
            if (g_streams.Peers[i].Used) {
                RunStreamPeer(&g_streams.Peers[i]);
            }
        }
        g_streams.Ticks++;
        fixture->Now += MILLISECOND / 10;
        sched_yield();
    }
    return NULL;
}

/**
 * The clients.
 */

// Asks for the error of a pipe that ended and lets the worker go on.
static void
TakeEndError(StreamClient_t* client)
{
    oserr_t expected = client->Port == STREAM_PORT_RESET ? OS_ECONNRESET : OS_EOK;

    CHECK(TakeError(g_streams.Fixture, &client->Socket) == expected);
    atomic_store(&client->ErrorTaken, true);
}

// Reads until every byte came back or the pipe ended, and sleeps in between.
static void*
StreamReaderMain(void* argument)
{
    StreamClient_t*           client = argument;
    streambuffer_t*           pipe = client->Socket.Receive;
    streambuffer_rw_options_t options = { .flags = STREAMBUFFER_ALLOW_PARTIAL };
    uint8_t                   bytes[400];
    uint8_t                   expected[400];
    uint32_t                  total = 0;
    uint32_t                  length;
    size_t                    room;

    while (client->Port != STREAM_PORT_ECHO || total < STREAM_BYTES) {
        length = (uint32_t)streambuffer_stream_in(pipe, bytes, sizeof(bytes), &options);
        if (length == 0) {
            CHECK(IsEnded(pipe));
            break;
        }
        FillPayload(expected, length, (uint8_t)total);
        CHECK(memcmp(bytes, expected, length) == 0);
        total += length;
        // Credit is given when the read took the room over half of the pipe.
        room = FreeBytes(pipe);
        if (room >= PIPE_CAPACITY / 2 && room - length < PIPE_CAPACITY / 2) {
            CHECK_OK(NetInetSocketReceiveCredit(g_streams.Fixture->Modules.Inet, &client->Socket.Ref));
        }
    }
    if (client->Port == STREAM_PORT_STOP) {
        // The two shutdowns run in any order, so late bytes may still arrive.
        CHECK(total <= STREAM_LATE_BYTES);
    } else {
        CHECK(total == (client->Port == STREAM_PORT_RESET ? 0 : STREAM_BYTES));
    }
    if (atomic_load(&client->ErrorPipe) == pipe) {
        TakeEndError(client);
    }
    return NULL;
}

// Writes all bytes and sleeps while the pipe is full. Stops when it ended.
static void
WriteStream(StreamClient_t* client)
{
    streambuffer_t* pipe = client->Socket.Send;
    uint8_t         bytes[250];
    uint32_t        total;

    for (total = 0; total < STREAM_BYTES; total += sizeof(bytes)) {
        FillPayload(bytes, sizeof(bytes), (uint8_t)total);
        if (streambuffer_stream_out(pipe, bytes, sizeof(bytes), NULL) != sizeof(bytes)) {
            CHECK(IsEnded(pipe) && client->Port == STREAM_PORT_RESET);
            break;
        }
        SendReady(g_streams.Fixture, &client->Socket);
    }
    CHECK((total == STREAM_BYTES) == (client->Port != STREAM_PORT_RESET));
    if (atomic_load(&client->ErrorPipe) == pipe) {
        TakeEndError(client);
    }
}

static void*
StreamStopSendMain(void* argument)
{
    StreamClient_t* client = argument;

    CHECK_OK(NetInetSocketShutdown(g_streams.Fixture->Modules.Inet, &client->Socket.Ref, NET_INET_SHUTDOWN_SEND));
    return NULL;
}

// Shuts both sides down from two threads at once, as soon as the reader sleeps.
static void
StopStream(StreamClient_t* client)
{
    pthread_t thread;
    time_t    end = Seconds() + STREAM_PATIENCE;

    while ((atomic_load(&client->Socket.Receive->consumer_wait_word) & 1) == 0) {
        CHECK(Seconds() < end);
        sched_yield();
    }
    CHECK(pthread_create(&thread, NULL, StreamStopSendMain, client) == 0);
    CHECK_OK(NetInetSocketShutdown(g_streams.Fixture->Modules.Inet, &client->Socket.Ref,
                                   NET_INET_SHUTDOWN_RECEIVE));
    CHECK(pthread_join(thread, NULL) == 0);
}

// Reads and writes with two threads at once.
static void
UseStream(StreamClient_t* client, uint32_t round)
{
    TestSocket_t* socket = &client->Socket;
    pthread_t     reader;

    // The writer asks for the error of every second reset, and the reader for
    // all others. An echo that the client closes first never ends a pipe.
    atomic_store(&client->ErrorTaken, false);
    if (client->Port == STREAM_PORT_RESET && (round / STREAM_KINDS) % 2 == 1) {
        atomic_store(&client->ErrorPipe, socket->Send);
        atomic_store(&client->ErrorWord, &socket->Send->producer_wait_word);
    } else if (client->Port != STREAM_PORT_ECHO) {
        atomic_store(&client->ErrorPipe, socket->Receive);
        atomic_store(&client->ErrorWord, &socket->Receive->consumer_wait_word);
    }
    CHECK(pthread_create(&reader, NULL, StreamReaderMain, client) == 0);
    if (client->Port == STREAM_PORT_STOP) {
        StopStream(client);
    } else {
        WriteStream(client);
    }
    if (client->Port == STREAM_PORT_HALF) {
        CHECK_OK(NetInetSocketShutdown(g_streams.Fixture->Modules.Inet, &socket->Ref, NET_INET_SHUTDOWN_SEND));
    }
    CHECK(pthread_join(reader, NULL) == 0);
}

static void*
StreamSocketMain(void* argument)
{
    static const enum StreamPort ports[STREAM_KINDS] = {
        STREAM_PORT_ECHO, STREAM_PORT_RESET, STREAM_PORT_SILENT, STREAM_PORT_SINK, STREAM_PORT_CLOSES,
        STREAM_PORT_HALF, STREAM_PORT_STOP
    };
    Fixture_t*      fixture = g_streams.Fixture;
    uint32_t        index = (uint32_t)(uintptr_t)argument;
    StreamClient_t* client = &g_streams.Clients[index];
    TestSocket_t*   socket = &client->Socket;
    uint32_t        round;
    uint32_t        i;
    uint64_t        id;
    oserr_t         status;
    time_t          end;

    for (round = 0; round < STREAM_ROUNDS; round++) {
        client->Port = ports[(round + index) % STREAM_KINDS];
        CHECK_OK(TryOpenKind(fixture, NET_INET_SOCKET_STREAM, socket, index * STREAM_ROUNDS + round));
        CHECK_OK(Connect(fixture, socket, round, g_peerAddress, (uint16_t)client->Port));
        end = Seconds() + STREAM_PATIENCE;
        if (client->Port == STREAM_PORT_SILENT) {
            // The close finds the connect queued, running or pending.
            for (i = 0; i < round * 8; i++) {
                sched_yield();
            }
        } else {
            while (NetInetSocketTakeResult(fixture->Modules.Inet, &socket->Ref, &id, &status) != OS_EOK) {
                CHECK(Seconds() < end);
                sched_yield();
            }
            CHECK(id == round);
            CHECK_OK(status);
            if (client->Port == STREAM_PORT_SINK) {
                CHECK(ClientWrite(socket, 500, 0) == 500);
                SendReady(fixture, socket);
            } else {
                UseStream(client, round);
            }
        }

        // As the socket manager does it: the pipes stay until Released came.
        CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &socket->Ref));
        while (atomic_load(&g_streams.Released[socket->Key]) == 0) {
            CHECK(Seconds() < end + STREAM_PATIENCE);
            sched_yield();
        }
        atomic_store(&client->ErrorWord, NULL);
        atomic_store(&client->ErrorPipe, NULL);
        FreePipes(socket);
    }
    return NULL;
}

static void
TestStreamThreads(void)
{
    NetInetHooks_t hooks = { .Notify = StreamNotify, .Released = StreamReleased };
    pthread_t      worker;
    pthread_t      threads[STREAM_THREADS];
    uint32_t       i;

    memset(&g_streams, 0, sizeof(g_streams));
    // The ports of finished connections are needed again soon.
    g_timeWait = MILLISECOND;
    g_streams.Fixture = Start();
    LearnPeer(g_streams.Fixture);
    CHECK_OK(NetInetSetHooks(g_streams.Fixture->Modules.Inet, &hooks));
    atomic_store(&g_maySleep, true);
    CHECK(pthread_create(&worker, NULL, StreamWorkerMain, NULL) == 0);
    for (i = 0; i < STREAM_THREADS; i++) {
        CHECK(pthread_create(&threads[i], NULL, StreamSocketMain, (void*)(uintptr_t)i) == 0);
    }
    for (i = 0; i < STREAM_THREADS; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    atomic_store(&g_streams.Stop, true);
    CHECK(pthread_join(worker, NULL) == 0);
    atomic_store(&g_maySleep, false);

    for (i = 0; i < STREAM_SOCKETS; i++) {
        CHECK(atomic_load(&g_streams.Released[i]) == 1);
    }
    CHECK(g_streams.Resets == STREAM_SOCKETS / STREAM_KINDS && g_streams.Sinks == STREAM_SOCKETS / STREAM_KINDS);
    CHECK(InetStats(g_streams.Fixture).StreamAborted == g_streams.Resets);
    CHECK(InetStats(g_streams.Fixture).BrokenPipes == 0 && InetStats(g_streams.Fixture).StreamClosedWithReset == 0);
    Stop(g_streams.Fixture);
    g_timeWait = 60 * SECOND;
}

/**
 * Threads with incoming connections. Each manager thread opens listeners, takes
 * connections, opens or refuses them and closes listeners with connections
 * still on the way. There are two, so one looks for its connections while the
 * worker takes back those of the other. The worker runs the passes and plays
 * peers that connect without end.
 */

#define ACCEPT_MANAGERS 2
#define ACCEPT_ROUNDS   15
#define ACCEPT_TAKES    4
// Two peers for each manager. The number of a peer says whose it is.
#define ACCEPT_PEERS    (2 * ACCEPT_MANAGERS)
// The keys of a round: the listener, the connections and the late one.
#define ACCEPT_KEYS     (2 + ACCEPT_TAKES)
#define ACCEPT_SOCKETS  (ACCEPT_MANAGERS * ACCEPT_ROUNDS * ACCEPT_KEYS)
// The worker ticks after which a peer sends its last segment again.
#define ACCEPT_RETRY    64

// What the socket manager does with a connection it took.
enum AcceptUse {
    ACCEPT_REFUSE = 0,
    // Open it and close it after the handshake.
    ACCEPT_FINISH,
    // Open it and close it at once, so the worker finds the close at any point
    // of the handshake.
    ACCEPT_ABANDON,
    // Keep it until the listener is gone, then open it.
    ACCEPT_LATE,
    ACCEPT_USES
};

// One peer. It has one connection at a time, each from a port of its own.
typedef struct AcceptPeer {
    Peer_t   Peer;
    // The segment the peer waits for an answer to, and when it was sent.
    uint8_t  Flags;
    uint32_t Sequence;
    uint32_t SentAt;
    bool     Done;
} AcceptPeer_t;

typedef struct AcceptThreads {
    Fixture_t*   Fixture;
    atomic_bool  Stop;
    // The port of the listener that each manager has now.
    atomic_uint  Ports[ACCEPT_MANAGERS];
    atomic_uint  Released[ACCEPT_SOCKETS];
    atomic_uint  Acceptable[ACCEPT_SOCKETS];
    uint32_t     Ticks;
    uint16_t     NextPort;
    AcceptPeer_t Peers[ACCEPT_PEERS];
} AcceptThreads_t;

static AcceptThreads_t g_accepts;

static void
AcceptNotify(void* context, uint64_t key, enum NetInetEvent event)
{
    CHECK(key < ACCEPT_SOCKETS);
    if (event == NET_INET_EVENT_ACCEPTABLE) {
        CHECK(atomic_fetch_add(&g_accepts.Acceptable[key], 1) == 0);
    }
}

static void
AcceptReleased(void* context, uint64_t key)
{
    CHECK(key < ACCEPT_SOCKETS && atomic_fetch_add(&g_accepts.Released[key], 1) == 0);
}

static void
AcceptPeerSend(AcceptPeer_t* peer, uint32_t sequence, uint8_t flags)
{
    uint8_t frame[MAX_FRAME];

    peer->Flags = flags;
    peer->Sequence = sequence;
    peer->SentAt = g_accepts.Ticks;
    OfferOnly(g_accepts.Fixture, frame, MakeSegment(frame, &peer->Peer, sequence, flags, NULL, 0));
    NetCoreRunPass(g_accepts.Fixture->Core);
}

static void
AcceptPeerConnect(AcceptPeer_t* peer, uint16_t port)
{
    memset(peer, 0, sizeof(*peer));
    peer->Peer = (Peer_t) {
        .LocalPort = port, .RemotePort = g_accepts.NextPort++,
        .Next = PEER_ISN + 1
    };
    AcceptPeerSend(peer, PEER_ISN, SYN);
}

// Answers one frame that the stack sent.
static void
TakeAcceptFrame(const SentFrame_t* sent)
{
    const uint8_t* tcp = &sent->Bytes[ETHERNET_SIZE + IPV4_SIZE];
    AcceptPeer_t*  peer = NULL;
    uint32_t       i;

    if (ReadBe16(&sent->Bytes[12]) == 0x0806) {
        AnswerArp(g_accepts.Fixture);
        return;
    }
    for (i = 0; i < ACCEPT_PEERS; i++) {
        if (g_accepts.Peers[i].Peer.RemotePort == ReadBe16(&tcp[2])) {
            peer = &g_accepts.Peers[i];
        }
    }
    if (peer == NULL) {
        return;
    }
    if ((tcp[13] & RST) != 0) {
        peer->Done = true;
    } else if ((tcp[13] & SYN) != 0) {
        peer->Peer.Ack = ReadBe32(&tcp[4]) + 1;
        AcceptPeerSend(peer, peer->Peer.Next, ACK);
    } else if ((tcp[13] & FIN) != 0) {
        peer->Peer.Ack = ReadBe32(&tcp[4]) + 1;
        AcceptPeerSend(peer, peer->Peer.Next, FIN | ACK);
    } else if (peer->Flags == (FIN | ACK) && ReadBe32(&tcp[8]) == peer->Peer.Next + 1) {
        peer->Done = true;
    }
}

static void*
AcceptWorkerMain(void* argument)
{
    Fixture_t*    fixture = g_accepts.Fixture;
    AcceptPeer_t* peer;
    SentFrame_t   sent;
    uint16_t      port;
    uint32_t      i;

    while (!atomic_load(&g_accepts.Stop)) {
        NetCoreRunPass(fixture->Core);
        while (fixture->SentCount != 0) {
            sent = fixture->Sent[0];
            fixture->SentCount--;
            memmove(&fixture->Sent[0], &fixture->Sent[1], fixture->SentCount * sizeof(SentFrame_t));
            NetTestOnTransmitted(NetCoreGetBridge(fixture->Core), DEVICE, PORT, INSTANCE, sent.Cookie, OS_EOK);
            TakeAcceptFrame(&sent);
        }
        for (i = 0; i < ACCEPT_PEERS; i++) {
            peer = &g_accepts.Peers[i];
            port = (uint16_t)atomic_load(&g_accepts.Ports[i % ACCEPT_MANAGERS]);
            if (port == 0) {
                continue;
            }
            // A SYN that found no listener or no room is sent again. When the
            // listener has changed, the peer starts over with the new one.
            if (peer->Peer.RemotePort == 0 || peer->Done ||
                (peer->Flags == SYN && peer->Peer.LocalPort != port)) {
                AcceptPeerConnect(peer, port);
            } else if (peer->Flags != ACK && g_accepts.Ticks - peer->SentAt > ACCEPT_RETRY) {
                AcceptPeerSend(peer, peer->Sequence, peer->Flags);
            }
        }
        g_accepts.Ticks++;
        // Slow enough that no connection expires while a thread is not run.
        fixture->Now += MILLISECOND / 100;
        sched_yield();
    }
    return NULL;
}

// Waits for the result of a socket and returns its status.
static oserr_t
AwaitResult(const TestSocket_t* socket, uint64_t requestId)
{
    time_t   end = Seconds() + STREAM_PATIENCE;
    uint64_t id;
    oserr_t  status;

    while (NetInetSocketTakeResult(g_accepts.Fixture->Modules.Inet, &socket->Ref, &id, &status) != OS_EOK) {
        CHECK(Seconds() < end);
        sched_yield();
    }
    CHECK(id == requestId);
    return status;
}

static void
CloseAndAwait(TestSocket_t* socket)
{
    time_t end = Seconds() + STREAM_PATIENCE;

    CHECK_OK(NetInetSocketClose(g_accepts.Fixture->Modules.Inet, &socket->Ref));
    while (atomic_load(&g_accepts.Released[socket->Key]) == 0) {
        CHECK(Seconds() < end);
        sched_yield();
    }
    FreePipes(socket);
}

static void
AwaitIncoming(const TestSocket_t* listener, NetInetSocketRef_t* refOut)
{
    time_t end = Seconds() + STREAM_PATIENCE;

    while (NextIncoming(g_accepts.Fixture, listener, refOut) != OS_EOK) {
        CHECK(Seconds() < end);
        sched_yield();
    }
}

// Opens a listener. Connections of the other manager can use up the records of
// the layer and of TCP for a moment, so both steps are tried again.
static void
OpenAcceptListener(TestSocket_t* listener, uint64_t key, uint16_t port)
{
    Fixture_t* fixture = g_accepts.Fixture;
    time_t     end = Seconds() + STREAM_PATIENCE;
    oserr_t    status;

    while ((status = TryOpenKind(fixture, NET_INET_SOCKET_STREAM, listener, key)) == OS_EBUSY) {
        CHECK(Seconds() < end);
        FreePipes(listener);
        sched_yield();
    }
    CHECK(status == OS_EOK);
    do {
        CHECK(Seconds() < end);
        CHECK_OK(Bind(fixture, listener, 1, (uint8_t[4]) { 0 }, port));
        status = AwaitResult(listener, 1);
    } while (status == OS_EBUSY);
    CHECK(status == OS_EOK);
    CHECK_OK(Listen(fixture, listener, 2, ACCEPT_PEERS));
    CHECK(AwaitResult(listener, 2) == OS_EOK);
}

static void*
AcceptManagerMain(void* argument)
{
    Fixture_t*         fixture = g_accepts.Fixture;
    uint32_t           index = (uint32_t)(uintptr_t)argument;
    uint16_t           port;
    TestSocket_t       listener;
    TestSocket_t       socket;
    NetInetSocketRef_t ref;
    NetInetSocketRef_t late;
    uint32_t           round;
    uint32_t           i;
    uint64_t           key;

    for (round = 0; round < ACCEPT_ROUNDS; round++) {
        key = (index * ACCEPT_ROUNDS + round) * ACCEPT_KEYS;
        port = (uint16_t)(LISTEN_PORT + index * ACCEPT_ROUNDS + round);
        OpenAcceptListener(&listener, key, port);
        atomic_store(&g_accepts.Ports[index], port);

        for (i = 0; i < ACCEPT_TAKES; i++) {
            AwaitIncoming(&listener, &ref);
            key++;
            switch ((round + i) % ACCEPT_USES) {
                case ACCEPT_REFUSE:
                    CHECK_OK(NetInetSocketRefuseIncoming(fixture->Modules.Inet, &ref));
                    CHECK_STATUS(OS_ENOENT, NetInetSocketRefuseIncoming(fixture->Modules.Inet, &ref));
                    break;
                case ACCEPT_FINISH:
                    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, key));
                    CHECK(AwaitResult(&socket, 0) == OS_EOK);
                    CHECK(atomic_load(&g_accepts.Released[key]) == 0);
                    CloseAndAwait(&socket);
                    break;
                case ACCEPT_ABANDON:
                    CHECK_OK(TryOpenIncoming(fixture, &ref, &socket, key));
                    CloseAndAwait(&socket);
                    break;
                default:
                    late = ref;
                    break;
            }
        }

        // Peers go on connecting while the listener closes.
        CloseAndAwait(&listener);
        CHECK_OK(TryOpenIncoming(fixture, &late, &socket, key + 1));
        CHECK(AwaitResult(&socket, 0) == OS_ENOENT);
        CHECK(IsEnded(socket.Send) && IsEnded(socket.Receive));
        CloseAndAwait(&socket);
    }
    return NULL;
}

static void
TestIncomingThreads(void)
{
    NetInetHooks_t hooks = { .Notify = AcceptNotify, .Released = AcceptReleased };
    pthread_t      worker;
    pthread_t      managers[ACCEPT_MANAGERS];
    uint32_t       i;

    memset(&g_accepts, 0, sizeof(g_accepts));
    g_accepts.NextPort = 20000;
    g_timeWait = MILLISECOND;
    g_accepts.Fixture = Start();
    LearnPeer(g_accepts.Fixture);
    CHECK_OK(NetInetSetHooks(g_accepts.Fixture->Modules.Inet, &hooks));
    CHECK(pthread_create(&worker, NULL, AcceptWorkerMain, NULL) == 0);
    for (i = 0; i < ACCEPT_MANAGERS; i++) {
        CHECK(pthread_create(&managers[i], NULL, AcceptManagerMain, (void*)(uintptr_t)i) == 0);
    }
    for (i = 0; i < ACCEPT_MANAGERS; i++) {
        CHECK(pthread_join(managers[i], NULL) == 0);
    }
    atomic_store(&g_accepts.Stop, true);
    CHECK(pthread_join(worker, NULL) == 0);

    // No record is lost, whatever the worker and the managers met on it. A refusal
    // may still wait for its work item.
    Drain(g_accepts.Fixture);
    CHECK(InetStats(g_accepts.Fixture).Sockets == 0);
    CHECK(InetStats(g_accepts.Fixture).StreamIncoming >= ACCEPT_MANAGERS * ACCEPT_ROUNDS * ACCEPT_TAKES);
    Stop(g_accepts.Fixture);
    g_timeWait = 60 * SECOND;
}

/**
 * Two calls that meet on one connection. Two threads start at the same moment,
 * and the thread of the test is the worker meanwhile. Every round is over before
 * the next one starts.
 */

// The calls overlap for a few instructions only. ThreadSanitizer makes them
// slower, so fewer rounds are enough with it.
#if __has_feature(thread_sanitizer)
#define RACE_ROUNDS 1000
#else
#define RACE_ROUNDS 4000
#endif

enum RaceCall {
    RACE_OPEN = 0,
    RACE_REFUSE,
    // Takes a connection of the listener.
    RACE_NEXT,
    // Closes the listener, or another socket in its place. The rule of inet.h that
    // no call may meet a close is broken on purpose here. The records must survive
    // it.
    RACE_CLOSE
};

typedef struct RaceThread {
    enum RaceCall      Call;
    TestSocket_t       Socket;
    NetInetSocketRef_t Ref;
    oserr_t            Status;
} RaceThread_t;

typedef struct Race {
    Fixture_t*   Fixture;
    TestSocket_t Listener;
    // The number of the round that the threads may run, the threads that reached
    // it, and those that are done with it.
    atomic_uint  Round;
    atomic_uint  Ready;
    atomic_uint  Done;
    RaceThread_t Threads[2];
} Race_t;

static Race_t g_race;

static void*
RaceMain(void* argument)
{
    RaceThread_t* thread = argument;
    NetInet_t*    inet = g_race.Fixture->Modules.Inet;
    NetInetPipe_t send;
    NetInetPipe_t receive;
    uint32_t      round;
    uint32_t      delay;
    uint32_t      i;

    for (round = 1; round <= RACE_ROUNDS; round++) {
        // Both threads must run before one of them goes on, so the calls start
        // together. The yields are for a machine with fewer free cores than
        // threads.
        while (atomic_load(&g_race.Round) != round) {
            sched_yield();
        }
        atomic_fetch_add(&g_race.Ready, 1);
        for (i = 0; atomic_load(&g_race.Ready) != 2; i++) {
            if (i > 2000) {
                sched_yield();
            }
        }
        // The thread that came last goes on first, and a close reaches the record
        // later than the other call does. So each thread waits a little, and
        // differently in every round, until the two meet in some of them.
        delay = thread->Call == RACE_NEXT ? (round * 37) % 1500 : (round * (thread == g_race.Threads ? 3 : 7)) % 61;
        for (i = 0; i < delay; i++) {
            (void)atomic_load(&g_race.Round);
        }
        switch (thread->Call) {
            case RACE_OPEN:
                send = (NetInetPipe_t) { .Stream = thread->Socket.Send, .Capacity = PIPE_CAPACITY };
                receive = (NetInetPipe_t) { .Stream = thread->Socket.Receive, .Capacity = PIPE_CAPACITY };
                thread->Status = NetInetSocketOpenIncoming(inet, &thread->Ref, thread->Socket.Key, &send, &receive);
                break;
            case RACE_REFUSE:
                thread->Status = NetInetSocketRefuseIncoming(inet, &thread->Ref);
                break;
            case RACE_NEXT:
                thread->Status = NetInetSocketNextIncoming(inet, &g_race.Listener.Ref, &thread->Ref);
                break;
            default:
                thread->Status = NetInetSocketClose(inet, &g_race.Listener.Ref);
                break;
        }
        atomic_fetch_add(&g_race.Done, 1);
    }
    return NULL;
}

// Runs one round with the two calls. The thread of the test runs passes until
// both threads are done, and then until nothing is left to do.
static void
RunRace(uint32_t round, enum RaceCall first, enum RaceCall second)
{
    uint32_t i;

    g_race.Threads[0].Call = first;
    g_race.Threads[1].Call = second;
    for (i = 0; i < 2; i++) {
        if (g_race.Threads[i].Call == RACE_OPEN) {
            g_race.Threads[i].Socket.Send = NewPipe(STREAMBUFFER_MULTIPLE_WRITERS);
            g_race.Threads[i].Socket.Receive = NewPipe(STREAMBUFFER_MULTIPLE_READERS);
            g_race.Threads[i].Socket.Key = 100 + i;
        }
    }
    atomic_store(&g_race.Ready, 0);
    atomic_store(&g_race.Done, 0);
    atomic_store(&g_race.Round, round);
    while (atomic_load(&g_race.Done) != 2) {
        NetCoreRunPass(g_race.Fixture->Core);
    }
    Drain(g_race.Fixture);
}

// Two calls got the same offered connection. One of them gets it, and the other
// finds nothing.
static void
CheckOfferRace(uint32_t round, enum RaceCall first, enum RaceCall second)
{
    Fixture_t*    fixture = g_race.Fixture;
    RaceThread_t* thread;
    Peer_t        peer;
    uint32_t      winners = 0;
    uint32_t      i;

    PeerConnects(fixture, &peer, LISTEN_PORT, 7001);
    CHECK_OK(NextIncoming(fixture, &g_race.Listener, &g_race.Threads[0].Ref));
    g_race.Threads[1].Ref = g_race.Threads[0].Ref;
    RunRace(round, first, second);

    for (i = 0; i < 2; i++) {
        thread = &g_race.Threads[i];
        CHECK(thread->Status == OS_EOK || thread->Status == OS_ENOENT);
        winners += thread->Status == OS_EOK ? 1 : 0;
        if (thread->Call != RACE_OPEN) {
            continue;
        }
        if (thread->Status == OS_EOK) {
            // The peer gives up, so the socket can be closed at once.
            thread->Socket.Ref = thread->Ref;
            PeerSend(fixture, &peer, RST, 0, 0);
            CHECK(Result(fixture, &thread->Socket, 0) == OS_ECONNRESET);
            CloseSocket(fixture, &thread->Socket);
        } else {
            FreePipes(&thread->Socket);
        }
    }
    CHECK(winners == 1);
    CHECK(InetStats(fixture).Sockets == 1 && TcpStats(fixture).Sockets == 1);
}

// A listener closes while a connection of it is taken. The connection goes with
// the listener, or the caller has it and gives it back.
static void
CheckCloseRace(uint32_t round)
{
    Fixture_t*    fixture = g_race.Fixture;
    RaceThread_t* next = &g_race.Threads[0];
    TestSocket_t  other = g_race.Listener;
    Peer_t        peer;

    OpenListener(fixture, &g_race.Listener, 2, LISTEN_PORT + 1, 4);
    PeerConnects(fixture, &peer, LISTEN_PORT + 1, 7001);
    RunRace(round, RACE_NEXT, RACE_CLOSE);
    CHECK_OK(g_race.Threads[1].Status);
    CHECK(fixture->ReleasedCount == 1 && fixture->Released[0] == 2);
    if (next->Status == OS_EOK) {
        CHECK(StateOf(fixture, next->Ref.Slot) == NET_INET_RECORD_OFFERED);
        CHECK_OK(NetInetSocketRefuseIncoming(fixture->Modules.Inet, &next->Ref));
        Drain(fixture);
    } else {
        CHECK(next->Status == OS_ENOENT);
    }
    FreePipes(&g_race.Listener);
    g_race.Listener = other;
    CHECK(InetStats(fixture).Sockets == 1 && TcpStats(fixture).Sockets == 1);
}

// Two threads close one socket. One of them gets it, and it is released once.
static void
CheckTwoCloses(uint32_t round)
{
    Fixture_t*   fixture = g_race.Fixture;
    TestSocket_t other = g_race.Listener;
    uint32_t     winners = 0;
    uint32_t     i;

    CHECK_OK(TryOpenKind(fixture, round % 16 < 8 ? NET_INET_SOCKET_DATAGRAM : NET_INET_SOCKET_STREAM,
                         &g_race.Listener, 3));
    RunRace(round, RACE_CLOSE, RACE_CLOSE);
    for (i = 0; i < 2; i++) {
        CHECK(g_race.Threads[i].Status == OS_EOK || g_race.Threads[i].Status == OS_ENOENT);
        winners += g_race.Threads[i].Status == OS_EOK ? 1 : 0;
    }
    CHECK(winners == 1 && fixture->ReleasedCount == 1 && fixture->Released[0] == 3);
    FreePipes(&g_race.Listener);
    g_race.Listener = other;
    CHECK(InetStats(fixture).Sockets == 1 && TcpStats(fixture).Sockets == 1);
}

static void
TestIncomingRaces(void)
{
    pthread_t threads[2];
    uint32_t  round;
    uint32_t  i;

    memset(&g_race, 0, sizeof(g_race));
    g_race.Fixture = Start();
    LearnPeer(g_race.Fixture);
    OpenListener(g_race.Fixture, &g_race.Listener, 1, LISTEN_PORT, 4);
    for (i = 0; i < 2; i++) {
        CHECK(pthread_create(&threads[i], NULL, RaceMain, &g_race.Threads[i]) == 0);
    }
    for (round = 1; round <= RACE_ROUNDS; round++) {
        // Two refusals are the calls that meet most closely, so they get most of
        // the rounds.
        switch (round % 8) {
            case 0:
                CheckOfferRace(round, RACE_OPEN, RACE_OPEN);
                break;
            case 1:
                CheckOfferRace(round, RACE_OPEN, RACE_REFUSE);
                break;
            case 2:
                CheckCloseRace(round);
                break;
            case 3:
                CheckTwoCloses(round);
                break;
            default:
                CheckOfferRace(round, RACE_REFUSE, RACE_REFUSE);
                break;
        }
        ClearSent(g_race.Fixture);
        g_race.Fixture->EventCount = 0;
        g_race.Fixture->ReleasedCount = 0;
    }
    for (i = 0; i < 2; i++) {
        CHECK(pthread_join(threads[i], NULL) == 0);
    }
    CloseStream(g_race.Fixture, &g_race.Listener);
    Stop(g_race.Fixture);
}

int
main(void)
{
    TestAddChecks();
    TestProtocolsAddInet();
    TestOpenAndClose();
    TestBind();
    TestConnectAndSend();
    TestSendTo();
    TestBroadcastOption();
    TestSendWaitsForNeighbor();
    TestSendMalformed();
    TestRefusedSendPublishesBinding();
    TestSendLimitsAndTurns();
    TestSendWithoutRoom();
    TestSendWithoutRoomOrWait();
    TestSendWaitsForClosedSocket();
    TestSendWaitsForForeignSocket();
    TestSilentHosts();
    TestSendWaitsOverLinkLoss();
    TestResultOfClosedSocket();
    TestSendQueueFull();
    TestSendFailsLater();
    TestReceive();
    TestReceiveCopyFailure();
    TestNotifyOncePerSocket();
    TestNotifyAtPassEnd();
    TestBrokenPipe();
    TestClose();
    TestCloseWithWork();
    TestRequestWithFullPipe();
    TestRequestPreparing();
    TestRequestReady();
    TestRequestClosed();
    TestShutdown();
    TestOpenCrossesShutdown();
    TestCloseCrossesShutdown();
    TestStreamOpenAndClose();
    TestStreamBind();
    TestStreamConnect();
    TestStreamConnectFails();
    TestStreamConnectClosed();
    TestStreamRequestPending();
    TestStreamRequestClosed();
    TestRequestsOfClosingSockets();
    TestStreamSend();
    TestStreamSendRoom();
    TestStreamRetransmit();
    TestStreamReceive();
    TestStreamReceiveOutOfOrder();
    TestStreamPeerCloses();
    TestStreamBothClosed();
    TestStreamReset();
    TestStreamCloseWithoutWake();
    TestStreamCloseSends();
    TestStreamCloseUnread();
    TestStreamCloseThenReset();
    TestStreamCloseBits();
    TestStreamBrokenPipe();
    TestStreamPipeFunctions();
    TestStreamCredit();
    TestStreamCreditTurns();
    TestStreamCreditIgnored();
    TestStreamShutdownSend();
    TestStreamShutdownReceive();
    TestStreamShutdownFull();
    TestStreamShutdownBoth();
    TestStreamShutdownState();
    TestStreamStackShutdown();
    TestListen();
    TestIncoming();
    TestIncomingFails();
    TestIncomingLate();
    TestIncomingRefused();
    TestIncomingNoRecord();
    TestIncomingTwoListeners();
    TestListenerCloses();
    TestIncomingClosedEarly();
    TestIncomingStaleListener();
    TestIncomingShutdown();
    TestIncomingStackShutdown();
    TestThreads();
    TestShutdownThreads();
    TestStreamThreads();
    TestIncomingThreads();
    TestIncomingRaces();
    printf("inet_test: ok\n");
    return 0;
}
