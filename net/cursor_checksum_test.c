/**
 * Host tests for cursors and the Internet checksum. Packets are built from
 * several slices, so every field is read across every possible slice boundary,
 * and every checksum is compared with an independent byte-wise oracle.
 */

#include "net_test.h"
#include "base/packet/checksum.h"
#include "base/packet/cursor.h"
#include "base/packet/packet-private.h"
#include <ddk/byteorder.h>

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

static void
TestReadsAcrossEverySplit(void)
{
    NetPacketContext_t* context = NewContext();
    uint8_t             data[40];
    uint32_t            cut;
    uint32_t            offset;
    uint32_t            i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = (uint8_t)(0x11 * (i + 1));
    }

    for (cut = 0; cut <= sizeof(data); cut++) {
        NetPacketRef_t packet = BuildSplit(context, data, sizeof(data), cut);

        for (offset = 0; offset + 4 <= sizeof(data); offset++) {
            NetCursor_t cursor;
            uint8_t     u8 = 0;
            uint16_t    be16 = 0;
            uint32_t    be32 = 0;

            CHECK_OK(NetCursorInit(context, &packet, offset, sizeof(data) - offset, &cursor));
            CHECK_OK(NetCursorReadU8(&cursor, &u8));
            CHECK(u8 == data[offset]);
            CHECK_OK(NetCursorReadBe16(&cursor, &be16));
            CHECK(be16 == (uint16_t)((data[offset + 1] << 8) | data[offset + 2]));
            CHECK(NetCursorGetPosition(&cursor) == offset + 3);

            CHECK_OK(NetCursorInit(context, &packet, offset, 4, &cursor));
            CHECK_OK(NetCursorReadBe32(&cursor, &be32));
            CHECK(be32 == (((uint32_t)data[offset] << 24) | ((uint32_t)data[offset + 1] << 16) |
                           ((uint32_t)data[offset + 2] << 8) | data[offset + 3]));
            CHECK(NetCursorGetRemaining(&cursor) == 0);
        }

        // A bulk read over the whole packet crosses the boundary too.
        {
            NetCursor_t cursor;
            uint8_t     out[40];
            CHECK_OK(NetCursorInit(context, &packet, 0, sizeof(data), &cursor));
            CHECK_OK(NetCursorRead(&cursor, out, sizeof(out)));
            CHECK(memcmp(out, data, sizeof(out)) == 0);
        }
        CHECK_OK(NetPacketRelease(context, &packet));
    }
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestFailedReadsChangeNothing(void)
{
    NetPacketContext_t* context = NewContext();
    uint8_t             data[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 };
    NetPacketRef_t      packet = BuildSplit(context, data, sizeof(data), 3);
    NetCursor_t         cursor;
    NetCursor_t         before;
    uint8_t             out[8];
    uint16_t            be16 = 0x5A5A;
    uint32_t            be32 = 0x5A5A5A5A;
    uint8_t             u8 = 0x5A;

    CHECK_OK(NetCursorInit(context, &packet, 6, 4, &cursor));
    CHECK_OK(NetCursorSkip(&cursor, 2));
    before = cursor;

    // Two bytes remain. Every larger request fails and keeps cursor and output.
    memset(out, 0x5A, sizeof(out));
    CHECK_STATUS(OS_EBUFFER, NetCursorReadBe32(&cursor, &be32));
    CHECK(be32 == 0x5A5A5A5A && memcmp(&cursor, &before, sizeof(cursor)) == 0);
    CHECK_STATUS(OS_EBUFFER, NetCursorRead(&cursor, out, 3));
    CHECK(out[0] == 0x5A && memcmp(&cursor, &before, sizeof(cursor)) == 0);
    CHECK_STATUS(OS_EBUFFER, NetCursorSkip(&cursor, 3));
    CHECK_STATUS(OS_EBUFFER, NetCursorLimit(&cursor, 3));
    CHECK(memcmp(&cursor, &before, sizeof(cursor)) == 0);

    CHECK_OK(NetCursorReadBe16(&cursor, &be16));
    CHECK(be16 == 0x090A);
    CHECK_STATUS(OS_EBUFFER, NetCursorReadU8(&cursor, &u8));
    CHECK(u8 == 0x5A);
    CHECK_OK(NetCursorRead(&cursor, out, 0));

    // Limit shrinks the readable range, as an IP parser does for padding.
    CHECK_OK(NetCursorInit(context, &packet, 0, sizeof(data), &cursor));
    CHECK_OK(NetCursorLimit(&cursor, 6));
    CHECK_OK(NetCursorSkip(&cursor, 4));
    CHECK_STATUS(OS_EBUFFER, NetCursorReadBe32(&cursor, &be32));
    CHECK_STATUS(OS_EBUFFER, NetCursorLimit(&cursor, 3));
    CHECK_OK(NetCursorLimit(&cursor, 0));
    CHECK(NetCursorGetRemaining(&cursor) == 0);

    CHECK_OK(NetPacketRelease(context, &packet));
    CHECK_OK(NetPacketContextDestroy(context));
}

