/**
 * Copyright 2026, Philip Meulengracht
 *
 * Parses EDIDs that the test builds: whole monitors, single rules, damaged
 * blocks and random damage. One EDID is that of a real screen. Every buffer
 * ends where the blocks end, so ASan sees a read past them.
 */

#include "builder.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KIND_VIDEO  2U
#define KIND_VENDOR 3U

static EdidMonitor_t g_monitor;

static const uint8_t g_hdmiVendor[] = { 0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, 60 }; // 300 MHz

static const EdidTiming_t*
Timing(uint32_t index)
{
    assert(index < g_monitor.ModeCount);
    return &g_monitor.Modes[index].Timing;
}

static uint8_t*
Block(uint8_t* blocks, uint32_t index)
{
    return &blocks[index * EDID_BLOCK_BYTES];
}

// A monitor without extension: a name, two detailed timings, DVI.
static void
TestPlainMonitor(void)
{
    static const uint8_t name[] = "Desk 27\x01Q\n   ";
    uint8_t              block[EDID_BLOCK_BYTES];
    uint32_t             count = 99;

    TestBaseBlock(block, 4);
    TestWriteDetailed(block, 54, &g_test1440p60);
    TestWriteDetailed(block, 72, &g_test1080p60);
    TestWriteDescriptor(block, 90, TEST_TAG_NAME, name, sizeof(name) - 1);
    TestSeal(block);

    assert(EdidCheckBaseBlock(block, &count) == EdidBlockOk && count == 1);
    assert(TestParse(block, 1, &g_monitor) == OS_EOK);
    assert(strcmp(g_monitor.Name, "Desk 27?Q") == 0);
    assert(g_monitor.Signal == EdidSignalDvi && g_monitor.MaxTmdsClockKhz == 0);
    assert(g_monitor.SkippedBlocks == 0 && g_monitor.SkippedTimings == 0);
    assert(g_monitor.SkippedVideoCodes == 0 && g_monitor.SkippedMonitorModes == 0);
    assert(g_monitor.ModeCount == 2);

    assert(g_monitor.Modes[0].Preferred && g_monitor.Modes[0].Source == EdidModeDetailed);
    assert(Timing(0)->HActive == 2560 && Timing(0)->HFrontPorch == 48);
    assert(Timing(0)->HSyncWidth == 32 && Timing(0)->HBackPorch == 80 && Timing(0)->HTotal == 2720);
    assert(Timing(0)->VActive == 1440 && Timing(0)->VFrontPorch == 3);
    assert(Timing(0)->VSyncWidth == 5 && Timing(0)->VBackPorch == 33 && Timing(0)->VTotal == 1481);
    assert(Timing(0)->PixelClockKhz == 241500 && Timing(0)->RefreshMillihertz == 59951);
    assert(Timing(0)->HSyncPositive && !Timing(0)->VSyncPositive);
    assert(Timing(0)->Shape == EdidShape16To9 && Timing(0)->VideoCode == 0);
    assert(Timing(0)->PixelRepeat == 1 && Timing(0)->Scan == EdidScanProgressive);

    assert(!g_monitor.Modes[1].Preferred);
    assert(Timing(1)->HActive == 1920 && Timing(1)->RefreshMillihertz == 60000);
    assert(Timing(1)->HSyncPositive && Timing(1)->VSyncPositive);
}

// Values that need the high bits of a detailed timing.
static void
TestWideDetailedFields(void)
{
    static const struct TestDetailed wide = {
        65535U, 4095U, 4000U, 1000U, 1001U, 4094U, 300U, 50U, 41U, 0, 0, TEST_SYNC_SEPARATE | TEST_SYNC_V_HIGH
    };
    uint8_t block[EDID_BLOCK_BYTES];

    TestBaseBlock(block, 3);
    TestWriteDetailed(block, 54, &wide);
    TestSeal(block);
    assert(TestParse(block, 1, &g_monitor) == OS_EOK && g_monitor.ModeCount == 1);
    assert(Timing(0)->PixelClockKhz == 655350);
    assert(Timing(0)->HActive == 4095 && Timing(0)->HFrontPorch == 1000);
    assert(Timing(0)->HSyncWidth == 1001 && Timing(0)->HBackPorch == 1999);
    assert(Timing(0)->VActive == 4094 && Timing(0)->VFrontPorch == 50);
    assert(Timing(0)->VSyncWidth == 41 && Timing(0)->VBackPorch == 209);
    assert(!Timing(0)->HSyncPositive && Timing(0)->VSyncPositive);
}

// An HDMI television: video codes, the vendor blocks and a timing in the
// extension.
static void
TestTelevision(void)
{
    // 16 native, 4, 31, 2, 3, 95, 5 (interlaced), 97 (594 MHz), 0 and 200.
    static const uint8_t codes[] = { 16 | 0x80, 4, 31, 2, 3, 95, 5, 97, 0, 200 };
    static const uint8_t forum[] = { 0xD8, 0x5D, 0xC4, 1, 120 }; // 600 MHz
    static const uint8_t audio[] = { 0x09, 0x07, 0x07 };
    uint8_t              blocks[2 * EDID_BLOCK_BYTES];
    uint32_t             count;
    const EdidMode_t*    mode;

    TestBaseBlock(blocks, 3);
    TestWriteDetailed(blocks, 54, &g_test1080p60);
    blocks[126] = 1;
    TestSeal(blocks);
    TestCtaBlock(Block(blocks, 1));
    TestAddDataBlock(Block(blocks, 1), 1, audio, sizeof(audio));
    TestAddDataBlock(Block(blocks, 1), KIND_VIDEO, codes, sizeof(codes));
    TestAddDataBlock(Block(blocks, 1), KIND_VENDOR, g_hdmiVendor, sizeof(g_hdmiVendor));
    TestWriteDetailed(Block(blocks, 1), Block(blocks, 1)[2], &g_test1440p60);
    TestSeal(Block(blocks, 1));

    assert(EdidCheckBaseBlock(blocks, &count) == EdidBlockOk && count == 2);
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK);
    assert(g_monitor.Signal == EdidSignalHdmi && g_monitor.MaxTmdsClockKhz == 300000);
    assert(g_monitor.SkippedVideoCodes == 4 && g_monitor.SkippedBlocks == 0);

    // 1080p60 is in the list once, with the mark of the detailed timing and
    // the code of the television mode. Codes 2 and 3 have the same timing, and
    // the one listed first stays.
    assert(g_monitor.ModeCount == 6);
    assert(g_monitor.Modes[0].Preferred && g_monitor.Modes[0].Source == EdidModeDetailed);
    assert(Timing(0)->VideoCode == 16 && Timing(0)->Shape == EdidShape16To9);
    assert(Timing(1)->VideoCode == 95 && Timing(1)->HActive == 3840);
    assert(g_monitor.Modes[1].Source == EdidModeVideoCode && !g_monitor.Modes[1].Preferred);
    assert(Timing(2)->HActive == 2560 && g_monitor.Modes[2].Source == EdidModeDetailed);
    assert(!g_monitor.Modes[2].Preferred);
    assert(Timing(3)->VideoCode == 31 && Timing(3)->RefreshMillihertz == 50000);
    assert(Timing(4)->VideoCode == 4);
    mode = TestFindMode(&g_monitor, 720, 480, 59940);
    assert(mode == &g_monitor.Modes[5]);
    assert(mode->Timing.VideoCode == 2 && mode->Timing.Shape == EdidShape4To3);

    // The higher of the two clocks counts, in either order.
    TestAddDataBlock(Block(blocks, 1), KIND_VENDOR, forum, sizeof(forum));
    TestSeal(Block(blocks, 1));
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK && g_monitor.MaxTmdsClockKhz == 600000);
    TestAddDataBlock(Block(blocks, 1), KIND_VENDOR, g_hdmiVendor, sizeof(g_hdmiVendor));
    TestSeal(Block(blocks, 1));
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK && g_monitor.MaxTmdsClockKhz == 600000);
}

