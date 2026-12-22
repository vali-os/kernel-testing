/**
 * Host tests for the Internet sockets of the stack (inet/inet.h). The tests
 * build the whole stack with ARP, IPv4, ICMP, UDP and the layer, and play the
 * client with the libds streambuffer functions on real pipes, so the layer is
 * checked against the pipe format that clients use. Frames go in the way an
 * adapter delivers them, and the tests look at the frames the stack hands to
 * the adapter. The clock is set by the test.
 *
 * TestThreads runs the stack worker on a thread of its own, against threads
 * that open, bind, read the bound address, send and close sockets. core_test.py --tsan builds it with
 * ThreadSanitizer.
 */

#include "net_test.h"
#include "bridge_hooks.h"
#include "core_access.h"
#include "libds_host.h"
#include "api/inet/inet-private.h"
#include "base/packet/storage.h"
#include "runtime/protocols.h"
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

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
#define TEST_CLIENTS          4
#define TEST_SENDS_PER_SOCKET 4
#define TEST_SEND_BUDGET      2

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

    // What the hooks saw.
    Event_t              Events[64];
    uint32_t             EventCount;
    uint64_t             Released[64];
    uint32_t             ReleasedCount;
    // The number of UDP sockets when the last Released hook ran.
    uint32_t             UdpSocketsAtRelease;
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
    atomic_fetch_add(&((Fixture_t*)context)->Wakes, 1);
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

static uint32_t
FixedRandom(void* context)
{
    return 0;
}

