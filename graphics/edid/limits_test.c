/**
 * Copyright 2026, Philip Meulengracht
 *
 * Checks the limits of both chips and the conversion to the timing of the
 * bcm-display register code (hardware/common/limits.c).
 */

#include <assert.h>
#include <bcm_display/limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bcm2711/registers.h"
#include "bcm2712/registers.h"
#include "builder.h"
#include "private.h"

#define PI4 BcmDisplaySoCBcm2711
#define PI5 BcmDisplaySoCBcm2712

static EdidTiming_t
FromCode(uint8_t code)
{
    const struct EdidVideoCode* row = EdidFindVideoCode(code);
    EdidTiming_t                timing;

    assert(row != NULL);
    EdidTimingFromVideoCode(row, &timing);
    return timing;
}

static EdidTiming_t
FromId(uint8_t id)
{
    const struct EdidMonitorMode* row = EdidFindMonitorMode(id);
    EdidTiming_t                  timing;

    assert(row != NULL);
    EdidTimingFromMonitorMode(row, &timing);
    return timing;
}

static enum BcmDisplayLimit
CheckClock(enum BcmDisplaySoC soc, uint32_t clockKhz, uint32_t monitorKhz)
{
    EdidTiming_t timing = FromCode(16);

    timing.PixelClockKhz = clockKhz;
    return BcmDisplayCheckTiming(soc, &timing, monitorKhz);
}

static void
TestClocks(void)
{
    static const enum BcmDisplaySoC chips[] = { PI4, PI5 };

    for (uint32_t i = 0; i < 2; i++) {
        assert(CheckClock(chips[i], 0, 0) == BcmDisplayLimitClockLow);
        assert(CheckClock(chips[i], 24999, 0) == BcmDisplayLimitClockLow);
        assert(CheckClock(chips[i], 25000, 0) == BcmDisplayLimitNone);
        assert(CheckClock(chips[i], 148500, 0) == BcmDisplayLimitNone);
        assert(CheckClock(chips[i], 222001, 0) == BcmDisplayLimitNone);
        assert(CheckClock(chips[i], 250001, 0) == BcmDisplayLimitNone);
        assert(CheckClock(chips[i], 297000, 0) == BcmDisplayLimitNone);
        assert(CheckClock(chips[i], 297001, 0) == BcmDisplayLimitClockHigh);

        // The monitor's own highest clock. 0 means that it gave none.
        assert(CheckClock(chips[i], 148500, 148500) == BcmDisplayLimitNone);
        assert(CheckClock(chips[i], 148500, 148499) == BcmDisplayLimitMonitorClock);
        assert(CheckClock(chips[i], 148500, 600000) == BcmDisplayLimitNone);
    }
    assert(CheckClock((enum BcmDisplaySoC)99, 148500, 0) == BcmDisplayLimitLanes);
}

static void
TestShapes(void)
{
    EdidTiming_t timing;

    timing = FromCode(16);
    timing.Scan = EdidScanInterlaced;
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitInterlaced);
    timing = FromCode(8);
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitPixelRepeat);

    // Each horizontal value on its own, odd. The total stays even in none.
    for (uint32_t i = 0; i < 4; i++) {
        timing = FromCode(16);
        *(i == 0 ? &timing.HActive : i == 1 ? &timing.HFrontPorch :
          i == 2 ? &timing.HSyncWidth : &timing.HBackPorch) -= 1;
        assert(BcmDisplayCheckTiming(PI4, &timing, 0) == BcmDisplayLimitOddWidth);
        assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitNone);
    }
    timing = FromId(0x51); // 1366x768 has an odd sync width.
    assert(BcmDisplayCheckTiming(PI4, &timing, 0) == BcmDisplayLimitOddWidth);
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitNone);

    // The scaler's line: the limits are those of the chip's register header.
    timing = FromCode(16);
    timing.VActive = 480;
    timing.HActive = HVS6_COB_LINE_WIDTH;
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitNone);
    timing.HActive = HVS6_COB_LINE_WIDTH + 2;
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitWidth);
    timing.HActive = HVS5_COB_LINE_WIDTH;
    assert(BcmDisplayCheckTiming(PI4, &timing, 0) == BcmDisplayLimitNone);
    timing.HActive = HVS5_COB_LINE_WIDTH + 2;
    assert(BcmDisplayCheckTiming(PI4, &timing, 0) == BcmDisplayLimitWidth);
}

