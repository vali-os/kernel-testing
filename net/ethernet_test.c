/**
 * Host tests for Ethernet decoding, EtherType dispatch and frame building.
 */

#include "net_test.h"
#include "link/ethernet.h"
#include "packet/packet-private.h"

static NetPacketContext_t*
NewContext(void)
{
    NetPacketConfig_t   config = {
        .MaxPackets = 16,
        .MaxExternal = 4,
        .MaxPacketBytes = 4096,
        .BlockPoolCount = 2,
        .BlockPools = { { 128, 16 }, { 2048, 4 } }
    };
    NetPacketContext_t* context;
    CHECK_OK(NetPacketContextCreate(&config, &context));
    return context;
}

static void
CheckPoolsFull(
    NetPacketContext_t* context)
{
    CHECK(context->Stats.PacketsInUse == 0);
    CHECK(context->Stats.InternalBlocksInUse == 0);
}

// Builds a frame with the given type field. The payload fills out the length.
static void
MakeFrame(
    uint8_t* frame,
    uint32_t length,
    uint16_t etherType)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        frame[i] = (uint8_t)(0xA0 + i);
    }
    if (length >= NET_ETHERNET_HEADER_SIZE) {
        frame[12] = (uint8_t)(etherType >> 8);
        frame[13] = (uint8_t)etherType;
    }
}

// Makes a sealed packet that stores the frame as two slices, split at cut.
static NetPacketRef_t
SealedFrame(
    NetPacketContext_t* context,
    const uint8_t*      frame,
    uint32_t            length,
    uint32_t            cut)
{
    NetPacketRef_t head = NET_PACKET_REF_INVALID;
    NetPacketRef_t tail = NET_PACKET_REF_INVALID;
    NetPacketRef_t joined = NET_PACKET_REF_INVALID;

    CHECK_OK(NetPacketCreate(context, 0, &head));
    CHECK_OK(NetPacketAppendCopy(context, &head, frame, cut));
    CHECK_OK(NetPacketSeal(context, &head));
    CHECK_OK(NetPacketCreate(context, 0, &tail));
    CHECK_OK(NetPacketAppendCopy(context, &tail, frame + cut, length - cut));
    CHECK_OK(NetPacketSeal(context, &tail));
    CHECK_OK(NetPacketCreate(context, 0, &joined));
    CHECK_OK(NetPacketAppendRange(context, &joined, &head, 0, cut));
    CHECK_OK(NetPacketAppendRange(context, &joined, &tail, 0, length - cut));
    CHECK_OK(NetPacketSeal(context, &joined));
    CHECK_OK(NetPacketRelease(context, &head));
    CHECK_OK(NetPacketRelease(context, &tail));
    return joined;
}