// Creates the stack with one adapter. maxPerAccount limits the datagrams of
// UDP in the output engine.
static void
CreateStack(Fixture_t* fixture, uint32_t maxPerAccount)
{
    NetCoreConfig_t config = {
        .Bridge = {
            .RxRecords = RX_BUFFERS, .TxRecords = 32, .TxPerInterface = 16, .TxControlReserve = 4,
            .MaxPorts = 1, .RetryNanoseconds = 1000,
            .Backend = { .Context = fixture, .RxRelease = RxRelease, .TxAcquire = TxAcquire,
                         .TxSubmit = TxSubmit, .TxCancel = UnexpectedCancel }
        },
        .Output = {
            .MaxRequests = 32, .MaxBytes = 64 * 1024, .MaxPerAccount = maxPerAccount, .MaxReselections = 2,
            .WaitNanoseconds = 10 * SECOND, .RetryNanoseconds = 1000
        },
        .MaxInterfaces = 1, .MaxRoutes = 4, .MaxAddresses = 4, .MaxTimers = 16, .MaxCommands = 2,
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

// Creates the stack with ARP, IPv4, ICMP, UDP and the layer with the given
// settings, the hooks of the tests and one running adapter.
static Fixture_t*
StartWith(const NetInetConfig_t* inetConfig, uint32_t maxPerAccount)
{
    static const NetArpConfig_t arpConfig = {
        .MaxNeighbors = 4, .MaxRequests = 2, .RetryNanoseconds = SECOND,
        .ReachableNanoseconds = 60 * SECOND, .UnreachableNanoseconds = 3 * SECOND
    };
    static const NetIcmpConfig_t icmpConfig = {
        .HopLimit = 64, .Account = 1, .ErrorsPerSecond = 1000, .ErrorBurst = 100
    };
    Fixture_t*          fixture = calloc(1, sizeof(Fixture_t));
    NetModuleServices_t services;
    NetUdpConfig_t      udpConfig;
    NetOpConfig_t       opConfig;
    NetInetHooks_t      hooks;

    CHECK(fixture != NULL);
    CreateStack(fixture, maxPerAccount);
    udpConfig = (NetUdpConfig_t) {
        // As in the runtime: a record for every socket of the layer, and one
        // for each closed socket that can still have a datagram in flight.
        .MaxSockets = TEST_SOCKETS + 16, .MaxSends = 16, .EphemeralFirst = 40000, .EphemeralLast = 40010,
        .Account = 2, .HopLimit = 64
    };
    opConfig = (NetOpConfig_t) {
        .MaxOperations = inetConfig->MaxSockets,
        .MaxEndpoints = inetConfig->MaxSockets,
        .MaxClients = TEST_CLIENTS
    };
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetArpAdd(&services, &arpConfig, &fixture->Modules.Arp));
    CHECK_OK(NetIpv4Add(&services, &fixture->Modules.Ipv4));
    CHECK_OK(NetIcmpAdd(&services, fixture->Modules.Ipv4, &icmpConfig, &fixture->Modules.Icmp));
    CHECK_OK(NetUdpAdd(&services, fixture->Modules.Ipv4, fixture->Modules.Icmp, &udpConfig,
                       &fixture->Modules.Udp));
    CHECK_OK(NetOpAdd(&services, &opConfig, &fixture->Modules.Operations));
    CHECK_OK(NetInetAdd(&services, fixture->Modules.Udp, fixture->Modules.Operations, inetConfig,
                        &fixture->Modules.Inet));
    hooks = (NetInetHooks_t) { .Context = fixture, .Notify = HookNotify, .Released = HookReleased };
    CHECK_OK(NetInetSetHooks(fixture->Modules.Inet, &hooks));
    AttachAdapter(fixture);
    return fixture;
}

static Fixture_t*
Start(void)
{
    NetInetConfig_t config = TestInetConfig();
    return StartWith(&config, 16);
}

static NetInetStats_t
InetStats(Fixture_t* fixture)
{
    NetInetStats_t stats;

    NetInetGetStats(fixture->Modules.Inet, &stats);
    return stats;
}

// Shuts the stack down and checks that every socket was released and nothing
// is left behind.
static void
Stop(Fixture_t* fixture)
{
    FinishTransmits(fixture);
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK(InetStats(fixture).Sockets == 0);
    CHECK_OK(NetCoreDestroy(fixture->Core));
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
TryOpenSocket(Fixture_t* fixture, TestSocket_t* socket, uint64_t client, uint64_t key)
{
    NetInetPipe_t send;
    NetInetPipe_t receive;

    memset(socket, 0, sizeof(*socket));
    socket->Send = NewPipe(STREAMBUFFER_MULTIPLE_WRITERS);
    socket->Receive = NewPipe(STREAMBUFFER_MULTIPLE_READERS);
    socket->Key = key;
    send = (NetInetPipe_t) { .Stream = socket->Send, .Capacity = PIPE_CAPACITY };
    receive = (NetInetPipe_t) { .Stream = socket->Receive, .Capacity = PIPE_CAPACITY };
    return NetInetSocketOpen(fixture->Modules.Inet, NET_INET_SOCKET_DATAGRAM, client, key, &send, &receive,
                             &socket->Ref);
}

static void
OpenSocket(Fixture_t* fixture, TestSocket_t* socket, uint64_t key)
{
    CHECK_OK(TryOpenSocket(fixture, socket, 1, key));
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
    NetUdpConfig_t      udpConfig = { .MaxSockets = 4, .MaxSends = 4, .EphemeralFirst = 40000,
                                      .EphemeralLast = 40010, .Account = 2, .HopLimit = 64 };
    NetOpConfig_t       opConfig = { .MaxOperations = NET_INET_MAX_SOCKETS, .MaxEndpoints = NET_INET_MAX_SOCKETS,
                                     .MaxClients = TEST_CLIENTS };
    NetInetConfig_t     config;
    NetIpv4_t*          ipv4;
    NetIcmp_t*          icmp;
    NetUdp_t*           udp;
    NetOpEngine_t*      engine;
    NetInet_t*          inet = NULL;
    const NetIcmpConfig_t icmpConfig = { .HopLimit = 64, .Account = 1, .ErrorsPerSecond = 1, .ErrorBurst = 1 };

    CHECK(fixture != NULL);
    CreateStack(fixture, 16);
    NetCoreGetServices(fixture->Core, &services);
    CHECK_OK(NetIpv4Add(&services, &ipv4));
    CHECK_OK(NetIcmpAdd(&services, ipv4, &icmpConfig, &icmp));
    CHECK_OK(NetUdpAdd(&services, ipv4, icmp, &udpConfig, &udp));
    CHECK_OK(NetOpAdd(&services, &opConfig, &engine));

    config = TestInetConfig();
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(NULL, udp, engine, &config, &inet));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, NULL, engine, &config, &inet));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, NULL, &config, &inet));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, engine, NULL, &inet));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, engine, &config, NULL));
    config.MaxSockets = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, engine, &config, &inet));
    config.MaxSockets = NET_INET_MAX_SOCKETS + 1;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, engine, &config, &inet));
    config = TestInetConfig();
    config.SendsPerSocket = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, engine, &config, &inet));
    config = TestInetConfig();
    config.SendBudget = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetAdd(&services, udp, engine, &config, &inet));
    CHECK(inet == NULL);

    // The largest number of sockets is allowed. Reusing an already-hooked
    // engine is refused.
    config = TestInetConfig();
    config.MaxSockets = NET_INET_MAX_SOCKETS;
    CHECK_OK(NetInetAdd(&services, udp, engine, &config, &inet));
    CHECK(inet != NULL);
    {
        NetInet_t* duplicate = NULL;
        CHECK_STATUS(OS_EBUSY, NetInetAdd(&services, udp, engine, &config, &duplicate));
        CHECK(duplicate == NULL);
    }
    CHECK_OK(NetCoreShutdown(fixture->Core));
    CHECK_OK(NetCoreDestroy(fixture->Core));
    free(fixture);
}