static void
TestRangeChecks(void)
{
    NetPacketContext_t* context = NewContext();
    uint8_t             data[10] = { 0 };
    NetPacketRef_t      packet = BuildSplit(context, data, sizeof(data), 5);
    NetPacketRef_t      builder = NET_PACKET_REF_INVALID;
    NetPacketRef_t      stale;
    NetCursor_t         cursor;
    const uint8_t*      span;
    uint32_t            length;

    CHECK_OK(NetCursorInit(context, &packet, 10, 0, &cursor));
    CHECK_OK(NetCursorInit(context, &packet, 0, 10, &cursor));
    CHECK_STATUS(OS_EBUFFER, NetCursorInit(context, &packet, 0, 11, &cursor));
    CHECK_STATUS(OS_EBUFFER, NetCursorInit(context, &packet, 11, 0, &cursor));
    CHECK_STATUS(OS_EBUFFER, NetCursorInit(context, &packet, 5, UINT32_MAX, &cursor));
    CHECK_STATUS(OS_EBUFFER, NetCursorInit(context, &packet, UINT32_MAX, 1, &cursor));
    CHECK_STATUS(OS_EBUFFER, NetCursorInit(context, &packet, UINT32_MAX, UINT32_MAX, &cursor));

    // Only sealed packets can be read through a cursor.
    CHECK_OK(NetPacketCreate(context, 0, &builder));
    CHECK_STATUS(OS_EINVALPARAMS, NetCursorInit(context, &builder, 0, 0, &cursor));
    CHECK_OK(NetPacketRelease(context, &builder));

    // Spans are contiguous, never cross a slice and stop at the limit.
    CHECK_OK(NetCursorInit(context, &packet, 2, 7, &cursor));
    CHECK_OK(NetCursorGetSpan(&cursor, &span, &length));
    CHECK(length == 3);
    CHECK_OK(NetCursorSkip(&cursor, length));
    CHECK_OK(NetCursorGetSpan(&cursor, &span, &length));
    CHECK(length == 4);
    CHECK_OK(NetCursorSkip(&cursor, length));
    CHECK_OK(NetCursorGetSpan(&cursor, &span, &length));
    CHECK(span == NULL && length == 0);

    CHECK_OK(NetCursorInit(context, &packet, 0, 4, &cursor));
    CHECK_OK(NetCursorGetSpan(&cursor, &span, &length));
    CHECK(length == 4);

    // A cursor on a released packet fails safely.
    stale = packet;
    CHECK_OK(NetPacketRelease(context, &packet));
    CHECK_STATUS(OS_ENOENT, NetCursorGetSpan(&cursor, &span, &length));
    CHECK(span == NULL && length == 0);
    CHECK_STATUS(OS_ENOENT, NetCursorReadU8(&cursor, &data[0]));
    CHECK_STATUS(OS_ENOENT, NetCursorInit(context, &stale, 0, 1, &cursor));
    CHECK_OK(NetPacketContextDestroy(context));
}