static void
TestDecodeAcrossEverySplit(void)
{
    NetPacketContext_t* context = NewContext();
    uint8_t             frame[60];
    uint32_t            cut;

    MakeFrame(frame, sizeof(frame), NET_ETHERTYPE_IPV4);
    for (cut = 0; cut <= sizeof(frame); cut++) {
        NetPacketRef_t      packet = SealedFrame(context, frame, sizeof(frame), cut);
        NetEthernetHeader_t header;
        enum NetEthernetDrop reason;

        CHECK_OK(NetEthernetDecode(context, &packet, &header, &reason));
        CHECK(reason == NET_ETHERNET_DROP_NONE);
        CHECK(memcmp(header.Destination, frame, 6) == 0);
        CHECK(memcmp(header.Source, frame + 6, 6) == 0);
        CHECK(header.EtherType == NET_ETHERTYPE_IPV4);
        // Trailing padding stays in the payload range for the IP parser to cut.
        CHECK(header.PayloadOffset == 14 && header.PayloadLength == sizeof(frame) - 14);
        CHECK_OK(NetPacketRelease(context, &packet));
    }
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestRejectedFrames(void)
{
    NetPacketContext_t* context = NewContext();
    uint8_t             frame[64];
    uint32_t            length;
    uint32_t            i;
    uint16_t            framing[] = { 0x0000, 0x002E, 0x05DC, 0x05FF,
                                      NET_ETHERTYPE_VLAN, NET_ETHERTYPE_VLAN_STAG, NET_ETHERTYPE_VLAN_LEGACY };

    for (length = 0; length < NET_ETHERNET_HEADER_SIZE; length++) {
        NetPacketRef_t       packet = SealedFrame(context, frame, length, length / 2);
        NetEthernetHeader_t  header;
        enum NetEthernetDrop reason;

        MakeFrame(frame, length, 0);
        CHECK_STATUS(OS_EPROTOCOL, NetEthernetDecode(context, &packet, &header, &reason));
        CHECK(reason == NET_ETHERNET_DROP_TRUNCATED_ETHERNET);
        CHECK_OK(NetPacketRelease(context, &packet));
    }

    for (i = 0; i < sizeof(framing) / sizeof(framing[0]); i++) {
        NetPacketRef_t       packet;
        NetEthernetHeader_t  header;
        enum NetEthernetDrop reason;

        MakeFrame(frame, sizeof(frame), framing[i]);
        packet = SealedFrame(context, frame, sizeof(frame), 13);
        CHECK_STATUS(OS_EPROTOCOL, NetEthernetDecode(context, &packet, &header, &reason));
        CHECK(reason == NET_ETHERNET_DROP_UNSUPPORTED_FRAMING);
        CHECK_OK(NetPacketRelease(context, &packet));
    }

    // 0x0600 is the first value that is an EtherType.
    {
        NetPacketRef_t       packet;
        NetEthernetHeader_t  header;
        enum NetEthernetDrop reason;

        MakeFrame(frame, sizeof(frame), NET_ETHERTYPE_MINIMUM);
        packet = SealedFrame(context, frame, sizeof(frame), 20);
        CHECK_OK(NetEthernetDecode(context, &packet, &header, &reason));
        CHECK_OK(NetPacketRelease(context, &packet));
    }
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

typedef struct HandlerState {
    uint32_t            Calls;
    uint64_t            LastNow;
    uint16_t            LastEtherType;
    uint32_t            LastPayloadLength;
    bool                Consume;
    NetPacketMetadata_t Metadata;
} HandlerState_t;

static void
Handler(
    void*                      context,
    uint64_t                   now,
    NetPacketContext_t*        packets,
    NetPacketRef_t*            packet,
    const NetEthernetHeader_t* header)
{
    HandlerState_t* state = context;

    state->Calls++;
    state->LastNow = now;
    state->LastEtherType = header->EtherType;
    state->LastPayloadLength = header->PayloadLength;
    CHECK_OK(NetPacketGetMetadata(packets, packet, &state->Metadata));
    if (state->Consume) {
        CHECK_OK(NetPacketRelease(packets, packet));
    }
}

static void
CheckAccounting(
    const NetEthernetDispatcher_t* dispatcher)
{
    uint64_t dropped = 0;
    uint32_t i;

    for (i = 0; i < NET_ETHERNET_DROP_COUNT; i++) {
        dropped += dispatcher->Dropped[i];
    }
    CHECK(dispatcher->Received == dispatcher->Delivered + dropped);
}

static void
TestDispatch(void)
{
    NetPacketContext_t*     context = NewContext();
    NetEthernetDispatcher_t dispatcher;
    HandlerState_t          state = { .Consume = true };
    uint8_t                 frame[64];
    NetPacketRef_t          packet;
    NetPacketRef_t          stale;

    NetEthernetDispatcherInit(&dispatcher, context);

    // Without handlers, ARP, IP and unknown types are counted and dropped.
    MakeFrame(frame, sizeof(frame), NET_ETHERTYPE_IPV4);
    packet = SealedFrame(context, frame, sizeof(frame), 7);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
    CHECK(!NetPacketRefIsValid(&packet));
    MakeFrame(frame, sizeof(frame), NET_ETHERTYPE_ARP);
    packet = SealedFrame(context, frame, sizeof(frame), 7);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
    MakeFrame(frame, sizeof(frame), NET_ETHERTYPE_IPV6);
    packet = SealedFrame(context, frame, sizeof(frame), 7);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
    MakeFrame(frame, sizeof(frame), 0x88B5);
    packet = SealedFrame(context, frame, sizeof(frame), 7);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
    CHECK(dispatcher.Dropped[NET_ETHERNET_DROP_UNSUPPORTED_ETHERTYPE] == 4);
    CHECK(dispatcher.Delivered == 0);
    CheckAccounting(&dispatcher);
    CheckPoolsFull(context);

    // Registration rules.
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetRegister(&dispatcher, NET_ETHERTYPE_VLAN, Handler, &state));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetRegister(&dispatcher, 0x0100, Handler, &state));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetRegister(&dispatcher, NET_ETHERTYPE_ARP, NULL, &state));
    CHECK_OK(NetEthernetRegister(&dispatcher, NET_ETHERTYPE_ARP, Handler, &state));
    CHECK_STATUS(OS_EEXISTS, NetEthernetRegister(&dispatcher, NET_ETHERTYPE_ARP, Handler, &state));
    CHECK_OK(NetEthernetRegister(&dispatcher, 0x1001, Handler, &state));
    CHECK_OK(NetEthernetRegister(&dispatcher, 0x1002, Handler, &state));
    CHECK_OK(NetEthernetRegister(&dispatcher, 0x1003, Handler, &state));
    CHECK_STATUS(OS_EBUSY, NetEthernetRegister(&dispatcher, 0x1004, Handler, &state));

    // A registered handler gets the frame with its link layer recorded.
    MakeFrame(frame, sizeof(frame), NET_ETHERTYPE_ARP);
    packet = SealedFrame(context, frame, sizeof(frame), 20);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
    CHECK(state.Calls == 1 && state.LastEtherType == NET_ETHERTYPE_ARP);
    CHECK(state.LastPayloadLength == sizeof(frame) - 14);
    CHECK(state.Metadata.Layers[NET_PACKET_LAYER_LINK].Valid);
    CHECK(state.Metadata.Layers[NET_PACKET_LAYER_LINK].Length == sizeof(frame));
    // An EtherType is a dispatch value, not proof of a valid network header.
    CHECK(!state.Metadata.Layers[NET_PACKET_LAYER_NETWORK].Valid);
    CHECK(dispatcher.Delivered == 1);
    CheckPoolsFull(context);

    // A handler that forgets the packet does not leak it.
    state.Consume = false;
    packet = SealedFrame(context, frame, sizeof(frame), 20);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
    CHECK(!NetPacketRefIsValid(&packet));
    CHECK(dispatcher.HandlerLeaks == 1);
    CheckPoolsFull(context);

    // Malformed frames are counted by their own reason.
    CHECK_OK(NetPacketCreate(context, 0, &packet));
    CHECK_OK(NetPacketAppendCopy(context, &packet, frame, 5));
    CHECK_OK(NetPacketSeal(context, &packet));
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
    MakeFrame(frame, sizeof(frame), 0x0010);
    packet = SealedFrame(context, frame, sizeof(frame), 20);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
    CHECK(dispatcher.Dropped[NET_ETHERNET_DROP_TRUNCATED_ETHERNET] == 1);
    CHECK(dispatcher.Dropped[NET_ETHERNET_DROP_UNSUPPORTED_FRAMING] == 1);
    CheckAccounting(&dispatcher);

    // A stale packet is not ours to touch, and nothing is counted.
    packet = SealedFrame(context, frame, sizeof(frame), 20);
    stale = packet;
    CHECK_OK(NetPacketRelease(context, &packet));
    {
        uint64_t received = dispatcher.Received;
        CHECK_STATUS(OS_ENOENT, NetEthernetDispatch(&dispatcher, &stale, 0));
        CHECK(dispatcher.Received == received);
    }
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestReleaseFailureIsVisible(void)
{
    NetPacketContext_t*     context = NewContext();
    NetEthernetDispatcher_t dispatcher;
    uint8_t                 frame[40];
    NetPacketRef_t          packet;
    uint32_t                slot;

    NetEthernetDispatcherInit(&dispatcher, context);
    MakeFrame(frame, sizeof(frame), NET_ETHERTYPE_IPV4);
    packet = SealedFrame(context, frame, sizeof(frame), 0);
    slot = context->Packets[packet.Slot].Slices[0].Storage;

    // The drop is counted, and the failed release is neither hidden nor retried.
    context->Storage[slot].References = 0;
    CHECK_STATUS(OS_EUNKNOWN, NetEthernetDispatch(&dispatcher, &packet, 0));
    CHECK(dispatcher.ReleaseFailures == 1);
    CHECK(dispatcher.Dropped[NET_ETHERNET_DROP_UNSUPPORTED_ETHERTYPE] == 1);
    CHECK(NetPacketRefIsValid(&packet));

    context->Storage[slot].References = 1;
    CHECK_OK(NetPacketRelease(context, &packet));
    CHECK_OK(NetPacketContextDestroy(context));
}

