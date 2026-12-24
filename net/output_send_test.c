/**
 * Host tests for NetOutputSend and for the frames that wait on a neighbor entry.
 * The output engine, the neighbor cache, the tables, the timer queue and the
 * packet layer are the real ones. The tests play the bridge, the builder of the
 * IP headers, the transport and the protocol that asks for link addresses. The
 * neighbor cache has a test of its own (neighbor_test.c).
 */

#include "net_test.h"
#include "routing/output/output.h"
#include "routing/output/output-private.h"
#include "base/packet/checksum.h"
#include <ddk/utils.h>
#include <unistd.h>

#define SECOND       1000000000ULL
#define MODULE       3
#define MAX_FRAME    2048
#define MAX_SENT     32
#define MAX_COOKIE   32
#define HEADERS_SIZE (14 + 20)
#define NEIGHBORS    4
#define REQUESTS     3

static const uint8_t g_ourLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 1 };
static const uint8_t g_peerLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 2 };
static const uint8_t g_newLink[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 3 };
static const uint8_t g_broadcastLink[NET_MAC_SIZE] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

// One frame that the bridge took.
typedef struct SentFrame {
    uint8_t                     Bytes[MAX_FRAME];
    uint32_t                    Length;
    enum NetPacketClass         Class;
    enum NetFrameSender         Sender;
    NetBindingRef_t             Binding;
    NetFrameChecksum_t          Checksum;
    NetOutputPacketCompletion_t Completion;
} SentFrame_t;

typedef struct Rig {
    NetInterfaceTable_t* Interfaces;
    NetRouteTable_t*     Routes;
    NetAddressTable_t*   Addresses;
    NetPacketContext_t*  Packets;
    NetTimerQueue_t*     Timers;
    NetNeighborCache_t*  Cache;
    NetOutput_t*         Output;
    NetInterfaceRef_t    Eth;
    uint64_t             Now;

    // The bridge. DataRoom and ControlRoom are the places that are left, and
    // the two statuses make a call fail. A slot has SlotSize bytes and old
    // bytes in it.
    uint32_t             DataRoom;
    uint32_t             ControlRoom;
    uint32_t             SlotSize;
    oserr_t              BeginStatus;
    oserr_t              CommitStatus;
    bool                 FrameOpen;
    SentFrame_t          Open;
    SentFrame_t          Sent[MAX_SENT];
    uint32_t             SentCount;
    uint32_t             Finished;
    uint32_t             Aborts;

    // The builder and the transport. BuildStatus and WriteStatus make them
    // fail. The builder reports LinkHeaderSize and adds Options bytes to the IP
    // header, and the writer leaves out the last WriteMissing bytes.
    oserr_t              BuildStatus;
    uint32_t             LinkHeaderSize;
    uint32_t             Options;
    oserr_t              WriteStatus;
    uint32_t             WriteMissing;
    uint32_t             Writes;

    // The requests for a link address, and what a request returns.
    uint32_t             Requests;
    oserr_t              RequestStatus;

    // How often the completion of each cookie ran, its status, and the cookies
    // in the order they came.
    uint32_t             Ended[MAX_COOKIE];
    oserr_t              Status[MAX_COOKIE];
    uint64_t             Order[MAX_COOKIE];
    uint32_t             EndCount;
    // Makes the next completion send a packet, which it must not do.
    bool                 SendFromCompletion;
    oserr_t              CompletionSendStatus;
} Rig_t;

static NetAddress_t
Host(
    uint8_t a,
    uint8_t b,
    uint8_t c,
    uint8_t d)
{
    NetAddress_t address = { .Family = NET_FAMILY_IPV4, .Bytes = { a, b, c, d } };
    return address;
}

/**
 * The bridge.
 */

static oserr_t
BeginFrame(void* context, const NetBindingRef_t* binding, enum NetPacketClass packetClass,
           enum NetFrameSender sender, NetFrame_t* frameOut)
{
    Rig_t*    rig = context;
    uint32_t* room = packetClass == NET_PACKET_CLASS_CONTROL ? &rig->ControlRoom : &rig->DataRoom;

    CHECK(!rig->FrameOpen);
    memset(frameOut, 0, sizeof(*frameOut));
    if (rig->BeginStatus != OS_EOK) {
        return rig->BeginStatus;
    }
    if (*room == 0) {
        return OS_EBUSY;
    }
    (*room)--;
    rig->FrameOpen = true;
    memset(&rig->Open, 0xCC, sizeof(rig->Open));
    rig->Open.Class = packetClass;
    rig->Open.Sender = sender;
    rig->Open.Binding = *binding;
    CHECK_OK(NetFrameInit(frameOut, rig->Open.Bytes, rig->SlotSize, 1));
    return OS_EOK;
}

static oserr_t
CommitPacket(void* context, NetFrame_t* frame, const NetOutputPacketCompletion_t* completion)
{
    Rig_t* rig = context;

    CHECK(rig->FrameOpen && NetFrameIsOpen(frame));
    rig->FrameOpen = false;
    rig->Open.Length = NetFrameGetLength(frame);
    rig->Open.Checksum = *NetFrameGetChecksum(frame);
    rig->Open.Completion = *completion;
    memset(frame, 0, sizeof(*frame));
    if (rig->CommitStatus != OS_EOK) {
        return rig->CommitStatus;
    }
    CHECK(rig->SentCount < MAX_SENT);
    rig->Sent[rig->SentCount++] = rig->Open;
    return OS_EOK;
}

static oserr_t
AbortFrame(void* context, NetFrame_t* frame)
{
    Rig_t* rig = context;

    CHECK(rig->FrameOpen && NetFrameIsOpen(frame));
    rig->FrameOpen = false;
    rig->Aborts++;
    memset(frame, 0, sizeof(*frame));
    return OS_EOK;
}