// Checksum oracle written independently of the production code: sum 16-bit
// words in a wide integer with the odd byte padded, then fold once.
static uint16_t
OracleChecksum(
    const uint8_t* data,
    size_t         length)
{
    uint64_t sum = 0;
    size_t   i;

    for (i = 0; i + 1 < length; i += 2) {
        sum += (uint64_t)data[i] * 256 + data[i + 1];
    }
    if (length % 2 != 0) {
        sum += (uint64_t)data[length - 1] * 256;
    }
    while (sum > 0xFFFF) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

static void
TestKnownVector(void)
{
    // The example of RFC 1071 section 3.
    static const uint8_t data[] = { 0x00, 0x01, 0xF2, 0x03, 0xF4, 0xF5, 0xF6, 0xF7 };
    NetChecksum_t        checksum;

    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, data, sizeof(data));
    CHECK(NetChecksumFinish(&checksum) == 0x220D);
    CHECK(OracleChecksum(data, sizeof(data)) == 0x220D);
}

static void
TestBytesEverySplitAndAlignment(void)
{
    uint8_t  buffer[160];
    uint64_t state = 7;
    uint32_t length;
    uint32_t alignment;
    uint32_t first;
    uint32_t second;
    uint32_t i;

    for (i = 0; i < sizeof(buffer); i++) {
        buffer[i] = (uint8_t)NetTestRandom(&state);
    }

    for (alignment = 0; alignment < 4; alignment++) {
        for (length = 0; length <= 48; length++) {
            const uint8_t* data = buffer + alignment;
            uint16_t       expected = OracleChecksum(data, length);
            NetChecksum_t  checksum;

            NetChecksumInit(&checksum);
            NetChecksumAddBytes(&checksum, data, length);
            CHECK(NetChecksumFinish(&checksum) == expected);

            // Two and three pieces, with empty pieces in between.
            for (first = 0; first <= length; first++) {
                NetChecksumInit(&checksum);
                NetChecksumAddBytes(&checksum, data, first);
                NetChecksumAddBytes(&checksum, data + first, 0);
                NetChecksumAddBytes(&checksum, data + first, length - first);
                CHECK(NetChecksumFinish(&checksum) == expected);

                for (second = first; second <= length; second++) {
                    NetChecksumInit(&checksum);
                    NetChecksumAddBytes(&checksum, data, first);
                    NetChecksumAddBytes(&checksum, data + first, second - first);
                    NetChecksumAddBytes(&checksum, data + second, length - second);
                    CHECK(NetChecksumFinish(&checksum) == expected);
                }
            }
        }
    }
}

static void
TestCarryHeavyAndLargeInput(void)
{
    static uint8_t data[300001];
    NetChecksum_t  checksum;
    size_t         i;

    // All ones is the worst case for carries, and the length is past several
    // internal folding chunks and odd.
    memset(data, 0xFF, sizeof(data));
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, data, sizeof(data));
    CHECK(NetChecksumFinish(&checksum) == OracleChecksum(data, sizeof(data)));

    for (i = 0; i < sizeof(data); i++) {
        data[i] = (uint8_t)(i * 31 + (i >> 8));
    }
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, data, 65535);
    NetChecksumAddBytes(&checksum, data + 65535, sizeof(data) - 65535);
    CHECK(NetChecksumFinish(&checksum) == OracleChecksum(data, sizeof(data)));
}

static void
TestVerificationAndZero(void)
{
    uint8_t       header[20] = { 0x45, 0, 0, 20, 1, 2, 0, 0, 64, 17, 0, 0, 10, 0, 0, 1, 10, 0, 0, 2 };
    NetChecksum_t checksum;
    uint16_t      value;

    // Generation uses a zero field. Verification includes the field.
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, header, sizeof(header));
    value = NetChecksumFinish(&checksum);
    header[10] = (uint8_t)(value >> 8);
    header[11] = (uint8_t)value;

    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, header, sizeof(header));
    CHECK(NetChecksumIsValid(&checksum));
    CHECK(NetChecksumFinish(&checksum) == 0);
    header[3] ^= 1;
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, header, sizeof(header));
    CHECK(!NetChecksumIsValid(&checksum));

    // A computed zero is returned as zero. Protocol code decides what it means.
    {
        static const uint8_t ones[2] = { 0xFF, 0xFF };
        NetChecksumInit(&checksum);
        NetChecksumAddBytes(&checksum, ones, sizeof(ones));
        CHECK(NetChecksumFinish(&checksum) == 0);
    }

    // Finish does not change the accumulator.
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, header, 3);
    value = NetChecksumFinish(&checksum);
    CHECK(NetChecksumFinish(&checksum) == value);
    NetChecksumAddBytes(&checksum, header + 3, sizeof(header) - 3);
    CHECK(checksum.HasPending == false);
}