// Random frames must never escape their checked range, and each is released.
static void
TestMalformedFuzz(void)
{
    NetPacketContext_t*     context = NewContext();
    NetEthernetDispatcher_t dispatcher;
    HandlerState_t          state = { .Consume = true };
    uint8_t                 frame[96];
    uint64_t                random = 5;
    uint32_t                round;
    uint32_t                i;

    NetEthernetDispatcherInit(&dispatcher, context);
    CHECK_OK(NetEthernetRegister(&dispatcher, NET_ETHERTYPE_IPV4, Handler, &state));
    for (round = 0; round < 5000; round++) {
        uint32_t       length = NetTestRandom(&random) % sizeof(frame);
        NetPacketRef_t packet;

        for (i = 0; i < length; i++) {
            frame[i] = (uint8_t)NetTestRandom(&random);
        }
        // Bias towards interesting type fields.
        if (length >= NET_ETHERNET_HEADER_SIZE && NetTestRandom(&random) % 2 == 0) {
            static const uint16_t types[] = { NET_ETHERTYPE_IPV4, NET_ETHERTYPE_ARP, 0x05FF, 0x0600, 0x8100 };
            uint16_t type = types[NetTestRandom(&random) % 5];
            frame[12] = (uint8_t)(type >> 8);
            frame[13] = (uint8_t)type;
        }

        if (length == 0) {
            // A zero-length packet has no slices at all.
            CHECK_OK(NetPacketCreate(context, 0, &packet));
            CHECK_OK(NetPacketSeal(context, &packet));
        } else {
            packet = SealedFrame(context, frame, length, NetTestRandom(&random) % (length + 1));
        }
        CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 0));
        CHECK(!NetPacketRefIsValid(&packet));
        CheckAccounting(&dispatcher);
    }
    CHECK(dispatcher.Received == 5000);
    CHECK(dispatcher.ReleaseFailures == 0);
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