// The protocols of the runtime include the layer, and UDP has a record for
// every socket of the layer, for the socket of the DHCP client and for 16
// closed ones.
static void
TestProtocolsAddInet(void)
{
    Fixture_t*       fixture = calloc(1, sizeof(Fixture_t));
    NetUdpHandlers_t handlers = { .Receive = NetInetOnReceive, .SendCompleted = NetInetOnSendCompleted };
    NetUdpSocketRef_t ref;
    uint32_t          i;

    CHECK(fixture != NULL);
    CreateStack(fixture, 16);
    CHECK_OK(NetProtocolsAdd(fixture->Core, &fixture->Modules));
    CHECK(fixture->Modules.Operations != NULL && fixture->Modules.Inet != NULL && fixture->Modules.Udp != NULL);
    CHECK(fixture->Modules.Inet->Config.MaxSockets == 64);
    CHECK(fixture->Modules.Inet->Config.SendsPerSocket == 4 && fixture->Modules.Inet->Config.SendBudget == 4);
    for (i = 0; i < 81; i++) {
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
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(NULL, NET_INET_SOCKET_DATAGRAM, 1, 1, &good, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_NONE, 1, 1, &good, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, (enum NetInetSocketKind)99, 1, 1, &good, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, 1, NULL, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, 1, &good, NULL, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, 1, &good, &good, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, 1, &wrong, &good, &ref));
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, 1, &good, &wrong, &ref));
    wrong = (NetInetPipe_t) { .Stream = NULL, .Capacity = PIPE_CAPACITY };
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, 1, &wrong, &good, &ref));
    wrong = (NetInetPipe_t) { .Stream = good.Stream, .Capacity = 0 };
    good.Stream->capacity = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetInetSocketOpen(inet, NET_INET_SOCKET_DATAGRAM, 1, 1, &wrong, &wrong, &ref));
    free(good.Stream);
    CHECK(InetStats(fixture).Sockets == 0);

    // Every record, then one more is refused.
    for (i = 0; i < TEST_SOCKETS; i++) {
        CHECK_OK(TryOpenSocket(fixture, &sockets[i], 1 + (i % TEST_CLIENTS), 100 + i));
        CHECK(sockets[i].Ref.Slot == i && sockets[i].Ref.Generation != 0);
    }
    CHECK(InetStats(fixture).Sockets == TEST_SOCKETS);
    CHECK_STATUS(OS_EBUSY, TryOpenSocket(fixture, &extra, 1, 200));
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
    CHECK_STATUS(OS_EBUSY, TryOpenSocket(fixture, &extra, 1, 200));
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