// Reports the result of every frame that the bridge took and that was not
// reported yet.
static void
FinishSent(
    Rig_t*  rig,
    oserr_t status)
{
    while (rig->Finished < rig->SentCount) {
        const NetOutputPacketCompletion_t* completion = &rig->Sent[rig->Finished++].Completion;
        completion->Function(completion->Context, completion->Cookie, status);
    }
}

/**
 * The builder, the transport and the neighbor protocol.
 */

static oserr_t
Build(void* context, uint64_t now, const NetOutputFrameInput_t* input, NetFrame_t* frame,
      uint32_t* linkHeaderSizeOut)
{
    static const uint8_t options[40] = { 1 };
    Rig_t*               rig = context;
    uint8_t              header[HEADERS_SIZE] = { 0 };
    uint32_t             total = 20 + rig->Options + input->SegmentLength;

    CHECK(now == rig->Now && NetFrameGetLength(frame) == 0);
    if (rig->BuildStatus != OS_EOK) {
        return rig->BuildStatus;
    }
    CHECK(input->Choice->HasNeighbor);
    memcpy(&header[0], input->Choice->Neighbor.LinkAddress, NET_MAC_SIZE);
    memcpy(&header[6], g_ourLink, NET_MAC_SIZE);
    header[12] = 0x08;
    header[14] = 0x45;
    header[16] = (uint8_t)(total >> 8);
    header[17] = (uint8_t)total;
    header[22] = input->Ip.HopLimit;
    header[23] = input->Protocol;
    memcpy(&header[26], input->Choice->Source.Bytes, 4);
    memcpy(&header[30], input->Destination->Bytes, 4);
    CHECK_OK(NetFrameAppend(frame, header, sizeof(header)));
    if (rig->Options != 0) {
        CHECK_OK(NetFrameAppend(frame, options, rig->Options));
    }
    *linkHeaderSizeOut = rig->LinkHeaderSize;
    return OS_EOK;
}

typedef struct Datagram {
    Rig_t*   Rig;
    uint64_t Cookie;
    uint32_t Length;
    bool     Offload;
} Datagram_t;

static uint8_t
PayloadByte(
    uint64_t cookie,
    uint32_t index)
{
    return (uint8_t)(cookie * 31 + index * 7);
}

// Writes a UDP header and the payload. With Offload set the checksum is left to
// the adapter, otherwise the datagram has none.
static oserr_t
WriteDatagram(void* context, uint64_t now, NetPacketContext_t* packets, const NetOutputFrameInput_t* input,
              NetFrame_t* frame)
{
    const Datagram_t* datagram = context;
    Rig_t*            rig = datagram->Rig;
    NetChecksum_t     checksum;
    uint8_t           header[8] = { 0x12, 0x34, 0, 53 };
    uint8_t           payload[MAX_FRAME];
    uint32_t          start = NetFrameGetLength(frame);
    uint32_t          total = datagram->Length + sizeof(header);
    uint32_t          i;
    uint16_t          sum;

    CHECK(input->SegmentLength == total);
    rig->Writes++;
    header[4] = (uint8_t)(total >> 8);
    header[5] = (uint8_t)total;
    if (datagram->Offload) {
        NetChecksumInit(&checksum);
        CHECK_OK(NetChecksumAddPseudoIpv4(&checksum, input->Choice->Source.Bytes, input->Destination->Bytes,
                                          input->Protocol, total));
        sum = (uint16_t)~NetChecksumFinish(&checksum);
        header[6] = (uint8_t)(sum >> 8);
        header[7] = (uint8_t)sum;
    }
    CHECK_OK(NetFrameAppend(frame, header, sizeof(header)));
    if (datagram->Offload) {
        CHECK_OK(NetFrameSetChecksum(frame, start, 6, true));
    }
    if (rig->WriteStatus != OS_EOK) {
        return rig->WriteStatus;
    }
    for (i = 0; i < datagram->Length; i++) {
        payload[i] = PayloadByte(datagram->Cookie, i);
    }
    CHECK_OK(NetFrameAppend(frame, payload, datagram->Length - rig->WriteMissing));
    return OS_EOK;
}

static oserr_t
SendRequest(void* context, uint64_t now, const NetInterfaceRef_t* interfaceRef, const NetAddress_t* address,
            const uint8_t* linkDestination)
{
    Rig_t* rig = context;

    rig->Requests++;
    return rig->RequestStatus;
}

/**
 * The rig.
 */

static void Completed(void* context, uint64_t cookie, oserr_t status);

static NetOutputPacket_t
Packet(
    Rig_t*       rig,
    Datagram_t*  datagram,
    NetAddress_t destination,
    uint64_t     cookie,
    uint32_t     length)
{
    *datagram = (Datagram_t) { .Rig = rig, .Cookie = cookie, .Length = length, .Offload = true };
    return (NetOutputPacket_t) {
        .Target = { .Destination = destination },
        .Protocol = 17,
        .Ip = { .HopLimit = 64 },
        .WriteSegment = WriteDatagram,
        .WriteSegmentContext = datagram,
        .SegmentLength = length + 8,
        .Sender = NET_FRAME_SENDER_UDP,
        .Completion = { .Function = Completed, .Context = rig, .Cookie = cookie }
    };
}

static oserr_t
Send(
    Rig_t*       rig,
    NetAddress_t destination,
    uint64_t     cookie,
    uint32_t     length)
{
    Datagram_t        datagram;
    NetOutputPacket_t packet = Packet(rig, &datagram, destination, cookie, length);
    oserr_t           oserr = NetOutputSend(rig->Output, &packet, rig->Now);

    // Nothing of the caller is read after the call.
    memset(&datagram, 0xEE, sizeof(datagram));
    memset(&packet, 0xEE, sizeof(packet));
    CHECK(!rig->FrameOpen);
    return oserr;
}

static void
Completed(void* context, uint64_t cookie, oserr_t status)
{
    Rig_t* rig = context;

    CHECK(cookie < MAX_COOKIE && rig->EndCount < MAX_COOKIE);
    rig->Ended[cookie]++;
    rig->Status[cookie] = status;
    rig->Order[rig->EndCount++] = cookie;
    if (rig->SendFromCompletion) {
        rig->SendFromCompletion = false;
        rig->CompletionSendStatus = Send(rig, Host(10, 0, 0, 200), 31, 10);
    }
}

