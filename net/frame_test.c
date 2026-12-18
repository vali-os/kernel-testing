/**
 * Host tests for frames that are written straight into an adapter buffer
 * (packet/frame.h). An adapter buffer is not cleared between uses, so every
 * test starts with a buffer full of a pattern byte. The checks make sure that
 * the frame holds only bytes that were written through it, that a refused call
 * changes nothing, and that nothing is written past the limit.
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
    NetPacketRef_t first = NET_PACKET_REF_INVALID;
    NetPacketRef_t second = NET_PACKET_REF_INVALID;
    NetPacketRef_t joined = NET_PACKET_REF_INVALID;

    CHECK_OK(NetPacketCreate(context, 0, &first));
    CHECK_OK(NetPacketAppendCopy(context, &first, data, cut));
    CHECK_OK(NetPacketSeal(context, &first));
    CHECK_OK(NetPacketCreate(context, 0, &second));
    CHECK_OK(NetPacketAppendCopy(context, &second, data + cut, length - cut));
    CHECK_OK(NetPacketSeal(context, &second));

    CHECK_OK(NetPacketCreate(context, 0, &joined));
    CHECK_OK(NetPacketAppendRange(context, &joined, &first, 0, cut));
    CHECK_OK(NetPacketAppendRange(context, &joined, &second, 0, length - cut));
    CHECK_OK(NetPacketSeal(context, &joined));
    CHECK_OK(NetPacketRelease(context, &first));
    CHECK_OK(NetPacketRelease(context, &second));
    return joined;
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
TestWrite(void)
{
    TestBuffer_t buffer;
    NetFrame_t   frame;
    NetFrame_t   closed = { 0 };
    uint8_t      expected[40];
    uint8_t      field[4] = { 0x11, 0x22, 0x33, 0x44 };

    FillSequence(expected, sizeof(expected), 20);
    StartFrame(&buffer, &frame);
    CHECK_OK(NetFrameAppend(&frame, expected, sizeof(expected)));

    // Written bytes are replaced in place. The frame keeps its length.
    CHECK_OK(NetFrameWrite(&frame, 0, field, 4));
    memcpy(&expected[0], field, 4);
    CHECK_OK(NetFrameWrite(&frame, 17, field, 3));
    memcpy(&expected[17], field, 3);
    CHECK_OK(NetFrameWrite(&frame, 36, field, 4));
    memcpy(&expected[36], field, 4);
    CheckFrame(&buffer, &frame, expected, sizeof(expected));

    // A range that reaches past the written bytes is refused as a whole, so
    // a write can never make an unwritten byte part of the frame.
    CHECK_STATUS(OS_EBUFFER, NetFrameWrite(&frame, 37, field, 4));
    CHECK_STATUS(OS_EBUFFER, NetFrameWrite(&frame, 40, field, 1));
    CHECK_STATUS(OS_EBUFFER, NetFrameWrite(&frame, 41, field, 0));
    CHECK_STATUS(OS_EBUFFER, NetFrameWrite(&frame, UINT32_MAX, field, 2));
    CHECK_STATUS(OS_EBUFFER, NetFrameWrite(&frame, 2, field, UINT32_MAX));
    CheckFrame(&buffer, &frame, expected, sizeof(expected));

    // An empty write at the end is allowed and changes nothing.
    CHECK_OK(NetFrameWrite(&frame, 40, NULL, 0));

    CHECK_STATUS(OS_EINVALPARAMS, NetFrameWrite(NULL, 0, field, 4));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameWrite(&closed, 0, field, 4));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameWrite(&frame, 0, NULL, 4));
    CHECK_STATUS(OS_EINVALPARAMS, NetFrameWrite(&frame, 0, &buffer.Bytes[8], 4));
    CheckFrame(&buffer, &frame, expected, sizeof(expected));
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
// one after the other, the payload comes from a packet, and a field of the IP
// header is replaced at the end. The result must equal a frame that was put
// together in plain memory.
static void
TestWholeFrame(void)
{
    NetPacketContext_t* context = NewContext();
    TestBuffer_t        buffer;
    NetFrame_t          frame;
    NetPacketRef_t      payload;
    uint8_t             reference[LIMIT];
    uint8_t             payloadBytes[50];
    uint8_t             headerChecksum[2];
    uint32_t            udpStart;

    // 14 bytes of Ethernet header, 20 of IPv4, 8 of UDP and 50 of payload.
    FillSequence(reference, 42, 60);
    FillSequence(payloadBytes, sizeof(payloadBytes), 120);
    memcpy(&reference[42], payloadBytes, sizeof(payloadBytes));
    payload = BuildSplit(context, payloadBytes, sizeof(payloadBytes), 21);

    StartFrame(&buffer, &frame);
    CHECK_OK(NetFrameAppend(&frame, &reference[0], 14));
    CHECK_OK(NetFrameAppend(&frame, &reference[14], 20));
    udpStart = NetFrameGetLength(&frame);
    CHECK(udpStart == 34);
    CHECK_OK(NetFrameAppend(&frame, &reference[34], 8));
    CHECK_OK(NetFrameSetChecksum(&frame, udpStart, 6, true));
    CHECK_OK(NetFrameAppendPacket(context, &frame, &payload, 0, sizeof(payloadBytes)));

    // The IPv4 header checksum is at offset 10 of the IP header.
    DDKWriteBe16(headerChecksum, 0x1234);
    CHECK_OK(NetFrameWrite(&frame, 14 + 10, headerChecksum, sizeof(headerChecksum)));
    memcpy(&reference[14 + 10], headerChecksum, sizeof(headerChecksum));

    CheckFrame(&buffer, &frame, reference, 92);
    CHECK(NetFrameGetChecksum(&frame)->Start == 34);

    CHECK_OK(NetPacketRelease(context, &payload));
    CHECK_OK(NetPacketContextDestroy(context));
}

int
main(void)
{
    TestInit();
    TestAppend();
    TestAppendRefusals();
    TestAppendPacket();
    TestWrite();
    TestChecksumRequest();
    TestWholeFrame();
    printf("frame_test: ok\n");
    return 0;
}