static void
TestPseudoHeaders(void)
{
    static const uint8_t source4[4] = { 192, 168, 1, 10 };
    static const uint8_t destination4[4] = { 192, 168, 1, 20 };
    uint8_t              source6[16];
    uint8_t              destination6[16];
    uint8_t              expected[40];
    uint8_t              payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
    uint8_t              combined[64];
    NetChecksum_t        checksum;
    uint32_t             i;

    // IPv4: source, destination, zero, protocol and a 16-bit length.
    NetChecksumInit(&checksum);
    CHECK_OK(NetChecksumAddPseudoIpv4(&checksum, source4, destination4, 17, sizeof(payload)));
    NetChecksumAddBytes(&checksum, payload, sizeof(payload));
    memcpy(combined, source4, 4);
    memcpy(combined + 4, destination4, 4);
    combined[8] = 0;
    combined[9] = 17;
    combined[10] = 0;
    combined[11] = sizeof(payload);
    memcpy(combined + 12, payload, sizeof(payload));
    CHECK(NetChecksumFinish(&checksum) == OracleChecksum(combined, 12 + sizeof(payload)));

    NetChecksumInit(&checksum);
    CHECK_STATUS(OS_EOVERFLOW, NetChecksumAddPseudoIpv4(&checksum, source4, destination4, 17, 0x10000));
    CHECK_STATUS(OS_EINVALPARAMS, NetChecksumAddPseudoIpv4(&checksum, NULL, destination4, 17, 1));
    NetChecksumInit(&checksum);
    NetChecksumAddBytes(&checksum, payload, 1);
    CHECK_STATUS(OS_EINVALPARAMS, NetChecksumAddPseudoIpv4(&checksum, source4, destination4, 17, 1));
    CHECK_STATUS(OS_EINVALPARAMS, NetChecksumAddPseudoIpv6(&checksum, source6, destination6, 17, 1));

    // IPv6: two addresses, a 32-bit length, three zero bytes and the protocol.
    for (i = 0; i < 16; i++) {
        source6[i] = (uint8_t)(0x20 + i);
        destination6[i] = (uint8_t)(0xF0 - i);
    }
    memcpy(expected, source6, 16);
    memcpy(expected + 16, destination6, 16);
    expected[32] = 0x00;
    expected[33] = 0x01;
    expected[34] = 0x00;
    expected[35] = 0x05;
    expected[36] = 0;
    expected[37] = 0;
    expected[38] = 0;
    expected[39] = 6;
    NetChecksumInit(&checksum);
    CHECK_OK(NetChecksumAddPseudoIpv6(&checksum, source6, destination6, 6, 0x10005));
    CHECK(NetChecksumFinish(&checksum) == OracleChecksum(expected, sizeof(expected)));
}