// The EDID of a real screen (g_testHdmiToUsb). The expected values were decoded
// from its bytes by hand.
static void
TestHdmiToUsb(void)
{
    static const struct {
        uint32_t            Width;
        uint32_t            Height;
        uint32_t            RefreshMillihertz;
        uint32_t            PixelClockKhz;
        enum EdidModeSource Source;
    } expected[] = {
        { 1920U, 1080U, 60000U, 148500U, EdidModeDetailed },
        { 4096U, 2160U, 30000U, 297000U, EdidModeVideoCode },
        { 3840U, 2160U, 30000U, 297000U, EdidModeVideoCode },
        { 1920U, 1080U, 50000U, 148500U, EdidModeVideoCode },
        { 1920U, 1080U, 30000U, 74250U, EdidModeVideoCode },
        { 1920U, 1080U, 25000U, 74250U, EdidModeVideoCode },
        { 1600U, 900U, 60000U, 108000U, EdidModeStandard },
        { 1280U, 1024U, 60020U, 108000U, EdidModeStandard },
        { 1440U, 900U, 59901U, 88750U, EdidModeStandard },
        { 1280U, 960U, 60000U, 108000U, EdidModeStandard },
        { 1280U, 800U, 59910U, 71000U, EdidModeStandard },
        { 1280U, 768U, 60352U, 80140U, EdidModeDetailed },
        { 1280U, 720U, 60000U, 74250U, EdidModeDetailed },
        { 1280U, 720U, 50000U, 74250U, EdidModeVideoCode },
        { 1280U, 720U, 30000U, 74250U, EdidModeVideoCode },
        { 1280U, 720U, 25000U, 74250U, EdidModeVideoCode },
        { 1280U, 720U, 24000U, 59400U, EdidModeVideoCode },
        { 1440U, 576U, 50000U, 54000U, EdidModeVideoCode },
        { 1024U, 768U, 60004U, 65000U, EdidModeEstablished },
        { 800U, 600U, 60317U, 40000U, EdidModeEstablished },
        { 720U, 576U, 50000U, 27000U, EdidModeDetailed },
        { 720U, 480U, 59940U, 27000U, EdidModeDetailed },
        { 640U, 480U, 59940U, 25175U, EdidModeVideoCode }
    };
    uint32_t count;

    assert(EdidCheckBaseBlock(g_testHdmiToUsb, &count) == EdidBlockOk && count == TEST_HDMI_TO_USB_BLOCKS);
    assert(EdidCheckExtensionBlock(&g_testHdmiToUsb[EDID_BLOCK_BYTES]) == EdidBlockOk);
    assert(TestParse(g_testHdmiToUsb, TEST_HDMI_TO_USB_BLOCKS, &g_monitor) == OS_EOK);
    assert(strcmp(g_monitor.Name, "HDMI TO USB") == 0);
    assert(g_monitor.Signal == EdidSignalHdmi && g_monitor.MaxTmdsClockKhz == 300000);

    // Its vendor block ends after the highest clock, so it has no part about video.
    assert(!g_monitor.HdmiVideoPart);

    // The two standard timings without a real mode are counted. The codes of the
    // YCbCr 4:2:0 block are neither modes nor counted as unknown codes.
    assert(g_monitor.SkippedMonitorModes == 2 && g_monitor.SkippedVideoCodes == 0);
    assert(g_monitor.SkippedBlocks == 0 && g_monitor.SkippedTimings == 0);
    assert(g_monitor.DroppedModes == 0 && g_monitor.DamagedBlocks == 0);

    assert(g_monitor.ModeCount == 23 && sizeof(expected) / sizeof(expected[0]) == 23);
    for (uint32_t i = 0; i < g_monitor.ModeCount; i++) {
        assert(Timing(i)->HActive == expected[i].Width && Timing(i)->VActive == expected[i].Height);
        assert(Timing(i)->RefreshMillihertz == expected[i].RefreshMillihertz);
        assert(Timing(i)->PixelClockKhz == expected[i].PixelClockKhz);
        assert(g_monitor.Modes[i].Source == expected[i].Source);
        assert(g_monitor.Modes[i].Preferred == (i == 0));
    }
}

// Parses one CTA block behind an empty block 0.
static void
ParseCta(uint8_t* cta)
{
    uint8_t blocks[2 * EDID_BLOCK_BYTES];

    TestBaseBlock(blocks, 3);
    blocks[126] = 1;
    TestSeal(blocks);
    TestSeal(cta);
    memcpy(Block(blocks, 1), cta, EDID_BLOCK_BYTES);
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK);
}

// Vendor blocks of every length, and one of another maker.
static void
TestVendorBlocks(void)
{
    static const uint8_t other[] = { 0x1A, 0x00, 0x00, 0x10, 0x00, 0x00, 60 };
    uint8_t              cta[EDID_BLOCK_BYTES];

    for (uint32_t length = 0; length <= sizeof(g_hdmiVendor); length++) {
        TestCtaBlock(cta);
        TestAddDataBlock(cta, KIND_VENDOR, g_hdmiVendor, length);
        // The byte after the block must not be taken as its clock.
        cta[4 + 1 + length] = length == sizeof(g_hdmiVendor) ? 0 : 0x55;
        ParseCta(cta);
        assert(g_monitor.Signal == (length >= 5 ? EdidSignalHdmi : EdidSignalDvi));
        assert(!g_monitor.HdmiVideoPart);
        assert(g_monitor.MaxTmdsClockKhz == (length >= 7 ? 300000 : 0));
    }

    TestCtaBlock(cta);
    TestAddDataBlock(cta, KIND_VENDOR, other, sizeof(other));
    ParseCta(cta);
    assert(g_monitor.Signal == EdidSignalDvi && g_monitor.MaxTmdsClockKhz == 0);
}

// Writes an HDMI vendor block. flags is its byte 7, and tail what follows it.
static void
AddHdmiVendor(uint8_t* cta, uint8_t flags, const uint8_t* tail, uint32_t length)
{
    uint8_t content[31];

    assert(8 + length <= sizeof(content));
    memcpy(content, g_hdmiVendor, sizeof(g_hdmiVendor));
    content[7] = flags;
    if (length != 0) {
        memcpy(&content[8], tail, length);
    }
    TestAddDataBlock(cta, KIND_VENDOR, content, 8 + length);
}