// Several EtherTypes are registered together or not at all, and the handler
// is given the time of the dispatch.
static void
TestRegisterAll(void)
{
    NetPacketContext_t*     context = NewContext();
    NetEthernetDispatcher_t dispatcher;
    HandlerState_t          state = { .Consume = true };
    uint8_t                 frame[64];
    NetPacketRef_t          packet;

    NetEthernetDispatcherInit(&dispatcher, context);
    CHECK_OK(NetEthernetRegisterAll(&dispatcher, (uint16_t[]) { 0x1001, 0x1002 }, 2, Handler, &state));
    CHECK(dispatcher.HandlerCount == 2);

    // An empty list needs nothing, not even a handler.
    CHECK_OK(NetEthernetRegisterAll(&dispatcher, NULL, 0, NULL, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetRegisterAll(&dispatcher, (uint16_t[]) { 0x1003 }, 1, NULL, &state));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetRegisterAll(&dispatcher, NULL, 1, Handler, &state));

    // One type that cannot be registered refuses the whole list: a type that
    // has a handler, a type that is in the list twice, a value that is not a
    // protocol, and a list that is longer than the room that is left.
    CHECK_STATUS(OS_EEXISTS, NetEthernetRegisterAll(&dispatcher, (uint16_t[]) { 0x1005, 0x1001 }, 2, Handler, &state));
    CHECK_STATUS(OS_EEXISTS, NetEthernetRegisterAll(&dispatcher, (uint16_t[]) { 0x1005, 0x1005 }, 2, Handler, &state));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetRegisterAll(&dispatcher, (uint16_t[]) { 0x1005, 0x0100 }, 2, Handler, &state));
    CHECK_STATUS(OS_EBUSY, NetEthernetRegisterAll(&dispatcher, (uint16_t[]) { 0x1005, 0x1006, 0x1007 }, 3, Handler, &state));
    CHECK(dispatcher.HandlerCount == 2);

    // Nothing of the refused lists was registered, so 0x1005 is still free.
    MakeFrame(frame, sizeof(frame), 0x1005);
    packet = SealedFrame(context, frame, sizeof(frame), 20);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 111));
    CHECK(state.Calls == 0 && dispatcher.Dropped[NET_ETHERNET_DROP_UNSUPPORTED_ETHERTYPE] == 1);
    CHECK_OK(NetEthernetRegisterAll(&dispatcher, (uint16_t[]) { 0x1005, 0x1006 }, 2, Handler, &state));
    CHECK(dispatcher.HandlerCount == 4);

    packet = SealedFrame(context, frame, sizeof(frame), 20);
    CHECK_OK(NetEthernetDispatch(&dispatcher, &packet, 222));
    CHECK(state.Calls == 1 && state.LastEtherType == 0x1005 && state.LastNow == 222);
    CheckAccounting(&dispatcher);
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

/**
 * Frame building.
 */

static const uint8_t g_destination[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 9 };
static const uint8_t g_source[NET_MAC_SIZE] = { 2, 0, 0, 0, 0, 1 };

static NetPacketContext_t*
NewContextWith(
    const NetPacketConfig_t* config)
{
    NetPacketContext_t* context;
    CHECK_OK(NetPacketContextCreate(config, &context));
    return context;
}