static void
TestImageSize(void)
{
    EdidTiming_t timing = FromCode(95);

    // The largest picture that is offered is 3840x2160. Video code 98 is
    // 4096x2160, which needs 35389440 bytes. The scaler of the BCM2712 cannot
    // hold its lines either.
    assert(BCM_DISPLAY_MAX_IMAGE_BYTES == 33554432U);
    assert(BcmDisplayCheckTiming(PI4, &timing, 0) == BcmDisplayLimitNone);
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitNone);
    timing = FromCode(98);
    assert(BcmDisplayCheckTiming(PI4, &timing, 0) == BcmDisplayLimitImageSize);
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitWidth);

    // 2048 pixels are 8192 bytes, so the limit is a whole number of lines.
    timing = FromCode(16);
    timing.HActive = 2048;
    timing.VActive = (uint32_t)(BCM_DISPLAY_MAX_IMAGE_BYTES / 8192U);
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitNone);
    timing.VActive += 1;
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitImageSize);

    // A line of 2050 pixels takes 8256 bytes with its rounding, not 8200.
    timing.HActive = 2050;
    timing.VActive = (uint32_t)(BCM_DISPLAY_MAX_IMAGE_BYTES / 8256U);
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitNone);
    timing.VActive += 1;
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitImageSize);
}

// Every porch and sync value at its largest, one above, and 0.
static void
TestFields(void)
{
    static const struct {
        size_t   Offset;
        uint32_t Max;
    } fields[] = {
        { offsetof(EdidTiming_t, HFrontPorch), 8191 },
        { offsetof(EdidTiming_t, HSyncWidth), 2047 },
        { offsetof(EdidTiming_t, HBackPorch), 2047 },
        { offsetof(EdidTiming_t, VFrontPorch), 127 },
        { offsetof(EdidTiming_t, VSyncWidth), 31 },
        { offsetof(EdidTiming_t, VBackPorch), 511 }
    };
    EdidTiming_t timing;

    for (uint32_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        uint32_t* value = (uint32_t*)((uint8_t*)&timing + fields[i].Offset);

        timing = FromCode(16);
        *value = fields[i].Max;
        assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitNone);
        *value = fields[i].Max + 1;
        assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitFields);
        assert(BcmDisplayCheckTiming(PI4, &timing, 0) == BcmDisplayLimitFields);
        *value = 0;
        assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitFields);
    }
    timing = FromCode(16);
    timing.HActive = 256;
    timing.VActive = 8191;
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitNone);
    timing.VActive = 8192;
    assert(BcmDisplayCheckTiming(PI5, &timing, 0) == BcmDisplayLimitFields);
}

// Counts the rows of both tables that a chip can show, and checks that no row
// fails the register fields, which only strange EDIDs do.
static void
TestTables(void)
{
    static const enum BcmDisplaySoC chips[] = { PI4, PI5 };

    for (uint32_t i = 0; i < 2; i++) {
        uint32_t codes = 0;
        uint32_t modes = 0;

        for (uint32_t k = 0; k < g_edidVideoCodeCount; k++) {
            EdidTiming_t         timing = FromCode(g_edidVideoCodes[k].Code);
            enum BcmDisplayLimit limit = BcmDisplayCheckTiming(chips[i], &timing, 0);

            assert(limit != BcmDisplayLimitFields && limit != BcmDisplayLimitClockHigh);
            assert(limit != BcmDisplayLimitInterlaced && limit != BcmDisplayLimitClockLow);
            codes += limit == BcmDisplayLimitNone ? 1 : 0;
        }
        for (uint32_t k = 0; k < g_edidMonitorModeCount; k++) {
            EdidTiming_t         timing = FromId(g_edidMonitorModes[k].Id);
            enum BcmDisplayLimit limit = BcmDisplayCheckTiming(chips[i], &timing, 0);

            assert(limit != BcmDisplayLimitFields && limit != BcmDisplayLimitClockHigh);
            assert(limit != BcmDisplayLimitInterlaced && limit != BcmDisplayLimitClockLow);
            modes += limit == BcmDisplayLimitNone ? 1 : 0;
        }
        printf("%s shows %u of %u video codes and %u of %u monitor modes\n",
               chips[i] == PI4 ? "bcm2711" : "bcm2712",
               codes, g_edidVideoCodeCount, modes, g_edidMonitorModeCount);
    }
}

static void
TestFallbackIsShown(void)
{
    EdidMonitor_t* monitor = malloc(sizeof(EdidMonitor_t));

    assert(monitor != NULL && EdidGetFallback(monitor) == OS_EOK && monitor->ModeCount == 3);
    for (uint32_t i = 0; i < monitor->ModeCount; i++) {
        assert(BcmDisplayCheckTiming(PI4, &monitor->Modes[i].Timing, 0) == BcmDisplayLimitNone);
        assert(BcmDisplayCheckTiming(PI5, &monitor->Modes[i].Timing, 0) == BcmDisplayLimitNone);
    }
    free(monitor);
}