static void
TestPacketChecksum(void)
{
    NetPacketContext_t* context = NewContext();
    uint8_t             data[61];
    uint64_t            state = 99;
    uint32_t            cut;
    uint32_t            offset;
    uint32_t            length;
    uint32_t            i;

    for (i = 0; i < sizeof(data); i++) {
        data[i] = (uint8_t)NetTestRandom(&state);
    }

    for (cut = 0; cut <= sizeof(data); cut++) {
        NetPacketRef_t packet = BuildSplit(context, data, sizeof(data), cut);

        for (offset = 0; offset <= sizeof(data); offset += 3) {
            for (length = 0; offset + length <= sizeof(data); length += 5) {
                NetChecksum_t checksum;
                NetChecksumInit(&checksum);
                CHECK_OK(NetChecksumAddPacket(context, &packet, offset, length, &checksum));
                CHECK(NetChecksumFinish(&checksum) == OracleChecksum(data + offset, length));
            }
        }

        // Ranges outside the packet leave the accumulator as it was.
        {
            NetChecksum_t checksum;
            NetChecksum_t before;
            NetChecksumInit(&checksum);
            NetChecksumAddBytes(&checksum, data, 5);
            before = checksum;
            CHECK_STATUS(OS_EBUFFER, NetChecksumAddPacket(context, &packet, 1, sizeof(data), &checksum));
            CHECK_STATUS(OS_EBUFFER, NetChecksumAddPacket(context, &packet, UINT32_MAX, 2, &checksum));
            CHECK(memcmp(&checksum, &before, sizeof(checksum)) == 0);
        }
        CHECK_OK(NetPacketRelease(context, &packet));
    }

    // Builders can be summed before they are sealed, with no pointer handed out.
    {
        NetPacketRef_t builder = NET_PACKET_REF_INVALID;
        NetChecksum_t  checksum;
        uint8_t        header[20] = { 0x45, 0, 0, 40 };

        CHECK_OK(NetPacketCreate(context, 0, &builder));
        CHECK_OK(NetPacketAppendCopy(context, &builder, header, 10));
        CHECK_OK(NetPacketAppendCopy(context, &builder, header + 10, 10));
        NetChecksumInit(&checksum);
        CHECK_OK(NetChecksumAddPacket(context, &builder, 0, 20, &checksum));
        CHECK(NetChecksumFinish(&checksum) == OracleChecksum(header, 20));
        CHECK_OK(NetPacketRelease(context, &builder));
    }
    CHECK_OK(NetPacketContextDestroy(context));
}

// Numbers are stored with the high byte first, whatever the byte order of
// the host is, and the bytes next to a number are left alone.
static void
TestByteOrderHelpers(void)
{
    static const uint8_t stored16[2] = { 0x12, 0x34 };
    static const uint8_t stored32[4] = { 0x12, 0x34, 0x56, 0x78 };
    static const uint8_t high[4] = { 0xFF, 0xFE, 0xFD, 0xFC };
    uint8_t              buffer[8];

    CHECK(DDKReadBe16(stored16) == 0x1234);
    CHECK(DDKReadBe32(stored32) == 0x12345678u);
    // Bytes with the top bit set must not be sign extended.
    CHECK(DDKReadBe16(high) == 0xFFFE);
    CHECK(DDKReadBe32(high) == 0xFFFEFDFCu);

    // An odd address shows that no alignment is needed.
    memset(buffer, 0xAA, sizeof(buffer));
    DDKWriteBe16(&buffer[1], 0x1234);
    CHECK(buffer[0] == 0xAA && buffer[1] == 0x12 && buffer[2] == 0x34 && buffer[3] == 0xAA);
    CHECK(DDKReadBe16(&buffer[1]) == 0x1234);

    memset(buffer, 0xAA, sizeof(buffer));
    DDKWriteBe32(&buffer[3], 0xFFFEFDFCu);
    CHECK(buffer[2] == 0xAA && memcmp(&buffer[3], high, sizeof(high)) == 0 && buffer[7] == 0xAA);
    CHECK(DDKReadBe32(&buffer[3]) == 0xFFFEFDFCu);
}

// Folded sum, not inverted, of data[from..to) in network-order words counted
// from `from`. This is what an adapter reports for RX_CHECKSUM_COMPLETE.
static uint16_t
OracleSum(
    const uint8_t* data,
    uint32_t       from,
    uint32_t       to)
{
    uint32_t sum = 0;

    for (uint32_t i = from; i < to; i++) {
        sum += (i - from) % 2 ? data[i] : (uint32_t)data[i] << 8;
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)sum;
}

