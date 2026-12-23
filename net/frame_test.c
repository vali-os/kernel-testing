/**
 * Host tests for frames that are written straight into an adapter buffer
 * (packet/frame.h). An adapter buffer is not cleared between uses, so every
 * test starts with a buffer full of a pattern byte. The checks make sure that
 * the frame holds only bytes that were written through it, that a refused call
 * changes nothing, and that nothing is written past the limit. The last tests
 * write frames into packet blocks, which hold the bytes of earlier packets in
 * the same way.
 */

#include "net_test.h"
#include "base/packet/frame.h"
#include <ddk/byteorder.h>

// The byte an unused buffer is filled with, standing in for an old frame.
#define STALE 0xa5

// The frame limit of the test buffers, and the bytes after it that no call
// may touch.
#define LIMIT 96
#define GUARD 32

// A test buffer: LIMIT bytes for the frame and GUARD bytes after them.
typedef struct TestBuffer {
    uint8_t Bytes[LIMIT + GUARD];
} TestBuffer_t;

static NetPacketContext_t*
NewContext(void)
{
    NetPacketConfig_t   config = {
        .MaxPackets = 32,
        .MaxExternal = 2,
        .MaxPacketBytes = 1 << 20,
        .BlockPoolCount = 3,
        .BlockPools = { { 64, 64 }, { 512, 64 }, { 16384, 40 } }
    };
    NetPacketContext_t* context;
    CHECK_OK(NetPacketContextCreate(&config, &context));
    return context;
}

// Builds a sealed packet that holds the bytes as two slices, cut at `cut`.
// A cut of zero or length gives a single slice.
static NetPacketRef_t
BuildSplit(
    NetPacketContext_t* context,
    const uint8_t*      data,
    uint32_t            length,
    uint32_t            cut)
{
    NetPacketRef_t packet = NET_PACKET_REF_INVALID;

    // Without headroom the prepended bytes always get a slice of their own.
    CHECK_OK(NetPacketCreate(context, 0, &packet));
    CHECK_OK(NetPacketAppendCopy(context, &packet, data + cut, length - cut));
    CHECK_OK(NetPacketPrependCopy(context, &packet, data, cut));
    CHECK_OK(NetPacketSeal(context, &packet));
    return packet;
}

// Fills a test buffer with the stale pattern and starts a frame in it.
static void
StartFrame(
    TestBuffer_t* buffer,
    NetFrame_t*   frame)
{
    memset(buffer->Bytes, STALE, sizeof(buffer->Bytes));
    CHECK_OK(NetFrameInit(frame, buffer->Bytes, LIMIT, 7));
}

// Checks that the frame holds exactly the expected bytes, and that every byte
// of the buffer after them still has the stale pattern.
static void
CheckFrame(
    const TestBuffer_t* buffer,
    const NetFrame_t*   frame,
    const uint8_t*      expected,
    uint32_t            length)
{
    uint32_t i;

    CHECK(NetFrameGetLength(frame) == length);
    CHECK(NetFrameGetRemaining(frame) == LIMIT - length);
    CHECK(length == 0 || memcmp(buffer->Bytes, expected, length) == 0);
    for (i = length; i < sizeof(buffer->Bytes); i++) {
        CHECK(buffer->Bytes[i] == STALE);
    }
}

// Fills bytes with a sequence that never contains the stale pattern, so a
// stale byte inside a frame is always noticed.
static void
FillSequence(
    uint8_t* bytes,
    uint32_t length,
    uint8_t  seed)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        bytes[i] = (uint8_t)((seed + i) % STALE);
    }
}

static void
TestInit(void)
{
    TestBuffer_t buffer;
    NetFrame_t   frame = { 0 };

    CHECK(!NetFrameIsOpen(NULL));
    CHECK(!NetFrameIsOpen(&frame));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameInit(NULL, buffer.Bytes, LIMIT, 0));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameInit(&frame, NULL, LIMIT, 0));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameInit(&frame, buffer.Bytes, 0, 0));
    CHECK(!NetFrameIsOpen(&frame));

    // A new frame is empty and has no checksum request. Starting it does not
    // write to the buffer.
    StartFrame(&buffer, &frame);
    CHECK(NetFrameIsOpen(&frame));
    CHECK(frame.Record == 7);
    CHECK(NetFrameGetChecksum(&frame)->Start == 0);
    CheckFrame(&buffer, &frame, NULL, 0);
}