// Every rule of this file about completions comes down to this: the packet ended
// once, with this status.
static void
CheckEnd(
    const Rig_t* rig,
    uint64_t     cookie,
    oserr_t      status)
{
    CHECK(rig->Ended[cookie] == 1);
    CHECK_STATUS(status, rig->Status[cookie]);
}

static NetNeighborCache_t*
CreateCache(
    Rig_t* rig)
{
    NetNeighborCacheSetup_t setup = {
        .Config = {
            .MaxNeighbors = NEIGHBORS, .MaxRequests = REQUESTS, .RetryNanoseconds = SECOND,
            .ReachableNanoseconds = 60 * SECOND, .StaleNanoseconds = 600 * SECOND,
            .UnreachableNanoseconds = 3 * SECOND
        },
        .Timers = rig->Timers, .Output = rig->Output, .SendRequest = SendRequest, .Context = rig
    };
    NetNeighborCache_t* cache;

    CHECK_OK(NetNeighborCacheCreate(&setup, &cache));
    NetNeighborCacheSetModule(cache, MODULE);
    return cache;
}

static void
StartWithPackets(
    Rig_t*                   rig,
    const NetPacketConfig_t* packets)
{
    NetInterfaceConfig_t  interface = {
        .Kind = NET_INTERFACE_KIND_ADAPTER, .Device = 1, .Mtu = 1500, .Framing = NET_LINK_FRAMING_ETHERNET
    };
    NetInterfaceAttach_t  attach = { .InstanceId = 10, .Mtu = 1500 };
    NetInterfaceAddress_t address = {
        .Address = Host(10, 0, 0, 1), .PrefixLength = 24, .State = NET_ADDRESS_PREFERRED,
        .PreferredUntil = NET_TIME_NONE, .ValidUntil = NET_TIME_NONE
    };
    NetRoute_t            local = { .Destination = Host(10, 0, 0, 0), .PrefixLength = 24 };
    NetRoute_t            gateway = {
        .Destination = Host(0, 0, 0, 0), .HasNextHop = true, .NextHop = Host(10, 0, 0, 254)
    };
    NetOutputConfig_t     config = {
        .BeginFrame = BeginFrame, .CommitPacket = CommitPacket, .AbortFrame = AbortFrame, .FrameContext = rig
    };
    NetBindingRef_t       binding;
    NetAddressRef_t       addressRef;

    memset(rig, 0, sizeof(*rig));
    rig->Now = 1000 * SECOND;
    rig->DataRoom = MAX_SENT;
    rig->ControlRoom = MAX_SENT;
    rig->SlotSize = 1514;
    rig->LinkHeaderSize = 14;
    CHECK_OK(NetPacketContextCreate(packets, &rig->Packets));
    CHECK_OK(NetInterfaceTableCreate(2, &rig->Interfaces));
    CHECK_OK(NetRouteTableCreate(rig->Interfaces, 4, &rig->Routes));
    CHECK_OK(NetAddressTableCreate(rig->Interfaces, 2, &rig->Addresses));
    CHECK_OK(NetTimerQueueCreate(16, &rig->Timers));

    CHECK_OK(NetInterfaceTableAdd(rig->Interfaces, &interface, &rig->Eth));
    CHECK_OK(NetInterfaceTableAttach(rig->Interfaces, &rig->Eth, &attach, &binding));
    CHECK_OK(NetInterfaceTableSetAdapterState(rig->Interfaces, &binding, NET_INTERFACE_ADAPTER_RUNNING));
    CHECK_OK(NetInterfaceTableSetCarrier(rig->Interfaces, &binding, true));
    CHECK_OK(NetInterfaceTableSetAdminState(rig->Interfaces, &rig->Eth, true));
    address.Interface = local.Interface = gateway.Interface = rig->Eth;
    CHECK_OK(NetAddressTableAdd(rig->Addresses, &address, &addressRef));
    CHECK_OK(NetRouteTableAdd(rig->Routes, &local));
    CHECK_OK(NetRouteTableAdd(rig->Routes, &gateway));

    CHECK_OK(NetOutputCreate(rig->Interfaces, rig->Routes, rig->Addresses, rig->Packets, &config, &rig->Output));
    CHECK_OK(NetOutputSetBuilder(rig->Output, NET_FAMILY_IPV4, Build, rig));
    rig->Cache = CreateCache(rig);
    CHECK_OK(NetOutputSetNeighbors(rig->Output, NET_FAMILY_IPV4, rig->Cache));
    atomic_store(&NetTestErrorLines, 0);
}

static void
Start(
    Rig_t* rig)
{
    NetPacketConfig_t packets;

    NetPacketConfigDefault(&packets);
    StartWithPackets(rig, &packets);
}

static uint32_t
PacketsInUse(
    const Rig_t* rig)
{
    NetPacketStats_t stats;

    NetPacketGetStats(rig->Packets, &stats);
    CHECK(stats.PacketsInUse == stats.InternalBlocksInUse);
    return stats.PacketsInUse;
}

// Ends a test. No packet may be left, and nothing ended twice.
static void
Stop(
    Rig_t* rig)
{
    uint32_t i;

    FinishSent(rig, OS_EOK);
    NetOutputQuiesce(rig->Output);
    NetNeighborCacheFlushAll(rig->Cache);
    CHECK(PacketsInUse(rig) == 0 && NetTimerGetCount(rig->Timers) == 0);
    for (i = 0; i < MAX_COOKIE; i++) {
        CHECK(rig->Ended[i] <= 1);
    }
    NetNeighborCacheDestroy(rig->Cache);
    NetOutputDestroy(rig->Output);
    NetTimerQueueDestroy(rig->Timers);
    NetAddressTableDestroy(rig->Addresses);
    NetRouteTableDestroy(rig->Routes);
    NetInterfaceTableDestroy(rig->Interfaces);
    CHECK_OK(NetPacketContextDestroy(rig->Packets));
}