// The adapter's sum over everything after the Ethernet header is narrowed to
// one range. Bytes in front (the IP header) and after it (short-frame
// padding, of odd or even length) are taken out. The result matches a sum of
// the range alone, for every slice split of the packet.
static void
TestChecksumFromReceive(void)
{
    NetPacketContext_t*        context = NewContext();
    NetPacketReceiveChecksum_t reported;
    NetPacketMetadata_t        metadata;
    NetChecksum_t              checksum;
    NetChecksum_t              direct;
    uint8_t                    frame[90];
    const uint32_t             base = 14;
    const uint32_t             offset = 34;

    for (uint32_t i = 0; i < sizeof(frame); i++) {
        frame[i] = (uint8_t)(i * 37 + 11);
    }

    for (uint32_t length = 1; length <= sizeof(frame) - offset; length++) {
        for (uint32_t cut = 0; cut <= sizeof(frame); cut += 7) {
            NetPacketRef_t packet = BuildSplit(context, frame, sizeof(frame), cut);
            uint16_t       sum = OracleSum(frame, base, sizeof(frame));

            CHECK_OK(NetChecksumInitFromReceive(context, &packet, sum, base, offset, length, &checksum));
            NetChecksumInit(&direct);
            CHECK_OK(NetChecksumAddPacket(context, &packet, offset, length, &direct));
            CHECK(NetChecksumFinish(&checksum) == NetChecksumFinish(&direct));
            CHECK_OK(NetPacketRelease(context, &packet));
        }
    }

    // A range before the sum, past the packet or at an odd distance fails
    // and leaves the output alone.
    NetPacketRef_t packet = BuildSplit(context, frame, sizeof(frame), 40);
    checksum.Sum = 0x55;
    CHECK(NetChecksumInitFromReceive(context, &packet, 0, base, base - 2, 4, &checksum) == OS_EBUFFER);
    CHECK(NetChecksumInitFromReceive(context, &packet, 0, base, offset, sizeof(frame), &checksum) == OS_EBUFFER);
    CHECK(NetChecksumInitFromReceive(context, &packet, 0, base, offset + 1, 4, &checksum) == OS_EINVALPARAMS);
    CHECK(checksum.Sum == 0x55);

    // The adapter's report is kept on the sealed packet. A sum without its
    // flag is dropped, and unknown flags are refused.
    CHECK_OK(NetPacketGetMetadata(context, &packet, &metadata));
    CHECK(!metadata.ReceiveChecksum.Flags && !metadata.ReceiveChecksum.Sum);
    reported = (NetPacketReceiveChecksum_t){ NET_RECEIVE_CHECKSUM_COMPLETE | NET_RECEIVE_CHECKSUM_VERIFIED, 0xBEEF };
    CHECK_OK(NetPacketSetReceiveChecksum(context, &packet, &reported));
    CHECK_OK(NetPacketGetMetadata(context, &packet, &metadata));
    CHECK(metadata.ReceiveChecksum.Flags == reported.Flags && metadata.ReceiveChecksum.Sum == 0xBEEF);
    reported = (NetPacketReceiveChecksum_t){ NET_RECEIVE_CHECKSUM_VERIFIED, 0xBEEF };
    CHECK_OK(NetPacketSetReceiveChecksum(context, &packet, &reported));
    CHECK_OK(NetPacketGetMetadata(context, &packet, &metadata));
    CHECK(metadata.ReceiveChecksum.Flags == NET_RECEIVE_CHECKSUM_VERIFIED && !metadata.ReceiveChecksum.Sum);
    reported.Flags = 4;
    CHECK(NetPacketSetReceiveChecksum(context, &packet, &reported) == OS_EINVALPARAMS);
    CHECK_OK(NetPacketRelease(context, &packet));

    // A builder has no fixed bytes yet, so it takes no checksum result.
    CHECK_OK(NetPacketCreate(context, 0, &packet));
    CHECK(NetPacketSetReceiveChecksum(context, &packet, &reported) != OS_EOK);
    CHECK_OK(NetPacketRelease(context, &packet));
    CHECK_OK(NetPacketContextDestroy(context));
}

int
main(void)
{
    TestByteOrderHelpers();
    TestChecksumFromReceive();
    TestReadsAcrossEverySplit();
    TestFailedReadsChangeNothing();
    TestRangeChecks();
    TestKnownVector();
    TestBytesEverySplitAndAlignment();
    TestCarryHeavyAndLargeInput();
    TestVerificationAndZero();
    TestPseudoHeaders();
    TestPacketChecksum();
    printf("cursor_checksum_test: ok\n");
    return 0;
}