static void
TestAppend(void)
{
    TestBuffer_t buffer;
    NetFrame_t   frame;
    uint8_t      bytes[LIMIT + 1];

    FillSequence(bytes, sizeof(bytes), 1);
    StartFrame(&buffer, &frame);

    // Appends follow each other, and only the appended bytes change.
    CHECK_OK(NetFrameAppend(&frame, &bytes[0], 14));
    CheckFrame(&buffer, &frame, bytes, 14);
    CHECK_OK(NetFrameAppend(&frame, &bytes[14], 20));
    CheckFrame(&buffer, &frame, bytes, 34);

    // Nothing is appended for a length of zero, with or without bytes.
    CHECK_OK(NetFrameAppend(&frame, NULL, 0));
    CHECK_OK(NetFrameAppend(&frame, bytes, 0));
    CheckFrame(&buffer, &frame, bytes, 34);

    // An append that crosses the limit copies nothing, not even the part
    // that would fit.
    CHECK_STATUS(OS_EBUFFER, NetFrameAppend(&frame, &bytes[34], LIMIT - 34 + 1));
    CHECK_STATUS(OS_EBUFFER, NetFrameAppend(&frame, &bytes[34], UINT32_MAX));
    CheckFrame(&buffer, &frame, bytes, 34);

    // The frame can be filled up to the limit, and is full after that.
    CHECK_OK(NetFrameAppend(&frame, &bytes[34], LIMIT - 34));
    CheckFrame(&buffer, &frame, bytes, LIMIT);
    CHECK_STATUS(OS_EBUFFER, NetFrameAppend(&frame, &bytes[LIMIT], 1));
    CHECK_OK(NetFrameAppend(&frame, NULL, 0));
    CheckFrame(&buffer, &frame, bytes, LIMIT);
}

static void
TestAppendRefusals(void)
{
    TestBuffer_t buffer;
    NetFrame_t   frame;
    NetFrame_t   closed = { 0 };
    uint8_t      bytes[16];

    FillSequence(bytes, sizeof(bytes), 3);
    StartFrame(&buffer, &frame);
    CHECK_OK(NetFrameAppend(&frame, bytes, 8));

    CHECK_STATUS(OS_EINVALPARAMS, NetFrameAppend(NULL, bytes, 4));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameAppend(&closed, bytes, 4));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameAppend(&frame, NULL, 4));

    // The source may not be the buffer of the frame: not the written part,
    // not the part that is still unused, and not a range that only touches
    // its last byte.
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameAppend(&frame, &buffer.Bytes[0], 4));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameAppend(&frame, &buffer.Bytes[40], 4));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameAppend(&frame, &buffer.Bytes[LIMIT - 1], 4));
    CheckFrame(&buffer, &frame, bytes, 8);

    // Memory right after the limit is not part of the frame buffer.
    memcpy(&buffer.Bytes[LIMIT], bytes, 4);
    CHECK_OK(NetFrameAppend(&frame, &buffer.Bytes[LIMIT], 4));
    CHECK(NetFrameGetLength(&frame) == 12);
    CHECK(memcmp(&buffer.Bytes[8], bytes, 4) == 0);
}