// The EDID of a real screen (g_testHdmiToUsb). Both chips show all of its modes
// but 4096x2160. The BCM2712 finds the line too long before it looks at the image
// size, and the BCM2711 has room for the line.
static void
TestHdmiToUsb(void)
{
    EdidMonitor_t* monitor = malloc(sizeof(EdidMonitor_t));
    uint32_t       leftOut = 0;

    assert(monitor != NULL && TestParse(g_testHdmiToUsb, TEST_HDMI_TO_USB_BLOCKS, monitor) == OS_EOK);
    assert(monitor->ModeCount == 23);
    for (uint32_t i = 0; i < monitor->ModeCount; i++) {
        const EdidTiming_t*  timing = &monitor->Modes[i].Timing;
        enum BcmDisplayLimit pi4 = BcmDisplayCheckTiming(PI4, timing, monitor->MaxTmdsClockKhz);
        enum BcmDisplayLimit pi5 = BcmDisplayCheckTiming(PI5, timing, monitor->MaxTmdsClockKhz);

        if (timing->HActive == 4096) {
            assert(timing->VActive == 2160 && timing->RefreshMillihertz == 30000);
            assert(pi4 == BcmDisplayLimitImageSize && pi5 == BcmDisplayLimitWidth);
            leftOut++;
        } else {
            assert(pi4 == BcmDisplayLimitNone && pi5 == BcmDisplayLimitNone);
        }
    }
    assert(leftOut == 1);
    free(monitor);
}

static void
TestConversion(void)
{
    const struct BcmDisplayTiming* fixed = BcmDisplayFixedMode1080p60();
    struct BcmDisplayTiming        converted;
    EdidTiming_t                   timing = FromCode(16);

    // Video code 16 is the mode the driver has today.
    memset(&converted, 0xA5, sizeof(converted));
    assert(BcmDisplayTimingFromEdid(&timing, &converted) == OS_EOK);
    assert(converted.HActive == fixed->HActive && converted.HFrontPorch == fixed->HFrontPorch);
    assert(converted.HSyncWidth == fixed->HSyncWidth && converted.HBackPorch == fixed->HBackPorch);
    assert(converted.VActive == fixed->VActive && converted.VFrontPorch == fixed->VFrontPorch);
    assert(converted.VSyncWidth == fixed->VSyncWidth && converted.VBackPorch == fixed->VBackPorch);
    assert(converted.PixelClockHz == fixed->PixelClockHz);
    assert(converted.RefreshMillihertz == fixed->RefreshMillihertz && converted.Vic == fixed->Vic);
    assert(converted.HdmiVideoCode == 0 && fixed->HdmiVideoCode == 0);
    assert(converted.Shape == BcmDisplayShape16To9 && fixed->Shape == BcmDisplayShape16To9);
    assert(converted.HSyncPositive && converted.VSyncPositive);

    // A mode with an HDMI video code sends no video code in the AVI packet.
    timing = FromCode(95);
    assert(BcmDisplayTimingFromEdid(&timing, &converted) == OS_EOK && converted.Vic == 95);
    timing.HdmiVideoCode = 1;
    assert(BcmDisplayTimingFromEdid(&timing, &converted) == OS_EOK && converted.Vic == 0);
    assert(converted.HdmiVideoCode == 1);

    // The AVI packet can name two shapes. Every other one becomes "none".
    for (uint32_t i = 0; i <= EdidShape256To135; i++) {
        timing.Shape = (enum EdidShape)i;
        assert(BcmDisplayTimingFromEdid(&timing, &converted) == OS_EOK);
        assert(converted.Shape == (i == EdidShape4To3 ? BcmDisplayShape4To3 :
                                   i == EdidShape16To9 ? BcmDisplayShape16To9 : BcmDisplayShapeNone));
    }

    timing = FromId(0x44); // 1920x1200 with short pauses: +H -V.
    assert(BcmDisplayTimingFromEdid(&timing, &converted) == OS_EOK);
    assert(converted.HSyncPositive && !converted.VSyncPositive && converted.Vic == 0);
    timing = FromId(0x45); // -H +V.
    assert(BcmDisplayTimingFromEdid(&timing, &converted) == OS_EOK);
    assert(!converted.HSyncPositive && converted.VSyncPositive);

    timing.Scan = EdidScanInterlaced;
    assert(BcmDisplayTimingFromEdid(&timing, &converted) == OS_ENOTSUPPORTED);
    timing = FromCode(8);
    assert(BcmDisplayTimingFromEdid(&timing, &converted) == OS_ENOTSUPPORTED);
}

static void
TestTexts(void)
{
    for (uint32_t i = 0; i <= BcmDisplayLimitImageSize; i++) {
        const char* text = BcmDisplayLimitText((enum BcmDisplayLimit)i);

        assert(text != NULL && strcmp(text, "unknown") != 0);
        for (uint32_t k = 0; k < i; k++) {
            assert(strcmp(text, BcmDisplayLimitText((enum BcmDisplayLimit)k)) != 0);
        }
    }
}

int
main(void)
{
    TestClocks();
    TestShapes();
    TestImageSize();
    TestFields();
    TestTables();
    TestFallbackIsShown();
    TestHdmiToUsb();
    TestConversion();
    TestTexts();
    printf("edid limits: passed\n");
    return 0;
}