// The list of HDMI video codes behind the optional parts of the vendor block.
static void
TestHdmiVideoCodes(void)
{
    // Without latency values: 3D byte, 4 codes, the codes, and 3 bytes of 3D
    // structures that must not be read as codes.
    static const uint8_t all[] = { 0x00, (4 << 5) | 3, 1, 2, 3, 4, 1, 2, 3 };
    static const uint8_t strange[] = { 0x80, 7 << 5, 0, 5, 255, 3, 4, 200, 1 };
    // Latency values that look like a count and codes when they are not skipped.
    static const uint8_t two[] = { 0x20, 0x20, 0x00, (1 << 5) | 1, 3, 1 };
    static const uint8_t four[] = { 0x20, 0x20, 0x20, 0x20, 0x00, 1 << 5, 2 };
    uint8_t              cta[EDID_BLOCK_BYTES];

    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0x20, all, sizeof(all));
    ParseCta(cta);
    assert(g_monitor.Signal == EdidSignalHdmi && g_monitor.MaxTmdsClockKhz == 300000);
    assert(g_monitor.HdmiVideoPart);
    assert(g_monitor.ModeCount == 4 && g_monitor.SkippedVideoCodes == 0);
    assert(Timing(0)->HdmiVideoCode == 4 && Timing(0)->HActive == 4096);
    assert(Timing(1)->HdmiVideoCode == 1 && Timing(1)->RefreshMillihertz == 30000);
    assert(Timing(2)->HdmiVideoCode == 2 && Timing(3)->HdmiVideoCode == 3);
    for (uint32_t i = 0; i < 4; i++) {
        assert(Timing(i)->VideoCode == 0 && g_monitor.Modes[i].Source == EdidModeHdmiVideoCode);
        assert(!g_monitor.Modes[i].Preferred);
    }

    // Without the flag for video the bytes mean nothing.
    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0x00, all, sizeof(all));
    ParseCta(cta);
    assert(g_monitor.Signal == EdidSignalHdmi && !g_monitor.HdmiVideoPart);
    assert(g_monitor.ModeCount == 0 && g_monitor.SkippedVideoCodes == 0);

    // The flag alone says that the part is there, also when no code follows.
    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0x20, NULL, 0);
    ParseCta(cta);
    assert(g_monitor.HdmiVideoPart && g_monitor.ModeCount == 0);

    // Unknown numbers, and a count of 7, the largest there is.
    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0x20, strange, sizeof(strange));
    ParseCta(cta);
    assert(g_monitor.ModeCount == 3 && g_monitor.SkippedVideoCodes == 4);

    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0xA0, two, sizeof(two));
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && Timing(0)->HdmiVideoCode == 3);
    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0xE0, four, sizeof(four));
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && Timing(0)->HdmiVideoCode == 2);
    // The second latency flag without the first one adds nothing.
    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0x60, all, sizeof(all));
    ParseCta(cta);
    assert(g_monitor.ModeCount == 4);

    // Every shorter block, for each set of flags. The bytes after the block hold
    // more codes, which must not be read.
    for (uint32_t flags = 0x20; flags < 0x100; flags += 0x40) {
        uint32_t latency = (flags & 0x80) == 0 ? 0 : (flags & 0x40) == 0 ? 2 : 4;

        for (uint32_t length = 0; length <= latency + 6; length++) {
            uint8_t  tail[10] = { 0 };
            uint32_t codes = length > latency + 2 ? length - latency - 2 : 0;

            tail[latency + 1] = 4 << 5;
            for (uint32_t i = 0; i < 4; i++) {
                tail[latency + 2 + i] = (uint8_t)(1 + i);
            }
            TestCtaBlock(cta);
            AddHdmiVendor(cta, (uint8_t)flags, tail, length);
            memcpy(&cta[4 + 1 + 8 + length], &tail[length], latency + 6 - length);
            ParseCta(cta);
            assert(g_monitor.ModeCount == codes && g_monitor.SkippedVideoCodes == 0);
        }
    }

    // A list that is cut by the end of its CTA block.
    TestCtaBlock(cta);
    cta[2] = 127;
    cta[4] = 31;
    cta[36] = 31;
    cta[68] = 31;
    cta[100] = 14;
    cta[115] = (KIND_VENDOR << 5) | 11;
    memcpy(&cta[116], g_hdmiVendor, sizeof(g_hdmiVendor));
    cta[123] = 0x20;
    cta[125] = 7 << 5;
    cta[126] = 1;
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && Timing(0)->HdmiVideoCode == 1);

    // A vendor block of 8 bytes at the very end, whose flags promise so much that
    // the count would lie past the whole EDID.
    cta[100] = 17;
    cta[118] = (KIND_VENDOR << 5) | 8;
    memcpy(&cta[119], g_hdmiVendor, sizeof(g_hdmiVendor));
    cta[126] = 0xE0;
    ParseCta(cta);
    assert(g_monitor.ModeCount == 0 && g_monitor.Signal == EdidSignalHdmi);
}

// A mode that more than one list names, or a detailed timing.
static void
TestHdmiVideoCodeDuplicates(void)
{
    static const uint8_t first[] = { 0x00, 1 << 5, 1 };
    static const uint8_t none[] = { 0x00, 0x00 };
    static const uint8_t code95[] = { 95 };
    static const uint8_t code105[] = { 105 };
    static const uint8_t others[] = { 98, 99, 16 };
    static const uint8_t audio[] = { 0x09, 0x07, 0x07 };
    struct TestDetailed  timing = {
        29700U, 3840U, 560U, 176U, 88U, 2160U, 90U, 8U, 10U, 0, 0,
        TEST_SYNC_SEPARATE | TEST_SYNC_V_HIGH | TEST_SYNC_H_HIGH
    };
    uint8_t              cta[EDID_BLOCK_BYTES];

    // Video code 95 and HDMI code 1 are one mode with both numbers.
    for (uint32_t order = 0; order < 2; order++) {
        TestCtaBlock(cta);
        if (order == 0) {
            TestAddDataBlock(cta, KIND_VIDEO, code95, sizeof(code95));
        }
        AddHdmiVendor(cta, 0x20, first, sizeof(first));
        if (order == 1) {
            TestAddDataBlock(cta, KIND_VIDEO, code95, sizeof(code95));
        }
        ParseCta(cta);
        assert(g_monitor.ModeCount == 1);
        assert(Timing(0)->VideoCode == 95 && Timing(0)->HdmiVideoCode == 1);
        assert(g_monitor.Modes[0].Source == (order == 0 ? EdidModeVideoCode : EdidModeHdmiVideoCode));
    }

    // Video code 105 has the same timing with another shape. The first one stays
    // and takes no number from the other.
    TestCtaBlock(cta);
    TestAddDataBlock(cta, KIND_VIDEO, code105, sizeof(code105));
    AddHdmiVendor(cta, 0x20, first, sizeof(first));
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && Timing(0)->Shape == EdidShape64To27);
    assert(Timing(0)->VideoCode == 105 && Timing(0)->HdmiVideoCode == 0);
    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0x20, first, sizeof(first));
    TestAddDataBlock(cta, KIND_VIDEO, code105, sizeof(code105));
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && Timing(0)->Shape == EdidShape16To9);
    assert(Timing(0)->VideoCode == 0 && Timing(0)->HdmiVideoCode == 1);

    // The same when a detailed timing without a code came first.
    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0x20, first, sizeof(first));
    TestAddDataBlock(cta, KIND_VIDEO, code105, sizeof(code105));
    TestWriteDetailed(cta, cta[2], &timing);
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && g_monitor.Modes[0].Source == EdidModeDetailed);
    assert(Timing(0)->VideoCode == 0 && Timing(0)->HdmiVideoCode == 1);

    // A monitor that takes HDMI codes gets the number for each of the four modes,
    // also when its list is empty. Code 99 is not one of them.
    TestCtaBlock(cta);
    TestAddDataBlock(cta, KIND_VIDEO, others, sizeof(others));
    AddHdmiVendor(cta, 0x20, none, sizeof(none));
    TestWriteDetailed(cta, cta[2], &timing);
    ParseCta(cta);
    assert(g_monitor.ModeCount == 4);
    assert(Timing(0)->VideoCode == 99 && Timing(0)->HdmiVideoCode == 0);
    assert(Timing(1)->VideoCode == 98 && Timing(1)->HdmiVideoCode == 4);
    assert(Timing(2)->HActive == 3840 && Timing(2)->HdmiVideoCode == 1 && Timing(2)->VideoCode == 0);
    assert(Timing(3)->VideoCode == 16 && Timing(3)->HdmiVideoCode == 0);

    // The slower clock of the mode (29.97 Hz) has the same number.
    timing.Clock10Khz = 29670;
    TestCtaBlock(cta);
    AddHdmiVendor(cta, 0x20, none, sizeof(none));
    TestWriteDetailed(cta, cta[2], &timing);
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && Timing(0)->HdmiVideoCode == 1);

    // A monitor without that part of the vendor block gets no HDMI codes. The
    // first byte of the audio block after it would have the flag.
    TestCtaBlock(cta);
    TestAddDataBlock(cta, KIND_VIDEO, code95, sizeof(code95));
    TestAddDataBlock(cta, KIND_VENDOR, g_hdmiVendor, sizeof(g_hdmiVendor));
    TestAddDataBlock(cta, 1, audio, sizeof(audio));
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && Timing(0)->VideoCode == 95 && Timing(0)->HdmiVideoCode == 0);
}