static void
Learn(
    Rig_t*         rig,
    NetAddress_t   address,
    const uint8_t* link)
{
    NetNeighborCacheLearn(rig->Cache, rig->Now, &rig->Eth, &address, link, true);
}

static void
Advance(
    Rig_t*   rig,
    uint64_t seconds)
{
    NetTimerEvent_t event;
    uint64_t        i;

    for (i = 0; i < seconds; i++) {
        rig->Now += SECOND;
        while (NetTimerPopExpired(rig->Timers, rig->Now, &event) == OS_EOK) {
            NetNeighborCacheOnTimer(rig->Cache, rig->Now, &event);
        }
    }
}

static NetOutputStats_t
Stats(
    Rig_t* rig)
{
    NetOutputStats_t stats;

    NetOutputGetStats(rig->Output, &stats);
    return stats;
}

// Checks one sent frame byte by byte: the link header, the addresses, the
// payload of its cookie, and the checksum that the adapter would fill in.
static void
CheckFrame(
    const Rig_t*        rig,
    uint32_t            index,
    uint64_t            cookie,
    uint32_t            length,
    const uint8_t*      link,
    enum NetPacketClass packetClass)
{
    const SentFrame_t* sent = &rig->Sent[index];
    const uint8_t*     udp = &sent->Bytes[HEADERS_SIZE];
    uint8_t            segment[MAX_FRAME];
    NetChecksum_t      checksum;
    uint32_t           total = length + 8;
    uint32_t           i;
    uint16_t           sum;

    CHECK(index < rig->SentCount);
    CHECK(sent->Completion.Cookie == cookie && sent->Completion.Function == Completed);
    CHECK(sent->Class == packetClass && sent->Sender == NET_FRAME_SENDER_UDP);
    CHECK(NetInterfaceRefEquals(&sent->Binding.Interface, &rig->Eth));
    CHECK(sent->Length == HEADERS_SIZE + total);
    CHECK(memcmp(&sent->Bytes[0], link, NET_MAC_SIZE) == 0);
    CHECK(memcmp(&sent->Bytes[6], g_ourLink, NET_MAC_SIZE) == 0);
    CHECK(sent->Bytes[12] == 0x08 && sent->Bytes[13] == 0x00 && sent->Bytes[23] == 17);
    for (i = 0; i < length; i++) {
        CHECK(udp[8 + i] == PayloadByte(cookie, i));
    }

    // What the adapter does with the request: it sums the segment, in which the
    // field holds the sum of the pseudo-header, and stores the inverted sum.
    CHECK(sent->Checksum.Start == HEADERS_SIZE && sent->Checksum.Offset == 6 && sent->Checksum.Udp);
    memcpy(segment, udp, total);
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, segment, total);
    sum = NetChecksumFinish(&checksum);
    segment[6] = (uint8_t)(sum >> 8);
    segment[7] = (uint8_t)sum;
    NetChecksumInit(&checksum);
    CHECK_OK(NetChecksumAddPseudoIpv4(&checksum, &sent->Bytes[26], &sent->Bytes[30], 17, total));
    NetChecksumAddBytes(&checksum, segment, total);
    CHECK(NetChecksumIsValid(&checksum));
}

/**
 * The tests.
 */

// A packet to a known neighbor goes straight to the bridge, and the engine and
// the packet layer keep nothing of it.
static void
TestKnownNeighbor(void)
{
    Rig_t rig;

    Start(&rig);
    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    CHECK_OK(Send(&rig, Host(10, 0, 0, 2), 1, 100));
    CHECK(rig.SentCount == 1 && rig.EndCount == 0 && PacketsInUse(&rig) == 0 && rig.Requests == 0);
    CheckFrame(&rig, 0, 1, 100, g_peerLink, NET_PACKET_CLASS_DATA);

    // The result of the bridge goes to the completion as it is.
    FinishSent(&rig, OS_EDEVFAULT);
    CheckEnd(&rig, 1, OS_EDEVFAULT);

    // A host behind the gateway gets the link address of the gateway.
    Learn(&rig, Host(10, 0, 0, 254), g_newLink);
    CHECK_OK(Send(&rig, Host(8, 8, 8, 8), 2, 20));
    CheckFrame(&rig, 1, 2, 20, g_newLink, NET_PACKET_CLASS_DATA);
    FinishSent(&rig, OS_EOK);
    CheckEnd(&rig, 2, OS_EOK);
    CHECK(Stats(&rig).PacketsSent == 2 && Stats(&rig).PacketsQueued == 0 && Stats(&rig).PacketsRefused == 0);
    CHECK(atomic_load(&NetTestErrorLines) == 0);
    Stop(&rig);
}