// Fills bytes with a pattern that starts at seed, so a misplaced byte shows.
static void
FillPattern(
    uint8_t* bytes,
    uint32_t length,
    uint8_t  seed)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)(seed + i * 3);
    }
}

// Makes a sealed packet that holds length pattern bytes in one slice.
static NetPacketRef_t
SealedPayload(
    NetPacketContext_t* context,
    const uint8_t*      bytes,
    uint32_t            length)
{
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;

    CHECK_OK(NetPacketCreate(context, 0, &packet));
    CHECK_OK(NetPacketAppendCopy(context, &packet, bytes, length));
    CHECK_OK(NetPacketSeal(context, &packet));
    return packet;
}

// Writes the frame the builder must make, with code of its own, and returns
// its length.
static uint32_t
ExpectedFrame(
    uint8_t*       frame,
    uint16_t       etherType,
    const uint8_t* header,
    uint32_t       headerLength,
    const uint8_t* payload,
    uint32_t       payloadLength)
{
    uint32_t length = 14 + headerLength + payloadLength;

    memset(frame, 0, 256);
    memcpy(&frame[0], g_destination, 6);
    memcpy(&frame[6], g_source, 6);
    frame[12] = (uint8_t)(etherType >> 8);
    frame[13] = (uint8_t)etherType;
    memcpy(&frame[14], header, headerLength);
    if (payloadLength != 0) {
        memcpy(&frame[14 + headerLength], payload, payloadLength);
    }
    return length < 60 ? 60 : length;
}

static void
CheckBytes(
    NetPacketContext_t*   context,
    const NetPacketRef_t* packet,
    const uint8_t*        expected,
    uint32_t              length)
{
    uint8_t  bytes[256];
    uint32_t actual;

    CHECK_OK(NetPacketGetLength(context, packet, &actual));
    CHECK(actual == length);
    CHECK_OK(NetPacketCopyTo(context, packet, 0, length, bytes, sizeof(bytes)));
    CHECK(memcmp(bytes, expected, length) == 0);
}

static NetEthernetFrameInput_t
FrameOf(
    const uint8_t*        header,
    uint32_t              headerLength,
    const NetPacketRef_t* payload,
    uint32_t              payloadLength)
{
    return (NetEthernetFrameInput_t) {
        .Class = NET_PACKET_CLASS_DATA,
        .Destination = g_destination,
        .Source = g_source,
        .EtherType = NET_ETHERTYPE_IPV4,
        .Header = header,
        .HeaderLength = headerLength,
        .Payload = payload,
        .PayloadOffset = 0,
        .PayloadLength = payloadLength
    };
}

// Frames below, at and above the shortest Ethernet frame, with a payload. The
// payload is referenced, and only the headers and the padding are copied.
static void
TestBuildWithPayload(void)
{
    NetPacketContext_t* context = NewContext();
    uint8_t             header[20];
    uint8_t             payloadBytes[128];
    uint8_t             expected[256];
    uint32_t            sizes[] = { 0, 4, 25, 26, 27, 100 };
    uint32_t            i;

    FillPattern(header, sizeof(header), 0x40);
    FillPattern(payloadBytes, sizeof(payloadBytes), 0x80);
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        NetPacketRef_t          payload = SealedPayload(context, payloadBytes, sizes[i]);
        NetPacketRef_t          frame = NET_PACKET_REF_INVALID;
        NetEthernetFrameInput_t parts = FrameOf(header, sizeof(header), &payload, sizes[i]);
        NetPacketStats_t        before;
        NetPacketStats_t        after;
        uint32_t                linkHeaderSize = 0;
        uint32_t                length;
        uint32_t                padding;

        length = ExpectedFrame(expected, NET_ETHERTYPE_IPV4, header, sizeof(header), payloadBytes, sizes[i]);
        padding = length - (14 + 20 + sizes[i]);
        NetPacketGetStats(context, &before);
        CHECK_OK(NetEthernetBuildFrame(context, &parts, &frame, &linkHeaderSize));
        NetPacketGetStats(context, &after);
        CHECK(linkHeaderSize == NET_ETHERNET_HEADER_SIZE);
        CheckBytes(context, &frame, expected, length);

        // The headers are one copy, and the padding after a payload another.
        // A frame without payload bytes gets its padding with the headers.
        CHECK(after.CopiedBytes - before.CopiedBytes == 14 + 20 + padding);
        CHECK(after.CopyOperations - before.CopyOperations == (padding != 0 && sizes[i] != 0 ? 2u : 1u));
        if (sizes[i] != 0) {
            CHECK(context->Packets[frame.Slot].Slices[1].Storage == context->Packets[payload.Slot].Slices[0].Storage);
        }

        // The frame keeps its bytes when the payload is released first.
        CHECK_OK(NetPacketRelease(context, &payload));
        CheckBytes(context, &frame, expected, length);
        CHECK_OK(NetPacketRelease(context, &frame));
    }

    // A range of the payload, not the whole of it.
    {
        NetPacketRef_t          payload = SealedPayload(context, payloadBytes, 100);
        NetPacketRef_t          frame = NET_PACKET_REF_INVALID;
        NetEthernetFrameInput_t parts = FrameOf(header, sizeof(header), &payload, 30);
        uint32_t                linkHeaderSize = 0;
        uint32_t                length;

        parts.PayloadOffset = 50;
        length = ExpectedFrame(expected, NET_ETHERTYPE_IPV4, header, sizeof(header), &payloadBytes[50], 30);
        CHECK_OK(NetEthernetBuildFrame(context, &parts, &frame, &linkHeaderSize));
        CheckBytes(context, &frame, expected, length);
        CHECK_OK(NetPacketRelease(context, &frame));
        CHECK_OK(NetPacketRelease(context, &payload));
    }
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