static void
TestAppendPacket(void)
{
    NetPacketContext_t* context = NewContext();
    TestBuffer_t        buffer;
    NetFrame_t          frame;
    NetFrame_t          closed = { 0 };
    NetPacketRef_t      packet;
    NetPacketRef_t      stale;
    NetPacketRef_t      builder = NET_PACKET_REF_INVALID;
    uint8_t             data[80];
    uint8_t             expected[LIMIT];
    uint32_t            cut;

    FillSequence(data, sizeof(data), 9);
    FillSequence(expected, 10, 100);

    // A range arrives in order wherever the packet is cut into slices, also
    // when the range starts and ends inside a slice.
    for (cut = 0; cut <= sizeof(data); cut++) {
        packet = BuildSplit(context, data, sizeof(data), cut);

        StartFrame(&buffer, &frame);
        CHECK_OK(NetFrameAppend(&frame, expected, 10));
        CHECK_OK(NetFrameAppendPacket(context, &frame, &packet, 5, 70));
        memcpy(&expected[10], &data[5], 70);
        CheckFrame(&buffer, &frame, expected, 80);

        // A second range follows the first one.
        CHECK_OK(NetFrameAppendPacket(context, &frame, &packet, 0, 16));
        memcpy(&expected[80], &data[0], 16);
        CheckFrame(&buffer, &frame, expected, LIMIT);
        CHECK_OK(NetPacketRelease(context, &packet));
    }

    packet = BuildSplit(context, data, sizeof(data), 33);
    StartFrame(&buffer, &frame);
    CHECK_OK(NetFrameAppend(&frame, expected, 30));

    // A range that passes the limit or the packet copies nothing.
    CHECK_STATUS(OS_EBUFFER, NetFrameAppendPacket(context, &frame, &packet, 0, LIMIT - 30 + 1));
    CHECK_STATUS(OS_EBUFFER, NetFrameAppendPacket(context, &frame, &packet, 70, 11));
    CHECK_STATUS(OS_EBUFFER, NetFrameAppendPacket(context, &frame, &packet, 81, 0));
    CHECK_STATUS(OS_EBUFFER, NetFrameAppendPacket(context, &frame, &packet, UINT32_MAX, 2));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameAppendPacket(context, &closed, &packet, 0, 4));
    CheckFrame(&buffer, &frame, expected, 30);

    // An empty range changes nothing.
    CHECK_OK(NetFrameAppendPacket(context, &frame, &packet, 80, 0));
    CheckFrame(&buffer, &frame, expected, 30);

    // Only a sealed packet can be read. A builder and a released packet are
    // refused.
    CHECK_OK(NetPacketCreate(context, 0, &builder));
    CHECK_OK(NetPacketAppendCopy(context, &builder, data, 8));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameAppendPacket(context, &frame, &builder, 0, 8));
    CHECK_OK(NetPacketRelease(context, &builder));
    stale = packet;
    CHECK_OK(NetPacketRelease(context, &packet));
    CHECK_STATUS(OS_ENOENT, NetFrameAppendPacket(context, &frame, &stale, 0, 8));
    CheckFrame(&buffer, &frame, expected, 30);

    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestChecksumRequest(void)
{
    TestBuffer_t              buffer;
    NetFrame_t                frame;
    NetFrame_t                closed = { 0 };
    const NetFrameChecksum_t* checksum;
    uint8_t                   headers[42];

    FillSequence(headers, sizeof(headers), 50);
    StartFrame(&buffer, &frame);

    // The checksum field must be written before it is named. With 34 bytes
    // of link and IP header, a UDP header starts at 34 and has its checksum
    // field at 40 and 41.
    CHECK_STATUS(OS_EBUFFER, NetFrameSetChecksum(&frame, 34, 6, true));
    CHECK_OK(NetFrameAppend(&frame, headers, 41));
    CHECK_STATUS(OS_EBUFFER, NetFrameSetChecksum(&frame, 34, 6, true));
    CHECK_OK(NetFrameAppend(&frame, &headers[41], 1));

    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSetChecksum(NULL, 34, 6, true));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSetChecksum(&closed, 34, 6, true));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSetChecksum(&frame, 0, 6, true));
    CHECK_STATUS(OS_EBUFFER, NetFrameSetChecksum(&frame, 34, 7, true));
    CHECK_STATUS(OS_EBUFFER, NetFrameSetChecksum(&frame, 43, 0, true));
    CHECK_STATUS(OS_EBUFFER, NetFrameSetChecksum(&frame, UINT32_MAX, 6, true));
    CHECK_STATUS(OS_EBUFFER, NetFrameSetChecksum(&frame, 34, UINT32_MAX, true));
    CHECK(NetFrameGetChecksum(&frame)->Start == 0);

    CHECK_OK(NetFrameSetChecksum(&frame, 34, 6, true));
    checksum = NetFrameGetChecksum(&frame);
    CHECK(checksum->Start == 34 && checksum->Offset == 6 && checksum->Udp);

    // A frame takes one request, and a refused one leaves the first in place.
    CHECK_STATUS(OS_EEXISTS, NetFrameSetChecksum(&frame, 14, 10, false));
    checksum = NetFrameGetChecksum(&frame);
    CHECK(checksum->Start == 34 && checksum->Offset == 6 && checksum->Udp);

    // The request does not touch the bytes of the frame.
    CheckFrame(&buffer, &frame, headers, sizeof(headers));
}