// Packets to an unknown neighbor wait as finished frames, a short one in a small
// block and a long one in a large block. The answer sends them in order with the
// learned link address.
static void
TestUnknownNeighbor(void)
{
    static const uint32_t lengths[3] = { 100, 1400, 214 };
    Rig_t                 rig;
    NetPacketStats_t      packets;
    uint32_t              i;

    Start(&rig);
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 0, lengths[0]));
    NetPacketGetStats(rig.Packets, &packets);
    CHECK(packets.PacketsInUse == 1 && packets.InternalBytesInUse == 256);
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 1, lengths[1]));
    NetPacketGetStats(rig.Packets, &packets);
    CHECK(packets.PacketsInUse == 2 && packets.InternalBytesInUse == 256 + 2048);
    // This frame fills a small block to the last byte.
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 2, lengths[2]));
    NetPacketGetStats(rig.Packets, &packets);
    CHECK(packets.PacketsInUse == 3 && packets.InternalBytesInUse == 2 * 256 + 2048);

    // One request asks for all of them, and none of them took a place.
    CHECK(rig.Requests == 1 && rig.SentCount == 0 && rig.EndCount == 0);
    CHECK(rig.DataRoom == MAX_SENT && rig.ControlRoom == MAX_SENT);
    CHECK(Stats(&rig).PacketsQueued == 3);

    // Data in flight does not hold them back, as they leave as control frames.
    rig.DataRoom = 0;
    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    CHECK(rig.SentCount == 3 && rig.EndCount == 0 && PacketsInUse(&rig) == 0);
    for (i = 0; i < 3; i++) {
        CheckFrame(&rig, i, i, lengths[i], g_peerLink, NET_PACKET_CLASS_CONTROL);
    }
    CHECK(Stats(&rig).WaitingSent == 3 && Stats(&rig).WaitingNoRoom == 0);
    FinishSent(&rig, OS_EOK);
    for (i = 0; i < 3; i++) {
        CheckEnd(&rig, i, OS_EOK);
    }

    // The next packet does not wait.
    rig.DataRoom = 1;
    CHECK_OK(Send(&rig, Host(10, 0, 0, 2), 3, 100));
    CheckFrame(&rig, 3, 3, 100, g_peerLink, NET_PACKET_CLASS_DATA);
    CHECK(atomic_load(&NetTestErrorLines) == 0);
    Stop(&rig);
}

// A frame without a checksum request leaves without one.
static void
TestWaitingFrameWithoutChecksum(void)
{
    Rig_t             rig;
    Datagram_t        datagram;
    NetOutputPacket_t packet;

    Start(&rig);
    packet = Packet(&rig, &datagram, Host(10, 0, 0, 2), 1, 50);
    datagram.Offload = false;
    CHECK_STATUS(OS_EINPROGRESS, NetOutputSend(rig.Output, &packet, rig.Now));
    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    CHECK(rig.SentCount == 1 && rig.Sent[0].Checksum.Start == 0 && rig.Sent[0].Length == HEADERS_SIZE + 58);
    Stop(&rig);
}

// The fifth packet for a silent host takes the place of the first, which ends
// with OS_EBUSY before the send returns.
static void
TestFullQueue(void)
{
    Rig_t    rig;
    uint32_t i;

    Start(&rig);
    for (i = 0; i < NET_NEIGHBOR_MAX_WAITING; i++) {
        CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), i, 100 + i));
    }
    CHECK(rig.EndCount == 0);
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 4, 104));
    CHECK(rig.EndCount == 1 && PacketsInUse(&rig) == NET_NEIGHBOR_MAX_WAITING);
    CheckEnd(&rig, 0, OS_EBUSY);
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 5, 105));
    CheckEnd(&rig, 1, OS_EBUSY);
    CHECK(Stats(&rig).WaitingReplaced == 2 && Stats(&rig).PacketsQueued == 6);

    // Another host has room of its own.
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 3), 6, 10));
    CHECK(rig.EndCount == 2);

    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    CHECK(rig.SentCount == 4);
    for (i = 0; i < 4; i++) {
        CheckFrame(&rig, i, i + 2, 102 + i, g_peerLink, NET_PACKET_CLASS_CONTROL);
    }
    FinishSent(&rig, OS_EOK);
    for (i = 2; i < 6; i++) {
        CheckEnd(&rig, i, OS_EOK);
    }
    CHECK(atomic_load(&NetTestErrorLines) == 0);
    Stop(&rig);
    CheckEnd(&rig, 6, OS_ECANCELLED);
}

// The answer finds room for two of four frames. The first two leave, and the
// others are dropped, counted and end with OS_EBUSY.
static void
TestNoRoomAtAnswer(void)
{
    Rig_t    rig;
    uint32_t i;

    Start(&rig);
    for (i = 0; i < 4; i++) {
        CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), i, 100));
    }
    rig.ControlRoom = 2;
    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    CHECK(rig.SentCount == 2 && rig.EndCount == 2 && PacketsInUse(&rig) == 0);
    CheckEnd(&rig, 2, OS_EBUSY);
    CheckEnd(&rig, 3, OS_EBUSY);
    CHECK(Stats(&rig).WaitingSent == 2 && Stats(&rig).WaitingNoRoom == 2);
    FinishSent(&rig, OS_EOK);
    CheckEnd(&rig, 0, OS_EOK);
    CheckEnd(&rig, 1, OS_EOK);

    // A frame that the bridge refuses at the commit, or for another reason,
    // ends once with that status.
    rig.ControlRoom = MAX_SENT;
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 3), 4, 100));
    rig.CommitStatus = OS_ENOTCONNECTED;
    Learn(&rig, Host(10, 0, 0, 3), g_peerLink);
    CheckEnd(&rig, 4, OS_ENOTCONNECTED);
    rig.CommitStatus = OS_EOK;
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 4), 5, 100));
    rig.BeginStatus = OS_ENOENT;
    Learn(&rig, Host(10, 0, 0, 4), g_peerLink);
    CheckEnd(&rig, 5, OS_ENOENT);
    CHECK(rig.EndCount == 6 && Stats(&rig).WaitingNoRoom == 2 && PacketsInUse(&rig) == 0);
    Stop(&rig);
}