// Frames without a payload, such as ARP, below, at and above the shortest
// Ethernet frame. The whole frame is one copy.
static void
TestBuildWithoutPayload(void)
{
    NetPacketContext_t* context = NewContext();
    uint8_t             header[NET_ETHERNET_MAX_PROTOCOL_HEADER_SIZE];
    uint8_t             expected[256];
    uint32_t            sizes[] = { 0, 28, 45, 46, 47, NET_ETHERNET_MAX_PROTOCOL_HEADER_SIZE };
    uint32_t            i;

    FillPattern(header, sizeof(header), 0x10);
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        NetPacketRef_t          frame = NET_PACKET_REF_INVALID;
        NetEthernetFrameInput_t parts = FrameOf(header, sizes[i], NULL, 0);
        NetPacketStats_t        before;
        NetPacketStats_t        after;
        uint32_t                linkHeaderSize = 0;
        uint32_t                length;

        parts.EtherType = NET_ETHERTYPE_ARP;
        // Payload is NULL, so these are not read.
        parts.PayloadOffset = 7;
        parts.PayloadLength = 1000;
        length = ExpectedFrame(expected, NET_ETHERTYPE_ARP, header, sizes[i], NULL, 0);
        NetPacketGetStats(context, &before);
        CHECK_OK(NetEthernetBuildFrame(context, &parts, &frame, &linkHeaderSize));
        NetPacketGetStats(context, &after);
        CHECK(linkHeaderSize == NET_ETHERNET_HEADER_SIZE);
        CheckBytes(context, &frame, expected, length);
        CHECK(after.CopyOperations - before.CopyOperations == 1);
        CHECK(after.CopiedBytes - before.CopiedBytes == length);
        CHECK(context->Packets[frame.Slot].SliceCount == 1);
        CHECK_OK(NetPacketRelease(context, &frame));
    }
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

// The frame gets the packet class it was built for.
static void
TestBuildKeepsClass(void)
{
    NetPacketConfig_t   config = {
        .MaxPackets = 8,
        .MaxExternal = 1,
        .MaxPacketBytes = 4096,
        .BlockPoolCount = 1,
        .BlockPools = { { 128, 8 } },
        .ControlPackets = 2,
        .ControlBlocks = { 2 }
    };
    NetPacketContext_t* context = NewContextWith(&config);
    uint8_t             header[28] = { 0 };
    enum NetPacketClass classes[] = { NET_PACKET_CLASS_CONTROL, NET_PACKET_CLASS_DATA };
    uint32_t            i;

    for (i = 0; i < 2; i++) {
        NetPacketRef_t          frame = NET_PACKET_REF_INVALID;
        NetEthernetFrameInput_t parts = FrameOf(header, sizeof(header), NULL, 0);
        NetPacketStats_t        stats;
        enum NetPacketClass     packetClass;
        uint32_t                linkHeaderSize;

        parts.Class = classes[i];
        CHECK_OK(NetEthernetBuildFrame(context, &parts, &frame, &linkHeaderSize));
        CHECK_OK(NetPacketGetClass(context, &frame, &packetClass));
        CHECK(packetClass == classes[i]);
        NetPacketGetStats(context, &stats);
        CHECK(stats.ControlPacketsInUse == (classes[i] == NET_PACKET_CLASS_CONTROL ? 1u : 0u));
        CHECK_OK(NetPacketRelease(context, &frame));
    }
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));
}