// Builds one UDP datagram the way the stack will: the headers are appended
// one after the other and the payload comes from a packet. The result must
// equal a frame that was put together in plain memory.
static void
TestWholeFrame(void)
{
    NetPacketContext_t* context = NewContext();
    TestBuffer_t        buffer;
    NetFrame_t          frame;
    NetPacketRef_t      payload;
    uint8_t             reference[LIMIT];
    uint8_t             payloadBytes[50];
    uint32_t            udpStart;

    // 14 bytes of Ethernet header, 20 of IPv4, 8 of UDP and 50 of payload.
    FillSequence(reference, 42, 60);
    FillSequence(payloadBytes, sizeof(payloadBytes), 120);
    memcpy(&reference[42], payloadBytes, sizeof(payloadBytes));
    // The IPv4 header checksum is at offset 10 of the IP header.
    DDKWriteBe16(&reference[14 + 10], 0x1234);
    payload = BuildSplit(context, payloadBytes, sizeof(payloadBytes), 21);

    StartFrame(&buffer, &frame);
    CHECK_OK(NetFrameAppend(&frame, &reference[0], 14));
    CHECK_OK(NetFrameAppend(&frame, &reference[14], 20));
    udpStart = NetFrameGetLength(&frame);
    CHECK(udpStart == 34);
    CHECK_OK(NetFrameAppend(&frame, &reference[34], 8));
    CHECK_OK(NetFrameSetChecksum(&frame, udpStart, 6, true));
    CHECK_OK(NetFrameAppendPacket(context, &frame, &payload, 0, sizeof(payloadBytes)));

    CheckFrame(&buffer, &frame, reference, 92);
    CHECK(NetFrameGetChecksum(&frame)->Start == 34);

    CHECK_OK(NetPacketRelease(context, &payload));
    CHECK_OK(NetPacketContextDestroy(context));
}

/**
 * Frames in a packet block (NetFrameOpenPacket and NetFrameSealPacket).
 */

// Block sizes and counts of the contexts below.
#define SMALL_BLOCK  64
#define FRAME_BLOCK  2048
#define FRAME_BLOCKS 3

// Creates a context with few blocks, so a test can use them up. One block of
// the larger pool and one descriptor are set aside for control packets.
static NetPacketContext_t*
NewBlockContext(void)
{
    NetPacketConfig_t   config = {
        .MaxPackets = 8,
        .MaxExternal = 2,
        .MaxPacketBytes = 4096,
        .BlockPoolCount = 2,
        .BlockPools = { { SMALL_BLOCK, 2 }, { FRAME_BLOCK, FRAME_BLOCKS } },
        .ControlPackets = 1,
        .ControlBlocks = { 0, 1 }
    };
    NetPacketContext_t* context;
    CHECK_OK(NetPacketContextCreate(&config, &context));
    return context;
}

// Checks that nothing of a context is in use and that it found no fault, and
// frees it.
static void
FreeBlockContext(
    NetPacketContext_t* context)
{
    NetPacketStats_t stats;

    NetPacketGetStats(context, &stats);
    CHECK(stats.PacketsInUse == 0 && stats.InternalBlocksInUse == 0 && stats.InternalBytesInUse == 0);
    CHECK(stats.Faults == 0 && !NetPacketContextIsFaulted(context));
    CHECK_OK(NetPacketContextDestroy(context));
}