// Offsets and lengths in a CTA block that point outside of it.
static void
TestCtaBounds(void)
{
    static const uint8_t codes[] = { 16, 4, 31 };
    uint8_t              cta[EDID_BLOCK_BYTES];

    // The data block says 31 bytes, and the data blocks end after 3 of them.
    TestCtaBlock(cta);
    TestAddDataBlock(cta, KIND_VIDEO, codes, sizeof(codes));
    cta[4] |= 31;
    ParseCta(cta);
    assert(g_monitor.ModeCount == 0 && g_monitor.SkippedVideoCodes == 0);

    // One byte too long is too long.
    cta[4] = (KIND_VIDEO << 5) | 4;
    ParseCta(cta);
    assert(g_monitor.ModeCount == 0);

    // A good block before the bad one is used.
    TestCtaBlock(cta);
    TestAddDataBlock(cta, KIND_VIDEO, codes, sizeof(codes));
    TestAddDataBlock(cta, KIND_VENDOR, g_hdmiVendor, sizeof(g_hdmiVendor));
    cta[8] |= 31;
    ParseCta(cta);
    assert(g_monitor.ModeCount == 3 && g_monitor.Signal == EdidSignalDvi);

    // The last data block ends at the checksum.
    TestCtaBlock(cta);
    cta[2] = 127;
    cta[4] = 31;
    cta[36] = 31;
    cta[68] = 31;
    cta[100] = (KIND_VIDEO << 5) | 26;
    memset(&cta[101], 16, 26);
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && g_monitor.SkippedVideoCodes == 0);

    // Offsets of the timings past the block, and below the data blocks.
    for (uint32_t offset = 0; offset < 256; offset++) {
        TestCtaBlock(cta);
        cta[2] = (uint8_t)offset;
        if (offset >= 1 && offset < 4) {
            // Bytes at the wrong offset look like a timing.
            TestWriteDetailed(cta, 4, &g_test1080p60);
        }
        ParseCta(cta);
        assert(g_monitor.ModeCount == 0);
        assert(offset < 128 || g_monitor.SkippedTimings == 0);
    }

    // Six timings fit after an offset of 4, and the last one ends before the
    // checksum. With an offset of 110 none fits.
    TestCtaBlock(cta);
    for (uint32_t i = 0; i < 6; i++) {
        struct TestDetailed timing = g_test1080p60;

        timing.Clock10Khz += i * 100;
        TestWriteDetailed(cta, 4 + i * 18, &timing);
    }
    ParseCta(cta);
    assert(g_monitor.ModeCount == 6 && g_monitor.SkippedTimings == 0);
    for (uint32_t i = 0; i < 6; i++) {
        assert(!g_monitor.Modes[i].Preferred); // Only block 0 has a preferred mode.
    }
    TestCtaBlock(cta);
    cta[2] = 110;
    memset(&cta[110], 0x44, 17);
    cta[4] = 31;
    cta[36] = 31;
    cta[68] = 31;
    cta[100] = 9;
    ParseCta(cta);
    assert(g_monitor.ModeCount == 0 && g_monitor.SkippedTimings == 0);

    // Before revision 3 the bytes before the timings are no data blocks.
    TestCtaBlock(cta);
    TestAddDataBlock(cta, KIND_VIDEO, codes, sizeof(codes));
    cta[1] = 1;
    TestWriteDetailed(cta, cta[2], &g_test1440p60);
    ParseCta(cta);
    assert(g_monitor.ModeCount == 1 && Timing(0)->HActive == 2560);
}

// The mark for a native mode is a part of the code from 65 on.
static void
TestNativeCodes(void)
{
    static const uint8_t codes[] = { 1 | 0x80, 64 | 0x80, 65, 113, 128, 193, 255 };
    uint8_t              cta[EDID_BLOCK_BYTES];

    TestCtaBlock(cta);
    TestAddDataBlock(cta, KIND_VIDEO, codes, sizeof(codes));
    ParseCta(cta);
    assert(g_monitor.ModeCount == 4 && g_monitor.SkippedVideoCodes == 3);
    assert(Timing(0)->VideoCode == 113 && Timing(1)->VideoCode == 64);
    assert(Timing(2)->VideoCode == 65 && Timing(2)->Shape == EdidShape64To27);
    assert(Timing(3)->VideoCode == 1);
}