// More process groups than the engine has client records are refused, and the
// refused record is free again.
static void
TestClientLimit(void)
{
    Fixture_t*   fixture = Start();
    TestSocket_t sockets[TEST_CLIENTS];
    TestSocket_t extra;
    uint32_t     i;

    for (i = 0; i < TEST_CLIENTS; i++) {
        CHECK_OK(TryOpenSocket(fixture, &sockets[i], 10 + i, i));
    }
    CHECK_STATUS(OS_EBUSY, TryOpenSocket(fixture, &extra, 99, 99));
    FreePipes(&extra);
    CHECK(InetStats(fixture).Sockets == TEST_CLIENTS);
    for (i = 0; i < TEST_CLIENTS; i++) {
        CloseSocket(fixture, &sockets[i]);
    }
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

// When UDP has no room, a socket with a datagram in flight waits for the end
// of any datagram, and one without drops its datagram. Of two waiting sockets
// only one finds room, and the other keeps waiting with the same datagram.
static void
TestSendWithoutRoom(void)
{
    NetInetConfig_t config = TestInetConfig();
    Fixture_t*      fixture;
    TestSocket_t    first;
    TestSocket_t    second;
    TestSocket_t    third;
    TestSocket_t    fourth;
    NetInetStats_t  stats;
    uint32_t        i;

    // The output engine takes five datagrams of UDP.
    fixture = StartWith(&config, 5);
    LearnPeer(fixture);
    OpenSocket(fixture, &first, 1);
    OpenSocket(fixture, &second, 2);
    OpenSocket(fixture, &third, 3);
    OpenSocket(fixture, &fourth, 4);
    for (i = 0; i < 2; i++) {
        CHECK(ClientSend(&first, g_peerAddress, 1000 + i, 8, 0));
    }
    SendReady(fixture, &first);
    Drain(fixture);
    // The second socket sends two in its first turn, the third one and then
    // finds no room, and so does the second in its next turn.
    for (i = 0; i < 3; i++) {
        CHECK(ClientSend(&second, g_peerAddress, 2000 + i, 8, 0));
    }
    CHECK(ClientSend(&third, g_peerAddress, 3000, 8, 0));
    CHECK(ClientSend(&third, g_peerAddress, 3001, 8, 0));
    SendReady(fixture, &second);
    SendReady(fixture, &third);
    Drain(fixture);
    CHECK(fixture->SentCount == 5);
    stats = InetStats(fixture);
    CHECK(stats.SendsHeld == 2 && stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 0);

    // The fourth socket has nothing in flight, so nothing would retry it.
    CHECK(ClientSend(&fourth, g_peerAddress, 4000, 8, 0));
    SendReady(fixture, &fourth);
    Drain(fixture);
    stats = InetStats(fixture);
    CHECK(stats.SendDropped[NET_INET_SEND_DROP_NO_ROOM] == 1 && TakeError(fixture, &fourth) == OS_EBUSY);
    CHECK(FreeBytes(fourth.Send) == PIPE_CAPACITY);

    // The end of a datagram of the first socket wakes both. The second one is
    // served first and sends, the third finds no room again.
    FinishSome(fixture, 1);
    CHECK(fixture->SentCount == 6);
    CHECK(ReadBe16(&fixture->Sent[5].Bytes[UDP_START + 2]) == 2002);
    CHECK(FreeBytes(second.Send) == PIPE_CAPACITY && FreeBytes(third.Send) < PIPE_CAPACITY);
    CHECK(InetStats(fixture).SendsHeld == 2);
    FinishSome(fixture, 1);
    CHECK(fixture->SentCount == 7);
    CHECK(ReadBe16(&fixture->Sent[6].Bytes[UDP_START + 2]) == 3001);
    CHECK(FreeBytes(third.Send) == PIPE_CAPACITY && InetStats(fixture).SendsHeld == 2);
    CloseSocket(fixture, &first);
    CloseSocket(fixture, &second);
    CloseSocket(fixture, &third);
    CloseSocket(fixture, &fourth);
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
    // ARP never gets an answer, and the wait of the output engine ends.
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
    fixture = StartWith(&config, 16);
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
    CHECK_STATUS(OS_EBUSY, Bind(fixture, &socket, 2, (uint8_t[4]) { 0 }, 5000));

    // Only the engine runs, so its Released hook is seen before the work
    // source of the layer takes any bit: the bits of the socket go with it.
    bit = NetInetBit(socket.Ref.Slot);
    fixture->Modules.Inet->TakenMask |= bit;
    fixture->Modules.Inet->NotifyMask |= bit;
    CHECK((fixture->Modules.Inet->WaitMask & bit) != 0);
    CHECK((atomic_load(&fixture->Modules.Inet->ReadyMask) & bit) != 0);
    {
        NetSchedulerSource_t engine;
        NetOpGetWorkSource(fixture->Modules.Inet->Engine, &engine);
        while (NetTestHasWork(&engine, fixture->Now)) {
            NetTestRunOne(&engine, fixture->Now);
        }
    }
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

    // A closing socket takes no bind, and its result slot stays free.
    OpenSocket(fixture, &other, 7);
    CHECK_OK(NetInetSocketClose(fixture->Modules.Inet, &other.Ref));
    CHECK_STATUS(OS_ENOTCONNECTED, Bind(fixture, &other, 3, (uint8_t[4]) { 0 }, 5000));
    CHECK(atomic_load(&fixture->Modules.Inet->Records[other.Ref.Slot].ResultState) == NET_INET_RESULT_IDLE);
    Drain(fixture);
    CHECK(fixture->ReleasedCount == 2 && fixture->Released[1] == 7);
    FreePipes(&other);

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
    CHECK_STATUS(OS_ENOTCONNECTED, TryOpenSocket(fixture, &late, 1, 20));
    FreePipes(&late);
    for (i = 0; i < 3; i++) {
        FreePipes(&sockets[i]);
    }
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
        CHECK_OK(TryOpenSocket(fixture, &socket, 1 + index, index));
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

int
main(void)
{
    TestAddChecks();
    TestProtocolsAddInet();
    TestOpenAndClose();
    TestClientLimit();
    TestBind();
    TestConnectAndSend();
    TestSendTo();
    TestBroadcastOption();
    TestSendWaitsForNeighbor();
    TestSendMalformed();
    TestRefusedSendPublishesBinding();
    TestSendLimitsAndTurns();
    TestSendWithoutRoom();
    TestSendFailsLater();
    TestReceive();
    TestReceiveCopyFailure();
    TestNotifyOncePerSocket();
    TestNotifyAtPassEnd();
    TestBrokenPipe();
    TestCloseWithWork();
    TestShutdown();
    TestThreads();
    printf("inet_test: ok\n");
    return 0;
}