// Fills every block of the larger pool that data may use with the stale pattern.
static void
DirtyBlocks(
    NetPacketContext_t* context)
{
    NetPacketRef_t     packets[FRAME_BLOCKS - 1] = { 0 };
    NetFrameChecksum_t checksum;
    NetFrame_t         frame;
    uint8_t            stale[FRAME_BLOCK];
    uint32_t           i;

    memset(stale, STALE, sizeof(stale));
    for (i = 0; i < FRAME_BLOCKS - 1; i++) {
        CHECK_OK(NetFrameOpenPacket(context, FRAME_BLOCK, &frame, &packets[i]));
        CHECK_OK(NetFrameAppend(&frame, stale, sizeof(stale)));
        CHECK_OK(NetFrameSealPacket(context, &frame, &packets[i], &checksum));
    }
    for (i = 0; i < FRAME_BLOCKS - 1; i++) {
        CHECK_OK(NetPacketRelease(context, &packets[i]));
    }
}

// Writes the headers and the payload of a UDP frame, with a checksum request.
// It cannot tell which kind of buffer the frame is in.
static void
WriteUdpFrame(
    NetPacketContext_t*   context,
    NetFrame_t*           frame,
    const uint8_t*        headers,
    const NetPacketRef_t* payload,
    uint32_t              payloadLength)
{
    CHECK_OK(NetFrameAppend(frame, &headers[0], 14));
    CHECK_OK(NetFrameAppend(frame, &headers[14], 20));
    CHECK_OK(NetFrameAppend(frame, &headers[34], 8));
    CHECK_OK(NetFrameSetChecksum(frame, 34, 6, true));
    CHECK_OK(NetFrameAppendPacket(context, frame, payload, 0, payloadLength));
}

// The same code writes the same frame into an adapter buffer and into a packet
// block. The bytes, the length and the checksum request are equal.
static void
TestBlockFrameEqualsAdapterFrame(void)
{
    static const uint32_t payloadLengths[] = { 0, 1, 50, 1000, 1472 };
    NetPacketContext_t*   context = NewContext();
    NetFrameChecksum_t    checksum;
    NetPacketRef_t        payload;
    NetPacketRef_t        packet;
    NetFrame_t            adapterFrame;
    NetFrame_t            blockFrame;
    uint8_t               adapter[1514 + GUARD];
    uint8_t               copy[1514];
    uint8_t               headers[42];
    uint8_t               payloadBytes[1472];
    uint32_t              length;
    uint32_t              packetLength;
    uint32_t              i;

    FillSequence(headers, sizeof(headers), 60);
    FillSequence(payloadBytes, sizeof(payloadBytes), 120);
    for (i = 0; i < sizeof(payloadLengths) / sizeof(payloadLengths[0]); i++) {
        payload = BuildSplit(context, payloadBytes, payloadLengths[i], payloadLengths[i] / 3);
        packet = NET_PACKET_REF_INVALID;
        memset(adapter, STALE, sizeof(adapter));
        CHECK_OK(NetFrameInit(&adapterFrame, adapter, 1514, 7));
        CHECK_OK(NetFrameOpenPacket(context, 1514, &blockFrame, &packet));
        CHECK(NetFrameGetLength(&blockFrame) == 0 && NetFrameGetRemaining(&blockFrame) == 1514);
        WriteUdpFrame(context, &adapterFrame, headers, &payload, payloadLengths[i]);
        WriteUdpFrame(context, &blockFrame, headers, &payload, payloadLengths[i]);

        length = NetFrameGetLength(&adapterFrame);
        CHECK(length == 42 + payloadLengths[i] && NetFrameGetLength(&blockFrame) == length);
        CHECK_OK(NetFrameSealPacket(context, &blockFrame, &packet, &checksum));
        CHECK(!NetFrameIsOpen(&blockFrame));
        CHECK(checksum.Start == NetFrameGetChecksum(&adapterFrame)->Start && checksum.Start == 34);
        CHECK(checksum.Offset == NetFrameGetChecksum(&adapterFrame)->Offset && checksum.Offset == 6);
        CHECK(checksum.Udp && NetFrameGetChecksum(&adapterFrame)->Udp);
        CHECK_OK(NetPacketGetLength(context, &packet, &packetLength));
        CHECK(packetLength == length);
        CHECK_OK(NetPacketCopyTo(context, &packet, 0, length, copy, sizeof(copy)));
        CHECK(memcmp(copy, adapter, length) == 0);

        // The sealed packet can be written into another frame, as one that
        // leaves a queue is.
        memset(adapter, STALE, sizeof(adapter));
        CHECK_OK(NetFrameInit(&adapterFrame, adapter, 1514, 8));
        CHECK_OK(NetFrameAppendPacket(context, &adapterFrame, &packet, 0, packetLength));
        CHECK(memcmp(copy, adapter, length) == 0);

        CHECK_OK(NetPacketRelease(context, &packet));
        CHECK_OK(NetPacketRelease(context, &payload));
    }
    FreeBlockContext(context);
}