// Builds a frame that the packet layer refuses, and checks that the error comes
// back and that only the payload is left in the pools.
static void
CheckRefused(
    NetPacketContext_t*            context,
    const NetEthernetFrameInput_t* parts,
    oserr_t                        expected,
    uint32_t                       packetsBefore,
    uint32_t                       blocksBefore)
{
    NetPacketRef_t frame = NET_PACKET_REF_INVALID;
    uint32_t       linkHeaderSize = 0xFFFF;

    CHECK_STATUS(expected, NetEthernetBuildFrame(context, parts, &frame, &linkHeaderSize));
    CHECK(!NetPacketRefIsValid(&frame));
    CHECK(linkHeaderSize == 0xFFFF);
    CHECK(context->Stats.PacketsInUse == packetsBefore);
    CHECK(context->Stats.InternalBlocksInUse == blocksBefore);
}

// The packet layer refuses at each step of the building: the descriptor, the
// headers, the payload range and the padding. Nothing is left behind.
static void
TestBuildRefusals(void)
{
    NetPacketConfig_t   config = {
        .MaxPackets = 4,
        .MaxExternal = 1,
        .MaxPacketBytes = 4096,
        .BlockPoolCount = 1,
        .BlockPools = { { 128, 2 } }
    };
    NetPacketContext_t*     context;
    NetPacketRef_t          payload;
    NetPacketRef_t          blockers[4];
    NetEthernetFrameInput_t parts;
    uint8_t                 header[NET_ETHERNET_MAX_PROTOCOL_HEADER_SIZE + 1] = { 0 };
    uint8_t                 payloadBytes[16] = { 0 };
    uint32_t                i;

    // A protocol header that is too long is refused before anything is made.
    context = NewContextWith(&config);
    parts = FrameOf(header, sizeof(header), NULL, 0);
    CheckRefused(context, &parts, OS_EINVALPARAMS, 0, 0);

    // No descriptor is free.
    payload = SealedPayload(context, payloadBytes, 4);
    for (i = 0; i < config.MaxPackets - 1; i++) {
        blockers[i] = NET_PACKET_REF_INVALID;
        CHECK_OK(NetPacketCreate(context, 0, &blockers[i]));
    }
    parts = FrameOf(header, 20, &payload, 4);
    CheckRefused(context, &parts, OS_EBUSY, config.MaxPackets, 1);
    for (i = 0; i < config.MaxPackets - 1; i++) {
        CHECK_OK(NetPacketRelease(context, &blockers[i]));
    }

    // No block is free for the headers.
    blockers[0] = NET_PACKET_REF_INVALID;
    CHECK_OK(NetPacketCreate(context, 0, &blockers[0]));
    CHECK_OK(NetPacketAppendCopy(context, &blockers[0], payloadBytes, 1));
    CheckRefused(context, &parts, OS_EBUSY, 2, 2);
    CHECK_OK(NetPacketRelease(context, &blockers[0]));
    CHECK_OK(NetPacketRelease(context, &payload));
    CheckPoolsFull(context);
    CHECK_OK(NetPacketContextDestroy(context));

    // The headers (34 bytes) are more than a packet may hold.
    config.MaxPacketBytes = 30;
    context = NewContextWith(&config);
    payload = SealedPayload(context, payloadBytes, 4);
    parts = FrameOf(header, 20, &payload, 4);
    CheckRefused(context, &parts, OS_EBUFFER, 1, 1);
    CHECK_OK(NetPacketRelease(context, &payload));
    CHECK_OK(NetPacketContextDestroy(context));

    // The headers fit, and the payload range does not.
    config.MaxPacketBytes = 40;
    context = NewContextWith(&config);
    payload = SealedPayload(context, payloadBytes, 10);
    parts = FrameOf(header, 20, &payload, 10);
    CheckRefused(context, &parts, OS_EBUFFER, 1, 1);
    CHECK_OK(NetPacketRelease(context, &payload));
    CHECK_OK(NetPacketContextDestroy(context));

    // The headers and the payload fit, and the padding does not.
    config.MaxPacketBytes = 50;
    context = NewContextWith(&config);
    payload = SealedPayload(context, payloadBytes, 4);
    parts = FrameOf(header, 20, &payload, 4);
    CheckRefused(context, &parts, OS_EBUFFER, 1, 1);
    CHECK_OK(NetPacketRelease(context, &payload));
    CHECK_OK(NetPacketContextDestroy(context));
}