// Nobody answers. The packets end as unreachable, and the next one is refused at
// once. Lost links and the shutdown end the packets too.
static void
TestQueueEndsWithoutAnswer(void)
{
    Rig_t rig;

    Start(&rig);
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 1, 100));
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 2, 100));
    Advance(&rig, REQUESTS - 1);
    CHECK(rig.Requests == REQUESTS && rig.EndCount == 0);
    Advance(&rig, 1);
    CHECK(rig.EndCount == 2 && rig.Order[0] == 1 && rig.Order[1] == 2);
    CheckEnd(&rig, 1, OS_EHOSTUNREACHABLE);
    CheckEnd(&rig, 2, OS_EHOSTUNREACHABLE);
    CHECK_STATUS(OS_EHOSTUNREACHABLE, Send(&rig, Host(10, 0, 0, 2), 3, 100));
    CHECK(rig.Ended[3] == 0 && rig.Requests == REQUESTS && PacketsInUse(&rig) == 0 && rig.Writes == 2);

    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 3), 4, 100));
    NetNeighborCacheFlushInterface(rig.Cache, &rig.Eth);
    CheckEnd(&rig, 4, OS_EHOSTUNREACHABLE);
    CHECK(PacketsInUse(&rig) == 0);

    // At shutdown the engine goes first, and the cache then ends the packets.
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 3), 5, 100));
    NetOutputQuiesce(rig.Output);
    CHECK(rig.Ended[5] == 0);
    CHECK_STATUS(OS_ENOTCONNECTED, Send(&rig, Host(10, 0, 0, 3), 6, 100));
    NetNeighborCacheFlushAll(rig.Cache);
    CheckEnd(&rig, 5, OS_ECANCELLED);
    CHECK(rig.EndCount == 4 && rig.SentCount == 0);
    CHECK(atomic_load(&NetTestErrorLines) == 0);
    Stop(&rig);
}

// A packet never waits for the check of a known address.
static void
TestCheckedNeighborDoesNotQueue(void)
{
    Rig_t rig;

    Start(&rig);
    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    Advance(&rig, 60);
    CHECK(rig.Requests == 0);
    // The entry is stale, and this packet starts its check.
    CHECK_OK(Send(&rig, Host(10, 0, 0, 2), 1, 100));
    CHECK(rig.Requests == 1);
    // Now it is being checked.
    CHECK_OK(Send(&rig, Host(10, 0, 0, 2), 2, 100));
    CHECK(rig.Requests == 1 && rig.SentCount == 2 && PacketsInUse(&rig) == 0);
    CheckFrame(&rig, 0, 1, 100, g_peerLink, NET_PACKET_CLASS_DATA);
    CheckFrame(&rig, 1, 2, 100, g_peerLink, NET_PACKET_CLASS_DATA);
    CHECK(Stats(&rig).PacketsQueued == 0);
    Stop(&rig);
}

// Everything that has no room returns OS_EBUSY and keeps nothing: the bridge,
// the neighbor cache and the packet blocks.
static void
TestBusy(void)
{
    Rig_t             rig;
    NetPacketConfig_t packets;
    uint32_t          i;

    NetPacketConfigDefault(&packets);
    packets.BlockPools[0].BlockCount = 5;
    packets.ControlBlocks[0] = 0;
    StartWithPackets(&rig, &packets);
    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    rig.DataRoom = 0;
    CHECK_STATUS(OS_EBUSY, Send(&rig, Host(10, 0, 0, 2), 1, 100));
    rig.DataRoom = MAX_SENT;
    CHECK(rig.Writes == 0 && rig.SentCount == 0);

    // The fifth block goes to a second host, and then the small pool is empty.
    for (i = 2; i < 6; i++) {
        CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 3), i, 100));
    }
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 4), 6, 100));
    CHECK_STATUS(OS_EBUSY, Send(&rig, Host(10, 0, 0, 4), 7, 100));
    CHECK(rig.Writes == 5 && rig.EndCount == 0 && PacketsInUse(&rig) == 5);

    // Every entry of the cache waits for an answer.
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 5), 8, 1000));
    CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 6), 9, 1000));
    CHECK_STATUS(OS_EBUSY, Send(&rig, Host(10, 0, 0, 7), 10, 1000));
    CHECK(rig.EndCount == 0 && PacketsInUse(&rig) == 7);
    CHECK(Stats(&rig).PacketsRefused == 3 && Stats(&rig).PacketsQueued == 7);
    CHECK(atomic_load(&NetTestErrorLines) == 0);
    Stop(&rig);
    CHECK(rig.Ended[1] == 0 && rig.Ended[7] == 0 && rig.Ended[10] == 0);
}

// The builder, the writer or the bridge fails. The send returns the error, no
// completion runs, and neither an adapter slot nor a block is left.
static void
TestFailures(void)
{
    static const uint8_t hosts[2] = { 2, 3 };
    Rig_t                rig;
    uint32_t             i;

    Start(&rig);
    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    // Host 2 is known, and a packet for host 3 is written into a block.
    for (i = 0; i < 2; i++) {
        NetAddress_t host = Host(10, 0, 0, hosts[i]);

        rig.BuildStatus = OS_ENOENT;
        CHECK_STATUS(OS_ENOENT, Send(&rig, host, 1, 100));
        rig.BuildStatus = OS_EOK;
        rig.LinkHeaderSize = HEADERS_SIZE + 1;
        CHECK_STATUS(OS_EINVALPARAMS, Send(&rig, host, 1, 100));
        rig.LinkHeaderSize = 14;
        rig.WriteStatus = OS_EUNKNOWN;
        CHECK_STATUS(OS_EUNKNOWN, Send(&rig, host, 1, 100));
        rig.WriteStatus = OS_EOK;
        rig.WriteMissing = 1;
        CHECK_STATUS(OS_EINVALPARAMS, Send(&rig, host, 1, 100));
        rig.WriteMissing = 0;
        CHECK(PacketsInUse(&rig) == 0 && rig.SentCount == 0);
        CHECK(Stats(&rig).FramesAborted == 4 * (i + 1));
    }
    CHECK(rig.Aborts == 4);

    // An IP header with options leaves less room for the segment.
    rig.Options = 4;
    CHECK_STATUS(OS_EMSGSIZE, Send(&rig, Host(10, 0, 0, 2), 1, 1500 - 28));
    rig.Options = 0;
    CHECK_OK(Send(&rig, Host(10, 0, 0, 2), 2, 1500 - 28));
    CHECK_STATUS(OS_EMSGSIZE, Send(&rig, Host(10, 0, 0, 2), 1, 1500 - 27));

    // A commit that fails has ended the frame.
    rig.CommitStatus = OS_ENOTCONNECTED;
    CHECK_STATUS(OS_ENOTCONNECTED, Send(&rig, Host(10, 0, 0, 2), 1, 100));
    rig.CommitStatus = OS_EOK;
    CHECK(rig.Aborts == 5 && rig.Ended[1] == 0 && rig.SentCount == 1);
    CHECK(Stats(&rig).PacketsRefused == 11 && Stats(&rig).PacketsSent == 1);
    Stop(&rig);
}