// A sealed frame holds the bytes that were written and none of an earlier use
// of the block.
static void
TestBlockFrameHidesStaleBytes(void)
{
    NetPacketContext_t* context = NewBlockContext();
    NetFrameChecksum_t  checksum = { .Start = 9, .Offset = 9, .Udp = true };
    NetPacketRef_t      packet = NET_PACKET_REF_INVALID;
    NetFrame_t          frame;
    uint8_t             bytes[100];
    uint8_t             copy[101];
    uint32_t            length;

    DirtyBlocks(context);
    FillSequence(bytes, sizeof(bytes), 3);
    CHECK_OK(NetFrameOpenPacket(context, 1514, &frame, &packet));
    CHECK(frame.Data[0] == STALE);
    CHECK_OK(NetFrameAppend(&frame, bytes, sizeof(bytes)));
    CHECK_OK(NetFrameSealPacket(context, &frame, &packet, &checksum));

    // There was no checksum request, and the output says so.
    CHECK(checksum.Start == 0 && checksum.Offset == 0 && !checksum.Udp);
    CHECK_OK(NetPacketGetLength(context, &packet, &length));
    CHECK(length == sizeof(bytes));
    CHECK_OK(NetPacketCopyTo(context, &packet, 0, length, copy, sizeof(copy)));
    CHECK(memcmp(copy, bytes, sizeof(bytes)) == 0);
    CHECK_STATUS(OS_EBUFFER, NetPacketCopyTo(context, &packet, 0, length + 1, copy, sizeof(copy)));
    CHECK_OK(NetPacketRelease(context, &packet));
    FreeBlockContext(context);
}

// The limit of a frame is what the caller asked for, whatever the block could
// hold. The smallest pool that fits is used, up to its exact block size.
static void
TestBlockFrameLimits(void)
{
    static const struct {
        uint32_t Limit;
        uint32_t BlockSize;
    } cases[] = {
        { 1, SMALL_BLOCK }, { SMALL_BLOCK, SMALL_BLOCK }, { SMALL_BLOCK + 1, FRAME_BLOCK },
        { 1514, FRAME_BLOCK }, { FRAME_BLOCK, FRAME_BLOCK }
    };
    NetPacketContext_t* context = NewBlockContext();
    NetFrameChecksum_t  checksum;
    NetPacketStats_t    stats;
    NetPacketRef_t      packet = NET_PACKET_REF_INVALID;
    NetFrame_t          frame;
    uint8_t             bytes[FRAME_BLOCK + 1];
    uint8_t             copy[FRAME_BLOCK];
    uint32_t            length;
    uint32_t            i;

    FillSequence(bytes, sizeof(bytes), 1);
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        CHECK_OK(NetFrameOpenPacket(context, cases[i].Limit, &frame, &packet));
        NetPacketGetStats(context, &stats);
        CHECK(stats.InternalBytesInUse == cases[i].BlockSize && stats.PacketsInUse == 1);

        // One byte too many does not fit and changes nothing. The frame can
        // still be filled up to its limit.
        CHECK_STATUS(OS_EBUFFER, NetFrameAppend(&frame, bytes, cases[i].Limit + 1));
        CHECK(NetFrameGetLength(&frame) == 0);
        CHECK_OK(NetFrameAppend(&frame, bytes, cases[i].Limit));
        CHECK_STATUS(OS_EBUFFER, NetFrameAppend(&frame, bytes, 1));
        CHECK_OK(NetFrameSealPacket(context, &frame, &packet, &checksum));
        CHECK_OK(NetPacketGetLength(context, &packet, &length));
        CHECK(length == cases[i].Limit);
        CHECK_OK(NetPacketCopyTo(context, &packet, 0, length, copy, sizeof(copy)));
        CHECK(memcmp(copy, bytes, length) == 0);
        CHECK_OK(NetPacketRelease(context, &packet));
    }

    // Larger than every block, and larger than a packet may be.
    CHECK_STATUS(OS_EBUFFER, NetFrameOpenPacket(context, FRAME_BLOCK + 1, &frame, &packet));
    CHECK_STATUS(OS_EBUFFER, NetFrameOpenPacket(context, 4097, &frame, &packet));
    CHECK(!NetFrameIsOpen(&frame) && !NetPacketRefIsValid(&packet));
    FreeBlockContext(context);
}