// The header and the message of a link frame are appended to a frame in an
// adapter slot. The slot holds old bytes, and the frame is not filled up to
// the shortest Ethernet frame, which the driver does when it sends.
static void
TestAppendHeaderAndMessage(void)
{
    const uint8_t        destination[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    const uint8_t        source[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
    uint8_t              slot[64];
    uint8_t              bytes[28];
    NetFrame_t           frame;
    NetFrame_t           closed = { 0 };
    NetEthernetMessage_t message;
    uint32_t             i;

    for (i = 0; i < sizeof(bytes); i++) {
        bytes[i] = (uint8_t)(i + 1);
    }

    // The header alone: destination, source and the EtherType in network
    // byte order. Nothing after it is written.
    memset(slot, 0xCC, sizeof(slot));
    CHECK_OK(NetFrameInit(&frame, slot, sizeof(slot), 1));
    CHECK_OK(NetEthernetAppendHeader(&frame, destination, source, NET_ETHERTYPE_IPV4));
    CHECK(NetFrameGetLength(&frame) == NET_ETHERNET_HEADER_SIZE);
    CHECK(memcmp(&slot[0], destination, 6) == 0 && memcmp(&slot[6], source, 6) == 0);
    CHECK(slot[12] == 0x08 && slot[13] == 0x00 && slot[14] == 0xCC);

    // A whole link frame. An ARP message makes a frame of 42 bytes, which
    // stays 42 bytes.
    memset(slot, 0xCC, sizeof(slot));
    CHECK_OK(NetFrameInit(&frame, slot, sizeof(slot), 2));
    message = (NetEthernetMessage_t) {
        .Destination = destination, .Source = source, .EtherType = NET_ETHERTYPE_ARP,
        .Bytes = bytes, .Length = sizeof(bytes)
    };
    CHECK_OK(NetEthernetAppendMessage(&frame, &message));
    CHECK(NetFrameGetLength(&frame) == 42 && 42 < NET_ETHERNET_MIN_FRAME_SIZE);
    CHECK(memcmp(&slot[0], destination, 6) == 0 && memcmp(&slot[6], source, 6) == 0);
    CHECK(slot[12] == 0x08 && slot[13] == 0x06);
    CHECK(memcmp(&slot[14], bytes, sizeof(bytes)) == 0);
    for (i = 42; i < sizeof(slot); i++) {
        CHECK(slot[i] == 0xCC);
    }

    // Refusals. A missing part is refused before the frame changes.
    CHECK_OK(NetFrameInit(&frame, slot, sizeof(slot), 3));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetAppendHeader(&frame, NULL, source, NET_ETHERTYPE_ARP));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetAppendHeader(&frame, destination, NULL, NET_ETHERTYPE_ARP));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetAppendHeader(&closed, destination, source, NET_ETHERTYPE_ARP));
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetAppendMessage(&frame, NULL));
    message.Length = 0;
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetAppendMessage(&frame, &message));
    message.Length = sizeof(bytes);
    message.Bytes = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetAppendMessage(&frame, &message));
    message.Bytes = bytes;
    message.Source = NULL;
    CHECK_STATUS(OS_EINVALPARAMS, NetEthernetAppendMessage(&frame, &message));
    message.Source = source;
    CHECK(NetFrameGetLength(&frame) == 0);

    // A frame that is too small for the header takes nothing. One that only
    // has room for the header keeps it when the message does not fit, which
    // is why the caller aborts the frame on a failure.
    CHECK_OK(NetFrameInit(&frame, slot, NET_ETHERNET_HEADER_SIZE - 1, 4));
    CHECK_STATUS(OS_EBUFFER, NetEthernetAppendHeader(&frame, destination, source, NET_ETHERTYPE_ARP));
    CHECK(NetFrameGetLength(&frame) == 0);
    CHECK_OK(NetFrameInit(&frame, slot, 41, 5));
    CHECK_STATUS(OS_EBUFFER, NetEthernetAppendMessage(&frame, &message));
    CHECK(NetFrameGetLength(&frame) == NET_ETHERNET_HEADER_SIZE);
}

int
main(void)
{
    TestAppendHeaderAndMessage();
    TestDecodeAcrossEverySplit();
    TestRejectedFrames();
    TestDispatch();
    TestRegisterAll();
    TestReleaseFailureIsVisible();
    TestMalformedFuzz();
    TestBuildWithPayload();
    TestBuildWithoutPayload();
    TestBuildKeepsClass();
    TestBuildRefusals();
    printf("ethernet_test: ok\n");
    return 0;
}