// The log lines of a part of a test. The log of the host tests goes to stderr
// when NET_TEST_VERBOSE is set, so stderr goes to a file in that part.
typedef struct LogCapture {
    FILE* File;
    int   SavedStderr;
    bool  WasVerbose;
} LogCapture_t;

static void
StartLogCapture(
    LogCapture_t* capture)
{
    capture->WasVerbose = getenv("NET_TEST_VERBOSE") != NULL;
    capture->File = tmpfile();
    capture->SavedStderr = dup(STDERR_FILENO);
    CHECK(capture->File != NULL && capture->SavedStderr >= 0);
    CHECK(setenv("NET_TEST_VERBOSE", "1", 1) == 0);
    CHECK(dup2(fileno(capture->File), STDERR_FILENO) >= 0);
}

// Ends the capture and returns how many warnings were logged in it.
static uint32_t
StopLogCapture(
    LogCapture_t* capture)
{
    char     line[256];
    uint32_t warnings = 0;

    CHECK(dup2(capture->SavedStderr, STDERR_FILENO) >= 0);
    CHECK(close(capture->SavedStderr) == 0);
    if (!capture->WasVerbose) {
        CHECK(unsetenv("NET_TEST_VERBOSE") == 0);
    }

    rewind(capture->File);
    while (fgets(line, sizeof(line), capture->File) != NULL) {
        if (strncmp(line, "[WARN]", 6) == 0) {
            warnings++;
        }
    }
    CHECK(fclose(capture->File) == 0);
    return warnings;
}

// Sends a packet to host 2 and returns how many warnings the send logged.
static uint32_t
CountSendWarnings(
    Rig_t*   rig,
    uint64_t cookie,
    oserr_t  expected)
{
    LogCapture_t capture;
    uint32_t     warnings;
    oserr_t      oserr;

    StartLogCapture(&capture);
    oserr = Send(rig, Host(10, 0, 0, 2), cookie, 100);
    warnings = StopLogCapture(&capture);
    CHECK_STATUS(expected, oserr);
    return warnings;
}

// The port stops between the begin and the commit, which is normal and logs no
// warning. Every other failure of the commit logs one. The send returns the
// status, no completion runs, and no frame or block is left.
static void
TestRefusedCommit(void)
{
    static const oserr_t loggedStatuses[3] = { OS_ENOENT, OS_EINVALPARAMS, OS_EUNKNOWN };
    Rig_t                rig;
    uint32_t             i;

    Start(&rig);
    Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
    rig.CommitStatus = OS_ENOTCONNECTED;
    CHECK(CountSendWarnings(&rig, 1, OS_ENOTCONNECTED) == 0);
    for (i = 0; i < 3; i++) {
        rig.CommitStatus = loggedStatuses[i];
        CHECK(CountSendWarnings(&rig, 1, loggedStatuses[i]) == 1);
    }

    CHECK(rig.EndCount == 0 && rig.SentCount == 0 && rig.Aborts == 0 && PacketsInUse(&rig) == 0);
    CHECK(Stats(&rig).PacketsRefused == 4 && Stats(&rig).PacketsSent == 0 && Stats(&rig).FramesAborted == 0);
    CHECK(atomic_load(&NetTestErrorLines) == 0);

    // The next packet leaves as usual.
    rig.CommitStatus = OS_EOK;
    CHECK(CountSendWarnings(&rig, 1, OS_EOK) == 0);
    FinishSent(&rig, OS_EOK);
    CheckEnd(&rig, 1, OS_EOK);
    Stop(&rig);
}

// A waiting frame is dropped when its neighbor answers. A port that stopped or is
// gone at the begin, or that stopped at the commit, logs no warning. Every other
// drop logs one. The completion runs once with the status in every case.
static void
TestDroppedWaitingFrame(void)
{
    static const struct {
        oserr_t  Begin;
        oserr_t  Commit;
        uint32_t SlotSize;
        oserr_t  Status;
        uint32_t Warnings;
    } cases[] = {
        { OS_ENOTCONNECTED, OS_EOK,           1514, OS_ENOTCONNECTED, 0 },
        { OS_ENOENT,        OS_EOK,           1514, OS_ENOENT,        0 },
        { OS_EOK,           OS_ENOTCONNECTED, 1514, OS_ENOTCONNECTED, 0 },
        { OS_EBUSY,         OS_EOK,           1514, OS_EBUSY,         1 },
        { OS_EUNKNOWN,      OS_EOK,           1514, OS_EUNKNOWN,      1 },
        { OS_EOK,           OS_ENOENT,        1514, OS_ENOENT,        1 },
        { OS_EOK,           OS_EUNKNOWN,      1514, OS_EUNKNOWN,      1 },
        // The frame does not fit the slot, so the copy fails.
        { OS_EOK,           OS_EOK,           64,   OS_EBUFFER,       1 }
    };
    Rig_t        rig;
    LogCapture_t capture;
    uint32_t     i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        Start(&rig);
        CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 1, 100));
        rig.BeginStatus = cases[i].Begin;
        rig.CommitStatus = cases[i].Commit;
        rig.SlotSize = cases[i].SlotSize;
        StartLogCapture(&capture);
        Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
        CHECK(StopLogCapture(&capture) == cases[i].Warnings);

        CheckEnd(&rig, 1, cases[i].Status);
        CHECK(rig.EndCount == 1 && rig.SentCount == 0 && !rig.FrameOpen && PacketsInUse(&rig) == 0);
        CHECK(Stats(&rig).PacketsQueued == 1 && Stats(&rig).WaitingSent == 0);
        CHECK(Stats(&rig).WaitingNoRoom == (cases[i].Status == OS_EBUSY ? 1 : 0));
        CHECK(atomic_load(&NetTestErrorLines) == 0);
        Stop(&rig);
    }
}