// A frame that finds no block or no descriptor gets OS_EBUSY and holds nothing.
// The blocks of the control reserve and those of a larger pool are left alone.
static void
TestBlockFrameWithoutRoom(void)
{
    NetPacketContext_t* context = NewBlockContext();
    NetPacketRef_t      packets[7] = { 0 };
    NetPacketRef_t      extra = NET_PACKET_REF_INVALID;
    NetFrame_t          frame;
    NetPacketStats_t    before;
    NetPacketStats_t    after;
    uint32_t            i;

    // Two of the three large blocks may hold data.
    CHECK_OK(NetFrameOpenPacket(context, 1514, &frame, &packets[0]));
    CHECK_OK(NetFrameOpenPacket(context, 1514, &frame, &packets[1]));
    NetPacketGetStats(context, &before);
    CHECK_STATUS(OS_EBUSY, NetFrameOpenPacket(context, 1514, &frame, &extra));
    CHECK(!NetFrameIsOpen(&frame) && !NetPacketRefIsValid(&extra));
    NetPacketGetStats(context, &after);
    CHECK(memcmp(&before, &after, sizeof(before)) == 0);
    CHECK_OK(NetPacketRelease(context, &packets[0]));
    CHECK_OK(NetPacketRelease(context, &packets[1]));

    // The small blocks are used up while large ones are free.
    CHECK_OK(NetFrameOpenPacket(context, 60, &frame, &packets[0]));
    CHECK_OK(NetFrameOpenPacket(context, 60, &frame, &packets[1]));
    CHECK_STATUS(OS_EBUSY, NetFrameOpenPacket(context, 60, &frame, &extra));
    CHECK_OK(NetPacketRelease(context, &packets[0]));
    CHECK_OK(NetPacketRelease(context, &packets[1]));

    // Data may use seven of the eight descriptors.
    for (i = 0; i < 7; i++) {
        CHECK_OK(NetPacketCreate(context, 0, &packets[i]));
    }
    CHECK_STATUS(OS_EBUSY, NetFrameOpenPacket(context, 1514, &frame, &extra));
    CHECK(!NetFrameIsOpen(&frame) && !NetPacketRefIsValid(&extra));
    for (i = 0; i < 7; i++) {
        CHECK_OK(NetPacketRelease(context, &packets[i]));
    }
    FreeBlockContext(context);
}

// While a frame is open its packet can only be sealed or released. A release
// gives the frame up and frees the block.
static void
TestBlockFrameOpenPacketIsClosedToOthers(void)
{
    NetPacketContext_t* context = NewBlockContext();
    NetPacketRef_t      packet = NET_PACKET_REF_INVALID;
    NetPacketRef_t      other = NET_PACKET_REF_INVALID;
    NetPacketRef_t      stale;
    NetFrameChecksum_t  checksum;
    NetFrame_t          frame;
    NetFrame_t          kept;
    uint8_t             bytes[20];
    bool                sealed;

    FillSequence(bytes, sizeof(bytes), 1);
    CHECK_OK(NetFrameOpenPacket(context, 1514, &frame, &packet));
    CHECK_OK(NetFrameAppend(&frame, bytes, sizeof(bytes)));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketAppendCopy(context, &packet, bytes, sizeof(bytes)));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketPrependCopy(context, &packet, bytes, sizeof(bytes)));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketWrite(context, &packet, 0, bytes, 0));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketSeal(context, &packet));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketCloneRange(context, &packet, 0, 0, &other));
    CHECK_STATUS(OS_EINVALPARAMS, NetPacketCopyTo(context, &packet, 0, 0, bytes, sizeof(bytes)));
    CHECK_OK(NetPacketIsSealed(context, &packet, &sealed));
    CHECK(!sealed);

    stale = packet;
    kept = frame;
    CHECK_OK(NetPacketRelease(context, &packet));

    // The packet is gone, so the frame object that is left can seal nothing.
    // It cannot seal the next packet in the same block either.
    CHECK_STATUS(OS_ENOENT, NetFrameSealPacket(context, &kept, &stale, &checksum));
    CHECK_OK(NetFrameOpenPacket(context, 1514, &frame, &packet));
    CHECK(frame.Data == kept.Data);
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &kept, &packet, &checksum));
    CHECK_OK(NetPacketRelease(context, &packet));
    FreeBlockContext(context);
}