// An old monitor with nothing but standard and established timings.
static void
TestOldMonitor(void)
{
    uint8_t           block[EDID_BLOCK_BYTES];
    const EdidMode_t* mode;

    TestBaseBlock(block, 2);
    block[20] = 0;                       // Analog input.
    block[35] = 0xA5;                    // 720x400@70, 640x480@60, 640x480@75, 800x600@60
    block[36] = 0x18;                    // 1024x768 interlaced, 1024x768@60
    block[37] = 0x80;                    // 1152x864@75
    TestWriteStandard(block, 38, 1280, 2, 75);  // 1280x1024
    TestWriteStandard(block, 40, 1600, 1, 65);  // 1600x1200
    TestWriteStandard(block, 42, 1280, 3, 60);  // 1280x720
    TestWriteStandard(block, 44, 1024, 1, 77);  // No table has it.
    TestWriteStandard(block, 46, 1280, 2, 120); // Only with short pauses.
    block[48] = block[49] = 0x00;
    block[50] = block[51] = 0x20;
    TestWriteStandard(block, 52, 1280, 0, 60);  // 1:1 before revision 3.
    TestSeal(block);

    assert(TestParse(block, 1, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == 9);
    assert(g_monitor.SkippedMonitorModes == 4);
    for (uint32_t i = 0; i < g_monitor.ModeCount; i++) {
        assert(!g_monitor.Modes[i].Preferred);
        assert(i == 0 || Timing(i - 1)->HActive * Timing(i - 1)->VActive >= Timing(i)->HActive * Timing(i)->VActive);
    }
    assert(Timing(0)->HActive == 1600 && Timing(0)->PixelClockKhz == 175500);
    assert(g_monitor.Modes[0].Source == EdidModeStandard);
    assert(Timing(1)->HActive == 1280 && Timing(1)->VActive == 1024);
    assert(Timing(1)->Shape == EdidShapeOther);
    mode = TestFindMode(&g_monitor, 1152, 864, 75000);
    assert(mode != NULL && mode->Source == EdidModeEstablished);
    mode = TestFindMode(&g_monitor, 720, 400, 70082);
    assert(mode != NULL && mode->Source == EdidModeEstablished);
    assert(TestFindMode(&g_monitor, 640, 480, 59940) != NULL);
    assert(TestFindMode(&g_monitor, 640, 480, 75000) != NULL);
    assert(TestFindMode(&g_monitor, 800, 600, 60317) != NULL);
    assert(TestFindMode(&g_monitor, 1024, 768, 60004) != NULL);
    mode = TestFindMode(&g_monitor, 1280, 720, 60000);
    assert(mode != NULL && mode->Timing.VideoCode == 4);
}

// The two descriptors that hold more standard and established timings.
static void
TestTimingDescriptors(void)
{
    // Byte 5 is the version. Bits: 640x350@85, 1280x768@60 short,
    // 1920x1440@75 (the last bit in use) and an unused bit after it.
    static const uint8_t three[] = { 0x0A, 0x80, 0x80, 0x00, 0x00, 0x00, 0x18 };
    uint8_t              content[12];
    uint8_t              block[EDID_BLOCK_BYTES];

    TestBaseBlock(block, 4);
    memset(content, 0x01, sizeof(content));
    TestWriteStandard(content, 0, 1680, 0, 60);
    TestWriteStandard(content, 10, 1600, 3, 60);
    TestWriteDescriptor(block, 72, TEST_TAG_STANDARD, content, sizeof(content));
    TestWriteDescriptor(block, 90, TEST_TAG_ESTABLISHED_THREE, three, sizeof(three));
    TestSeal(block);

    assert(TestParse(block, 1, &g_monitor) == OS_EOK);
    assert(g_monitor.SkippedMonitorModes == 0 && g_monitor.SkippedTimings == 0);
    assert(g_monitor.ModeCount == 5);
    assert(Timing(0)->HActive == 1920 && Timing(0)->VActive == 1440 && Timing(0)->PixelClockKhz == 297000);
    assert(Timing(1)->HActive == 1680 && Timing(1)->PixelClockKhz == 146250);
    assert(g_monitor.Modes[1].Source == EdidModeStandard);
    assert(Timing(2)->HActive == 1600 && Timing(2)->VActive == 900 && Timing(2)->PixelClockKhz == 108000);
    assert(Timing(3)->HActive == 1280 && Timing(3)->PixelClockKhz == 68250);
    assert(Timing(4)->HActive == 640 && Timing(4)->VActive == 350);
}

// Returns the clock of the only mode that a standard timing gives.
static uint32_t
StandardClock(uint8_t* block, uint32_t width, uint32_t shape, uint32_t refreshHz)
{
    TestWriteStandard(block, 38, width, shape, refreshHz);
    TestSeal(block);
    assert(TestParse(block, 1, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount + g_monitor.SkippedMonitorModes == 1);
    return g_monitor.ModeCount == 0 ? 0 : Timing(0)->PixelClockKhz;
}

// Which row a standard timing gets when the table has more than one.
static void
TestReducedBlanking(void)
{
    // 48 to 75 Hz, 30 to 90 kHz, 170 MHz, formula CVT, version, two bytes of
    // sizes, shapes, and the flag for short pauses.
    static const uint8_t cvt[] = { 48, 75, 30, 90, 17, 0x04, 0x11, 0, 0xF0, 0xF8, 0x10, 0, 60 };
    uint8_t              content[sizeof(cvt)];
    uint8_t              block[EDID_BLOCK_BYTES];

    // Revision 4 without the descriptor: long pauses.
    TestBaseBlock(block, 4);
    assert(StandardClock(block, 1920, 0, 60) == 193250);
    assert(StandardClock(block, 1280, 2, 120) == 0);

    memcpy(content, cvt, sizeof(cvt));
    TestWriteDescriptor(block, 108, TEST_TAG_LIMITS, content, sizeof(content));
    assert(StandardClock(block, 1920, 0, 60) == 154000);
    assert(StandardClock(block, 1280, 2, 120) == 187250);
    assert(StandardClock(block, 1280, 2, 75) == 135000);  // Only with a long pause.
    assert(StandardClock(block, 1600, 3, 60) == 108000);  // Values of its own.

    content[10] = 0x08; // Long pauses only.
    TestWriteDescriptor(block, 108, TEST_TAG_LIMITS, content, sizeof(content));
    assert(StandardClock(block, 1920, 0, 60) == 193250);
    content[10] = 0x10;
    content[5] = 0x02;  // Another formula, so byte 15 means something else.
    TestWriteDescriptor(block, 108, TEST_TAG_LIMITS, content, sizeof(content));
    assert(StandardClock(block, 1920, 0, 60) == 193250);

    // Before revision 4 a digital monitor counts as one with short pauses, and
    // the descriptor has no such flag.
    TestBaseBlock(block, 3);
    assert(StandardClock(block, 1920, 0, 60) == 154000);
    block[20] = 0;
    TestWriteDescriptor(block, 108, TEST_TAG_LIMITS, cvt, sizeof(cvt));
    assert(StandardClock(block, 1920, 0, 60) == 193250);

    // The two sizes that stand for 1366x768, which the table has at 60 Hz.
    assert(StandardClock(block, 1360, 3, 60) == 85500 && Timing(0)->HActive == 1366);
    assert(StandardClock(block, 1368, 3, 60) == 85500 && Timing(0)->HActive == 1366);
    assert(StandardClock(block, 1360, 3, 75) == 0);
    // The rate in the name counts: 640x480 at 72 Hz runs at 72.8 Hz.
    assert(StandardClock(block, 640, 1, 72) == 31500);
}

// A standard timing does not add a second mode of the same size and rate.
static void
TestStandardAfterDetailed(void)
{
    static const struct TestDetailed reduced = {
        15400U, 1920U, 160U, 48U, 32U, 1200U, 35U, 3U, 6U, 0, 0, TEST_SYNC_SEPARATE | TEST_SYNC_H_HIGH
    };
    // 1280x1024 with 60 fields for each second.
    static const struct TestDetailed fields = {
        5403U, 1280U, 408U, 48U, 112U, 512U, 21U, 2U, 5U, 0, 0,
        TEST_SYNC_SEPARATE | TEST_INTERLACED
    };
    uint8_t block[EDID_BLOCK_BYTES];

    TestBaseBlock(block, 4);
    TestWriteDetailed(block, 54, &reduced);
    TestWriteStandard(block, 38, 1920, 0, 60);
    TestWriteStandard(block, 40, 1920, 0, 75);
    TestSeal(block);
    assert(TestParse(block, 1, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == 2 && g_monitor.SkippedMonitorModes == 0);
    assert(Timing(0)->PixelClockKhz == 154000 && g_monitor.Modes[0].Preferred);
    assert(Timing(1)->RefreshMillihertz == 74930);

    // An interlaced mode does not stand in for a progressive one.
    TestBaseBlock(block, 4);
    memset(&block[38], 0x01, 16);
    TestWriteDetailed(block, 54, &fields);
    TestWriteStandard(block, 38, 1280, 2, 60);
    TestSeal(block);
    assert(TestParse(block, 1, &g_monitor) == OS_EOK && g_monitor.ModeCount == 2);
    assert(Timing(0)->Scan == EdidScanInterlaced && Timing(1)->Scan == EdidScanProgressive);
    assert(Timing(0)->HActive == Timing(1)->HActive && Timing(0)->VActive == Timing(1)->VActive);
}

// Four blocks: a CTA block, one of an unknown kind, and another CTA block.
static void
TestManyBlocks(void)
{
    static const uint8_t first[] = { 16 };
    static const uint8_t second[] = { 4 };
    uint8_t              blocks[(EDID_MAX_BLOCKS + 2) * EDID_BLOCK_BYTES];
    uint32_t             count;

    TestBaseBlock(blocks, 4);
    blocks[126] = 3;
    TestSeal(blocks);
    TestCtaBlock(Block(blocks, 1));
    TestAddDataBlock(Block(blocks, 1), KIND_VIDEO, first, sizeof(first));
    TestSeal(Block(blocks, 1));
    TestCtaBlock(Block(blocks, 2));
    TestAddDataBlock(Block(blocks, 2), KIND_VIDEO, first, sizeof(first));
    Block(blocks, 2)[0] = 0x70;
    TestSeal(Block(blocks, 2));
    TestCtaBlock(Block(blocks, 3));
    TestAddDataBlock(Block(blocks, 3), KIND_VIDEO, second, sizeof(second));
    TestSeal(Block(blocks, 3));

    assert(EdidCheckBaseBlock(blocks, &count) == EdidBlockOk && count == 4);
    assert(TestParse(blocks, 4, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == 2 && g_monitor.SkippedBlocks == 1);

    // The caller read fewer blocks than there are.
    assert(TestParse(blocks, 3, &g_monitor) == OS_EOK && g_monitor.ModeCount == 1);
    assert(TestParse(blocks, 1, &g_monitor) == OS_EOK && g_monitor.ModeCount == 0);

    // A list of tags is no unknown block.
    Block(blocks, 2)[0] = 0xF0;
    TestSeal(Block(blocks, 2));
    assert(TestParse(blocks, 4, &g_monitor) == OS_EOK && g_monitor.SkippedBlocks == 0);

    assert(g_monitor.DamagedBlocks == 0);

    // A CTA block with a wrong checksum is used and counted.
    Block(blocks, 1)[100] ^= 1;
    assert(EdidCheckExtensionBlock(Block(blocks, 1)) == EdidBlockBadChecksum);
    assert(EdidCheckExtensionBlock(Block(blocks, 3)) == EdidBlockOk);
    assert(TestParse(blocks, 4, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == 2 && g_monitor.DamagedBlocks == 1 && g_monitor.SkippedBlocks == 0);

    // Any other damaged block is left out, and the block after it is read.
    Block(blocks, 2)[100] ^= 1;
    assert(TestParse(blocks, 4, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == 2 && g_monitor.DamagedBlocks == 1 && g_monitor.SkippedBlocks == 1);
    Block(blocks, 1)[0] = 0x70;
    assert(TestParse(blocks, 4, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == 1 && Timing(0)->VideoCode == 4);
    assert(g_monitor.DamagedBlocks == 0 && g_monitor.SkippedBlocks == 2);

    // Blocks that block 0 does not announce are not read.
    blocks[126] = 2;
    TestSeal(blocks);
    assert(TestParse(blocks, 4, &g_monitor) == OS_EOK && g_monitor.ModeCount == 0);

    // More blocks than the library reads.
    blocks[126] = 255;
    TestSeal(blocks);
    assert(EdidCheckBaseBlock(blocks, &count) == EdidBlockOk && count == EDID_MAX_BLOCKS);
    for (uint32_t i = 1; i < EDID_MAX_BLOCKS + 2; i++) {
        uint8_t code = i < EDID_MAX_BLOCKS ? 16 : 4;

        TestCtaBlock(Block(blocks, i));
        TestAddDataBlock(Block(blocks, i), KIND_VIDEO, &code, 1);
        TestSeal(Block(blocks, i));
    }
    assert(TestParse(blocks, EDID_MAX_BLOCKS + 2, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == 1 && Timing(0)->VideoCode == 16);
}

static void
TestDamagedBase(void)
{
    uint8_t  good[EDID_BLOCK_BYTES];
    uint8_t  block[EDID_BLOCK_BYTES];
    uint32_t count;

    TestBaseBlock(good, 3);
    TestWriteDetailed(good, 54, &g_test1080p60);
    good[126] = 1;
    TestSeal(good);

    // Up to two wrong header bytes are accepted, three are not.
    memcpy(block, good, sizeof(block));
    block[0] = 0x12;
    assert(EdidCheckBaseBlock(block, &count) == EdidBlockOk && count == 2);
    block[7] = 0x34;
    assert(EdidCheckBaseBlock(block, &count) == EdidBlockOk && count == 2);
    assert(TestParse(block, 1, &g_monitor) == OS_EOK && g_monitor.ModeCount == 1);
    block[3] = 0x00;
    assert(EdidCheckBaseBlock(block, &count) == EdidBlockBadHeader && count == 0);
    assert(TestParse(block, 1, &g_monitor) == OS_EPROTOCOL && g_monitor.ModeCount == 0);

    memcpy(block, good, sizeof(block));
    block[60] ^= 0x10;
    assert(EdidCheckBaseBlock(block, &count) == EdidBlockBadChecksum && count == 0);
    assert(TestParse(block, 1, &g_monitor) == OS_EPROTOCOL && g_monitor.ModeCount == 0);

    memcpy(block, good, sizeof(block));
    block[18] = 2;
    TestSeal(block);
    assert(EdidCheckBaseBlock(block, &count) == EdidBlockBadVersion && count == 0);

    memset(block, 0, sizeof(block));
    assert(EdidCheckBaseBlock(block, &count) == EdidBlockBadHeader);

    assert(EdidParse(good, 1, NULL) == OS_EINVALPARAMS);
    assert(EdidParse(NULL, 1, &g_monitor) == OS_EINVALPARAMS);
    memset(&g_monitor, 0xA5, sizeof(g_monitor));
    assert(EdidParse(good, 0, &g_monitor) == OS_EINVALPARAMS && g_monitor.ModeCount == 0);

    assert(strcmp(EdidBlockCheckText(EdidBlockBadChecksum), "bad checksum") == 0);
    assert(strcmp(EdidModeSourceText(EdidModeVideoCode), "video code") == 0);
}

// Parses a block 0 with one detailed timing.
static void
ParseDetailed(const struct TestDetailed* timing)
{
    uint8_t block[EDID_BLOCK_BYTES];

    TestBaseBlock(block, 3);
    TestWriteDetailed(block, 54, timing);
    TestSeal(block);
    assert(TestParse(block, 1, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount + g_monitor.SkippedTimings == 1);
}

static void
TestDetailedTimings(void)
{
    // 1080i at 60 fields: 540 lines and 22 lines of pause in each field.
    static const struct TestDetailed fields = {
        7425U, 1920U, 280U, 88U, 44U, 540U, 22U, 2U, 5U, 0, 0,
        TEST_SYNC_SEPARATE | TEST_SYNC_V_HIGH | TEST_SYNC_H_HIGH | TEST_INTERLACED
    };
    static const struct TestDetailed old = {
        2700U, 720U, 138U, 16U, 62U, 480U, 45U, 9U, 6U, 160U, 90U, TEST_SYNC_SEPARATE
    };
    struct TestDetailed timing;
    uint8_t             block[EDID_BLOCK_BYTES];

    // Sizes and pulses that make no picture.
    timing = g_test1080p60; timing.HActive = 0; ParseDetailed(&timing);
    assert(g_monitor.SkippedTimings == 1);
    timing = g_test1080p60; timing.VActive = 0; ParseDetailed(&timing);
    assert(g_monitor.SkippedTimings == 1);
    timing = g_test1080p60; timing.HActive = 63; ParseDetailed(&timing);
    assert(g_monitor.SkippedTimings == 1);
    timing = g_test1080p60; timing.HActive = 64; ParseDetailed(&timing);
    assert(g_monitor.ModeCount == 1);
    timing = g_test1080p60; timing.HSyncWidth = 0; ParseDetailed(&timing);
    assert(g_monitor.SkippedTimings == 1);
    timing = g_test1080p60; timing.VSyncWidth = 0; ParseDetailed(&timing);
    assert(g_monitor.SkippedTimings == 1);
    timing = g_test1080p60; timing.HBlank = 131; ParseDetailed(&timing);
    assert(g_monitor.SkippedTimings == 1);
    timing = g_test1080p60; timing.HBlank = 132; ParseDetailed(&timing);
    assert(g_monitor.ModeCount == 1 && Timing(0)->HBackPorch == 0);
    timing = g_test1080p60; timing.VBlank = 8; ParseDetailed(&timing);
    assert(g_monitor.SkippedTimings == 1);
    timing = g_test1080p60; timing.Flags |= TEST_STEREO; ParseDetailed(&timing);
    assert(g_monitor.SkippedTimings == 1);

    ParseDetailed(&fields);
    assert(Timing(0)->Scan == EdidScanInterlaced && Timing(0)->VActive == 1080);
    assert(Timing(0)->VFrontPorch == 4 && Timing(0)->VSyncWidth == 10 && Timing(0)->VBackPorch == 31);
    assert(Timing(0)->VTotal == 1125 && Timing(0)->RefreshMillihertz == 60000);
    assert(Timing(0)->VideoCode == 0);

    // The size in millimetres tells the shape of an old television mode, and
    // the shape tells which of the two codes it has.
    ParseDetailed(&old);
    assert(Timing(0)->Shape == EdidShape16To9 && Timing(0)->VideoCode == 3);
    timing = old; timing.WidthMm = 400; timing.HeightMm = 300; ParseDetailed(&timing);
    assert(Timing(0)->Shape == EdidShape4To3 && Timing(0)->VideoCode == 2);
    timing = old; timing.WidthMm = 0; timing.HeightMm = 0; ParseDetailed(&timing);
    assert(Timing(0)->VideoCode == 2);

    // Square pixels: the size in millimetres does not matter.
    timing = g_test1080p60; timing.WidthMm = 400; timing.HeightMm = 300; ParseDetailed(&timing);
    assert(Timing(0)->Shape == EdidShape16To9 && Timing(0)->VideoCode == 16);

    // The two clocks of a television mode have one code. Other clocks have none.
    timing = g_test1080p60; timing.Clock10Khz = 14835; ParseDetailed(&timing);
    assert(Timing(0)->VideoCode == 16 && Timing(0)->RefreshMillihertz == 59939);
    timing = g_test1080p60; timing.Clock10Khz = 14865; ParseDetailed(&timing);
    assert(Timing(0)->VideoCode == 0);
    timing = old; timing.Clock10Khz = 2703; ParseDetailed(&timing);
    assert(Timing(0)->VideoCode == 3);
    timing = old; timing.Clock10Khz = 2697; ParseDetailed(&timing);
    assert(Timing(0)->VideoCode == 0);
    timing = g_test1080p60; timing.HBlank = 720; timing.HFrontPorch = 528; ParseDetailed(&timing);
    assert(Timing(0)->VideoCode == 31);
    timing.Clock10Khz = 14835; ParseDetailed(&timing); // 50 Hz has one clock only.
    assert(Timing(0)->VideoCode == 0);

    // A code above 64 is never given to a mode by its timing: 1680x720 at
    // 60 Hz is code 83.
    timing = (struct TestDetailed) { 9900U, 1680U, 520U, 260U, 40U, 720U, 30U, 5U, 5U, 0, 0,
        TEST_SYNC_SEPARATE | TEST_SYNC_V_HIGH | TEST_SYNC_H_HIGH };
    ParseDetailed(&timing);
    assert(Timing(0)->VideoCode == 0 && Timing(0)->Shape == EdidShape64To27);

    // Before revision 4 a bit of block 0 says if there is a preferred mode. From
    // revision 4 on the bit means something else.
    for (uint8_t revision = 0; revision <= 4; revision++) {
        for (uint32_t bit = 0; bit < 2; bit++) {
            TestBaseBlock(block, revision);
            block[24] = bit != 0 ? 0x02 : 0xFD;
            TestWriteDetailed(block, 54, &g_test1080p60);
            TestWriteDetailed(block, 72, &g_test1440p60);
            TestSeal(block);
            assert(TestParse(block, 1, &g_monitor) == OS_EOK && g_monitor.ModeCount == 2);
            if (revision >= 4 || bit != 0) {
                assert(g_monitor.Modes[0].Preferred && Timing(0)->HActive == 1920);
            } else {
                assert(!g_monitor.Modes[0].Preferred && Timing(0)->HActive == 2560);
            }
            assert(!g_monitor.Modes[1].Preferred);
        }
    }

    // The first timing that makes a picture is the preferred one.
    TestBaseBlock(block, 3);
    timing = g_test1080p60;
    timing.HActive = 0;
    TestWriteDetailed(block, 54, &timing);
    TestWriteDetailed(block, 72, &g_test1080p60);
    TestWriteDetailed(block, 90, &g_test1440p60);
    TestSeal(block);
    assert(TestParse(block, 1, &g_monitor) == OS_EOK && g_monitor.ModeCount == 2);
    assert(g_monitor.Modes[0].Preferred && Timing(0)->HActive == 1920);
    assert(!g_monitor.Modes[1].Preferred && Timing(1)->HActive == 2560);
}

// Modes with the same timing values from several parts of the EDID.
static void
TestDuplicates(void)
{
    static const uint8_t codes[] = { 1, 1, 4 };
    uint8_t              blocks[2 * EDID_BLOCK_BYTES];
    struct TestDetailed  timing;

    TestBaseBlock(blocks, 3);
    blocks[35] = 0x20;                          // 640x480@60
    TestWriteStandard(blocks, 38, 640, 1, 60);
    TestWriteStandard(blocks, 40, 1280, 3, 60); // 1280x720
    blocks[126] = 1;
    TestSeal(blocks);
    TestCtaBlock(Block(blocks, 1));
    TestAddDataBlock(Block(blocks, 1), KIND_VIDEO, codes, sizeof(codes));
    TestSeal(Block(blocks, 1));
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK && g_monitor.ModeCount == 2);
    assert(Timing(0)->VideoCode == 4 && Timing(1)->VideoCode == 1);
    assert(g_monitor.Modes[1].Source == EdidModeVideoCode);

    // A detailed timing holds 25.175 MHz as 25.17 or 25.18.
    timing = (struct TestDetailed) { 2518U, 640U, 160U, 16U, 96U, 480U, 45U, 10U, 2U, 0, 0, TEST_SYNC_SEPARATE };
    TestWriteDetailed(blocks, 54, &timing);
    TestSeal(blocks);
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK && g_monitor.ModeCount == 2);
    assert(g_monitor.Modes[0].Preferred && Timing(0)->VideoCode == 1);
    assert(g_monitor.Modes[0].Source == EdidModeDetailed);

    // One step more is another mode, and so is another pulse polarity.
    timing.Clock10Khz = 2519;
    TestWriteDetailed(blocks, 54, &timing);
    TestSeal(blocks);
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK && g_monitor.ModeCount == 3);
    timing.Clock10Khz = 2518;
    timing.Flags |= TEST_SYNC_H_HIGH;
    TestWriteDetailed(blocks, 54, &timing);
    TestSeal(blocks);
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK && g_monitor.ModeCount == 3);

    // The same timing twice in block 0 keeps the mark of the first.
    TestBaseBlock(blocks, 3);
    TestWriteDetailed(blocks, 54, &g_test1080p60);
    TestWriteDetailed(blocks, 72, &g_test1080p60);
    TestSeal(blocks);
    assert(TestParse(blocks, 1, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == 1 && g_monitor.Modes[0].Preferred);
}

static void
TestSorting(void)
{
    // 1080p at 50 and 60, 720p at 60 and 50, and 1080p at 30.
    static const uint8_t codes[] = { 19, 34, 31, 4, 16 };
    static const uint8_t sorted[] = { 0, 16, 31, 34, 4, 0, 19 };
    // The preferred mode is small. The second timing is 1280x720 at 60 Hz with
    // a longer line, so only its clock is higher.
    static const struct TestDetailed small = {
        4000U, 800U, 256U, 40U, 128U, 600U, 28U, 1U, 4U, 0, 0, TEST_SYNC_SEPARATE
    };
    static const struct TestDetailed slow = {
        5940U, 1280U, 40U, 10U, 20U, 720U, 30U, 5U, 5U, 0, 0, TEST_SYNC_SEPARATE
    };
    uint8_t blocks[2 * EDID_BLOCK_BYTES];

    TestBaseBlock(blocks, 3);
    TestWriteDetailed(blocks, 54, &small);
    TestWriteDetailed(blocks, 72, &slow);
    blocks[126] = 1;
    TestSeal(blocks);
    TestCtaBlock(Block(blocks, 1));
    TestAddDataBlock(Block(blocks, 1), KIND_VIDEO, codes, sizeof(codes));
    TestSeal(Block(blocks, 1));
    assert(TestParse(blocks, 2, &g_monitor) == OS_EOK && g_monitor.ModeCount == sizeof(sorted));
    for (uint32_t i = 0; i < sizeof(sorted); i++) {
        assert(Timing(i)->VideoCode == sorted[i]);
    }
    assert(g_monitor.Modes[0].Preferred && Timing(0)->HActive == 800);
    assert(Timing(5)->PixelClockKhz == 59400 && Timing(5)->RefreshMillihertz == 60000);

    // Two modes that are equal in every step stay in the order they came in.
    TestBaseBlock(blocks, 3);
    TestWriteDetailed(blocks, 54, &g_test1440p60);
    TestWriteDetailed(blocks, 72, &g_test1080p60);
    for (uint32_t i = 0; i < 2; i++) {
        struct TestDetailed same = g_test1080p60;

        same.HFrontPorch = 80 - i * 8;
        TestWriteDetailed(blocks, 90 + i * 18, &same);
    }
    TestSeal(blocks);
    assert(TestParse(blocks, 1, &g_monitor) == OS_EOK && g_monitor.ModeCount == 4);
    assert(Timing(1)->HFrontPorch == 88 && Timing(2)->HFrontPorch == 80 && Timing(3)->HFrontPorch == 72);
}

// More modes than the list holds: seven blocks with all video codes and other
// timings in each.
static void
TestFullList(void)
{
    static uint8_t      blocks[EDID_MAX_BLOCKS * EDID_BLOCK_BYTES];
    uint8_t             codes[31];
    struct TestDetailed timing = g_test1080p60;
    uint8_t             three[] = { 0x0A, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xF0 };

    TestBaseBlock(blocks, 4);
    TestWriteDetailed(blocks, 54, &g_test1080p60);
    TestWriteDescriptor(blocks, 72, TEST_TAG_ESTABLISHED_THREE, three, sizeof(three));
    memset(&blocks[35], 0xFF, 2);
    blocks[126] = EDID_MAX_BLOCKS - 1;
    TestSeal(blocks);
    for (uint32_t i = 1; i < EDID_MAX_BLOCKS; i++) {
        TestCtaBlock(Block(blocks, i));
        if (i <= 4) {
            for (uint32_t k = 0; k < sizeof(codes); k++) {
                codes[k] = (uint8_t)(1 + (i - 1) * 31 + k);
                if (codes[k] >= 128) {
                    codes[k] = 16;
                }
            }
            TestAddDataBlock(Block(blocks, i), KIND_VIDEO, codes, sizeof(codes));
        }
        for (uint32_t at = Block(blocks, i)[2]; at + 18 <= 127; at += 18) {
            timing.Clock10Khz += 10;
            TestWriteDetailed(Block(blocks, i), at, &timing);
        }
        TestSeal(Block(blocks, i));
    }
    assert(TestParse(blocks, EDID_MAX_BLOCKS, &g_monitor) == OS_EOK);
    assert(g_monitor.ModeCount == EDID_MAX_MODES && g_monitor.DroppedModes > 0);
    assert(g_monitor.Modes[0].Preferred && Timing(0)->VideoCode == 16);
}

// Tells that everything in the result keeps its limits.
static void
CheckResult(void)
{
    uint32_t preferred = 0;

    assert(g_monitor.ModeCount <= EDID_MAX_MODES);
    assert(strnlen(g_monitor.Name, EDID_NAME_BYTES) < EDID_NAME_BYTES);
    for (uint32_t i = 0; i < g_monitor.ModeCount; i++) {
        const EdidTiming_t* timing = Timing(i);

        preferred += g_monitor.Modes[i].Preferred ? 1 : 0;
        assert(!g_monitor.Modes[i].Preferred || i == 0);
        assert(timing->HActive >= 64 && timing->VActive >= 64 && timing->PixelClockKhz != 0);
        assert(timing->HTotal == timing->HActive + timing->HFrontPorch + timing->HSyncWidth + timing->HBackPorch);
        assert(timing->VTotal == timing->VActive + timing->VFrontPorch + timing->VSyncWidth + timing->VBackPorch);
        assert(timing->HSyncWidth != 0 && timing->VSyncWidth != 0);
        assert(timing->HdmiVideoCode <= 4);
    }
    assert(preferred <= 1);
}

// A generator with a fixed start, so a failure repeats.
static uint32_t
Random(void)
{
    static uint32_t state = 0x1234567U;

    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

static void
TestRandomBlocks(void)
{
    static const uint8_t codes[] = { 16, 4, 31, 2, 3, 95 };
    static const uint8_t hdmi[] = { 1, 2, 3, 4, 0x00, 4 << 5, 1, 2, 3, 4 };
    static uint8_t       good[3 * EDID_BLOCK_BYTES];
    static uint8_t       blocks[3 * EDID_BLOCK_BYTES];

    TestBaseBlock(good, 4);
    TestWriteDetailed(good, 54, &g_test1080p60);
    good[126] = 2;
    for (uint32_t i = 1; i < 3; i++) {
        TestCtaBlock(Block(good, i));
        TestAddDataBlock(Block(good, i), KIND_VIDEO, codes, sizeof(codes));
        AddHdmiVendor(Block(good, i), 0xE0, hdmi, sizeof(hdmi));
        TestWriteDetailed(Block(good, i), Block(good, i)[2], &g_test1440p60);
    }

    for (uint32_t round = 0; round < 100000; round++) {
        uint32_t changes = 1 + Random() % 16;

        memcpy(blocks, good, sizeof(blocks));
        if (round % 4 == 0) {
            for (uint32_t i = 20; i < sizeof(blocks); i++) {
                blocks[i] = (uint8_t)Random();
            }
            Block(blocks, 1)[0] = 0x02;
            Block(blocks, 2)[0] = 0x02;
        }
        for (uint32_t i = 0; i < changes; i++) {
            blocks[8 + Random() % (sizeof(blocks) - 8)] = (uint8_t)Random();
        }
        for (uint32_t i = 0; i < 3; i++) {
            TestSeal(Block(blocks, i));
        }
        if (TestParse(blocks, 3, &g_monitor) == OS_EOK) {
            CheckResult();
        }
    }
}

int
main(void)
{
    TestPlainMonitor();
    TestWideDetailedFields();
    TestTelevision();
    TestHdmiToUsb();
    TestVendorBlocks();
    TestHdmiVideoCodes();
    TestHdmiVideoCodeDuplicates();
    TestCtaBounds();
    TestNativeCodes();
    TestOldMonitor();
    TestTimingDescriptors();
    TestReducedBlanking();
    TestStandardAfterDetailed();
    TestManyBlocks();
    TestDamagedBase();
    TestDetailedTimings();
    TestDuplicates();
    TestSorting();
    TestFullList();
    TestRandomBlocks();
    printf("edid parser: passed\n");
    return 0;
}