// Broadcasts ask nobody for a link address, and a multicast address has none.
static void
TestGroupAddresses(void)
{
    Rig_t             rig;
    NetRoute_t        everyone = { .Destination = Host(255, 255, 255, 255), .PrefixLength = 32 };
    Datagram_t        datagram;
    NetOutputPacket_t packet;
    uint32_t          i;

    Start(&rig);
    everyone.Interface = rig.Eth;
    CHECK_OK(NetRouteTableAdd(rig.Routes, &everyone));
    for (i = 0; i < 2; i++) {
        packet = Packet(&rig, &datagram, i == 0 ? Host(255, 255, 255, 255) : Host(10, 0, 0, 255), i, 30);
        CHECK_STATUS(OS_EPERMISSIONS, NetOutputSend(rig.Output, &packet, rig.Now));
        packet.Target.Broadcast = NET_OUTPUT_BROADCAST_ALLOWED;
        CHECK_OK(NetOutputSend(rig.Output, &packet, rig.Now));
        CheckFrame(&rig, i, i, 30, g_broadcastLink, NET_PACKET_CLASS_DATA);
    }
    // The route to the group has no gateway, so its own address is the next hop.
    everyone.Destination = Host(224, 0, 0, 0);
    everyone.PrefixLength = 4;
    CHECK_OK(NetRouteTableAdd(rig.Routes, &everyone));
    CHECK_STATUS(OS_EHOSTUNREACHABLE, Send(&rig, Host(224, 0, 0, 5), 2, 30));
    CHECK_STATUS(OS_ENETUNREACH, Send(&rig, Host(127, 0, 0, 1), 2, 30));
    CHECK(rig.Requests == 0 && NetNeighborCacheGetCount(rig.Cache) == 0);
    Stop(&rig);
}

// Bad packets, and an engine that lacks something.
static void
TestChecks(void)
{
    Rig_t               rig;
    Datagram_t          datagram;
    NetOutputPacket_t   good;
    NetOutputPacket_t   bad;
    NetNeighborCache_t* other;
    uint32_t            i;

    Start(&rig);
    good = Packet(&rig, &datagram, Host(10, 0, 0, 2), 1, 100);
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSend(NULL, &good, rig.Now));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSend(rig.Output, NULL, rig.Now));
    for (i = 0; i < 7; i++) {
        bad = good;
        switch (i) {
            case 0: bad.Completion.Function = NULL; break;
            case 1: bad.WriteSegment = NULL; break;
            case 2: bad.SegmentLength = 0; break;
            case 3: bad.Sender = NET_FRAME_SENDER_NONE; break;
            case 4: bad.Sender = NET_FRAME_SENDER_END; break;
            case 5: bad.Ip.FlowLabel = 1; break;
            default: bad.Ip.Fragmentation = NET_OUTPUT_FRAGMENT_ALLOW + 1; break;
        }
        CHECK_STATUS(OS_EINVALPARAMS, NetOutputSend(rig.Output, &bad, rig.Now));
    }
    CHECK(rig.Requests == 0 && atomic_load(&NetTestErrorLines) == 0);

    // A family has one cache, and a family without a builder cannot send.
    other = CreateCache(&rig);
    CHECK_STATUS(OS_EEXISTS, NetOutputSetNeighbors(rig.Output, NET_FAMILY_IPV4, other));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetNeighbors(rig.Output, NET_FAMILY_IPV4, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetNeighbors(rig.Output, NET_FAMILY_NONE, other));
    CHECK_STATUS(OS_EINVALPARAMS, NetOutputSetNeighbors(NULL, NET_FAMILY_IPV4, other));
    NetNeighborCacheDestroy(other);
    bad = good;
    bad.Target.Destination = (NetAddress_t) { .Family = NET_FAMILY_IPV6, .Bytes = { 0x20, 1 } };
    CHECK_STATUS(OS_ENOTSUPPORTED, NetOutputSend(rig.Output, &bad, rig.Now));
    CHECK(rig.EndCount == 0 && rig.SentCount == 0);
    Stop(&rig);
}

// A completion function must not send. The engine finds one that does while it
// runs the completion itself, from a send with a full queue, from an answer
// without room and from a flush. Afterwards sending works again.
static void
TestCompletionMayNotSend(void)
{
    Rig_t    rig;
    uint32_t round;
    uint32_t i;

    for (round = 0; round < 3; round++) {
        Start(&rig);
        for (i = 0; i < NET_NEIGHBOR_MAX_WAITING; i++) {
            CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), i, 100));
        }
        rig.SendFromCompletion = true;
        if (round == 0) {
            CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 2), 4, 100));
        } else if (round == 1) {
            rig.ControlRoom = 0;
            Learn(&rig, Host(10, 0, 0, 2), g_peerLink);
        } else {
            NetNeighborCacheFlushInterface(rig.Cache, &rig.Eth);
        }
        CHECK(!rig.SendFromCompletion && rig.CompletionSendStatus == OS_EINVALPARAMS);
        CHECK(atomic_load(&NetTestErrorLines) == 1 && rig.Ended[31] == 0);
        CHECK_STATUS(OS_EINPROGRESS, Send(&rig, Host(10, 0, 0, 3), 5, 100));
        Stop(&rig);
    }
}

int
main(void)
{
    TestKnownNeighbor();
    TestUnknownNeighbor();
    TestWaitingFrameWithoutChecksum();
    TestFullQueue();
    TestNoRoomAtAnswer();
    TestQueueEndsWithoutAnswer();
    TestCheckedNeighborDoesNotQueue();
    TestBusy();
    TestFailures();
    TestRefusedCommit();
    TestDroppedWaitingFrame();
    TestGroupAddresses();
    TestChecks();
    TestCompletionMayNotSend();
    printf("output_send_test: ok\n");
    return 0;
}