// A seal is refused for a frame that is closed, empty or of another buffer, and
// for a packet without an open frame. A refusal leaves both as they were.
static void
TestBlockFrameSealRefusals(void)
{
    NetPacketContext_t* context = NewBlockContext();
    NetPacketRef_t      packet = NET_PACKET_REF_INVALID;
    NetPacketRef_t      other = NET_PACKET_REF_INVALID;
    NetPacketRef_t      builder = NET_PACKET_REF_INVALID;
    NetPacketRef_t      none = NET_PACKET_REF_INVALID;
    NetFrameChecksum_t  checksum;
    TestBuffer_t        buffer;
    NetFrame_t          closed = { 0 };
    NetFrame_t          adapterFrame;
    NetFrame_t          frame;
    NetFrame_t          otherFrame;
    uint8_t             bytes[20];
    uint32_t            length;

    FillSequence(bytes, sizeof(bytes), 1);

    // The arguments of open. A reference that is in use is not overwritten.
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameOpenPacket(NULL, 100, &frame, &packet));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameOpenPacket(context, 0, &frame, &packet));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameOpenPacket(context, 100, NULL, &packet));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameOpenPacket(context, 100, &frame, NULL));
    CHECK_OK(NetFrameOpenPacket(context, 100, &frame, &packet));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameOpenPacket(context, 100, &otherFrame, &packet));
    CHECK_OK(NetFrameOpenPacket(context, 100, &otherFrame, &other));

    // Sealing without an open frame, or with nothing written.
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, NULL, &packet, &checksum));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &closed, &packet, &checksum));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &frame, &packet, &checksum));
    CHECK_OK(NetFrameAppend(&frame, bytes, sizeof(bytes)));
    CHECK_OK(NetFrameAppend(&otherFrame, bytes, 10));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &frame, &packet, NULL));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &frame, &none, &checksum));

    // The frame of another packet, and one in an adapter buffer.
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &otherFrame, &packet, &checksum));
    StartFrame(&buffer, &adapterFrame);
    CHECK_OK(NetFrameAppend(&adapterFrame, bytes, sizeof(bytes)));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &adapterFrame, &packet, &checksum));

    // A builder has no frame.
    CHECK_OK(NetPacketCreate(context, 0, &builder));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &frame, &builder, &checksum));

    // The refusals changed nothing, so the frame can still be sealed, once.
    otherFrame = frame;
    CHECK_OK(NetFrameSealPacket(context, &frame, &packet, &checksum));
    CHECK_OK(NetPacketGetLength(context, &packet, &length));
    CHECK(length == sizeof(bytes) && !NetFrameIsOpen(&frame));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &frame, &packet, &checksum));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameSealPacket(context, &otherFrame, &packet, &checksum));

    CHECK_OK(NetPacketRelease(context, &builder));
    CHECK_OK(NetPacketRelease(context, &other));
    CHECK_OK(NetPacketRelease(context, &packet));
    FreeBlockContext(context);
}

int
main(void)
{
    TestInit();
    TestAppend();
    TestAppendRefusals();
    TestAppendPacket();
    TestChecksumRequest();
    TestWholeFrame();
    TestBlockFrameEqualsAdapterFrame();
    TestBlockFrameHidesStaleBytes();
    TestBlockFrameLimits();
    TestBlockFrameWithoutRoom();
    TestBlockFrameOpenPacketIsClosedToOthers();
    TestBlockFrameSealRefusals();
    printf("frame_test: ok\n");
    return 0;
}
