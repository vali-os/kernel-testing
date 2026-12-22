/**
 * Copyright 2026, Philip Meulengracht
 *
 * Checks every row of the tables of the EDID library.
 */

#include "expected_tables.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

// The highest pixel clock the tables hold, in kHz.
#define MAX_CLOCK_KHZ 297000U

static void
CheckTiming(const EdidTiming_t* timing, const struct ExpectedTiming* expected, uint32_t refreshHz)
{
    double rate;

    assert(timing->PixelClockKhz == expected->ClockKhz);
    assert(timing->PixelClockKhz <= MAX_CLOCK_KHZ);
    assert(timing->Scan == EdidScanProgressive);

    assert(timing->HActive == expected->H[0]);
    assert(timing->HActive + timing->HFrontPorch == expected->H[1]);
    assert(timing->HActive + timing->HFrontPorch + timing->HSyncWidth == expected->H[2]);
    assert(timing->HTotal == expected->H[3]);
    assert(timing->HTotal == timing->HActive + timing->HFrontPorch + timing->HSyncWidth + timing->HBackPorch);

    assert(timing->VActive == expected->V[0]);
    assert(timing->VActive + timing->VFrontPorch == expected->V[1]);
    assert(timing->VActive + timing->VFrontPorch + timing->VSyncWidth == expected->V[2]);
    assert(timing->VTotal == expected->V[3]);
    assert(timing->VTotal == timing->VActive + timing->VFrontPorch + timing->VSyncWidth + timing->VBackPorch);

    assert(timing->HFrontPorch != 0 && timing->HSyncWidth != 0 && timing->HBackPorch != 0);
    assert(timing->VFrontPorch != 0 && timing->VSyncWidth != 0 && timing->VBackPorch != 0);
    assert(timing->HSyncPositive == (expected->HSync == '+'));
    assert(timing->VSyncPositive == (expected->VSync == '+'));

    // The rate the clock gives is the rate in the name of the mode, and the
    // library rounds it to the nearest mHz.
    rate = expected->ClockKhz * 1000.0 / ((double)expected->H[3] * expected->V[3]);
    assert(rate > refreshHz - 1.0 && rate < refreshHz + 1.0);
    assert(timing->RefreshMillihertz == (uint32_t)(rate * 1000.0 + 0.5));
}

static void
TestVideoCodes(void)
{
    EdidTiming_t timing;

    assert(g_edidVideoCodeCount == COUNT(g_expectedVideoCodes));
    for (uint32_t i = 0; i < g_edidVideoCodeCount; i++) {
        const struct EdidVideoCode*     row = &g_edidVideoCodes[i];
        const struct ExpectedVideoCode* expected = &g_expectedVideoCodes[i];

        assert(row->Code == expected->Code);
        assert(i == 0 || row->Code > g_edidVideoCodes[i - 1].Code);
        assert(EdidFindVideoCode(row->Code) == row);

        EdidTimingFromVideoCode(row, &timing);
        assert(timing.VideoCode == expected->Code);
        assert(timing.Shape == expected->Shape);
        assert(timing.PixelRepeat == expected->PixelRepeat);
        CheckTiming(&timing, &expected->Timing, expected->RefreshHz);
    }
    assert(EdidFindVideoCode(0) == NULL);
    assert(EdidFindVideoCode(5) == NULL);  // 1080i
    assert(EdidFindVideoCode(97) == NULL); // 3840x2160 at 60 Hz, 594 MHz
}

// The four HDMI modes, as edid_4k_modes of Linux has them.
static void
TestHdmiVideoCodes(void)
{
    static const struct {
        enum EdidShape        Shape;
        uint32_t              RefreshHz;
        struct ExpectedTiming Timing;
    } expected[EDID_HDMI_VIDEO_CODE_COUNT] = {
        { EdidShape16To9, 30, { 297000, { 3840, 4016, 4104, 4400 }, { 2160, 2168, 2178, 2250 }, '+', '+' } },
        { EdidShape16To9, 25, { 297000, { 3840, 4896, 4984, 5280 }, { 2160, 2168, 2178, 2250 }, '+', '+' } },
        { EdidShape16To9, 24, { 297000, { 3840, 5116, 5204, 5500 }, { 2160, 2168, 2178, 2250 }, '+', '+' } },
        { EdidShape256To135, 24, { 297000, { 4096, 5116, 5204, 5500 }, { 2160, 2168, 2178, 2250 }, '+', '+' } }
    };
    EdidTiming_t timing;

    for (uint32_t i = 0; i < COUNT(expected); i++) {
        assert(EdidTimingFromHdmiVideoCode((uint8_t)(i + 1), &timing));
        assert(timing.HdmiVideoCode == i + 1 && timing.VideoCode == 0 && timing.PixelRepeat == 1);
        assert(timing.Shape == expected[i].Shape);
        CheckTiming(&timing, &expected[i].Timing, expected[i].RefreshHz);
    }
    assert(!EdidTimingFromHdmiVideoCode(0, &timing));
    assert(!EdidTimingFromHdmiVideoCode(5, &timing));
    assert(!EdidTimingFromHdmiVideoCode(255, &timing));
}

static void
TestMonitorModes(void)
{
    EdidTiming_t timing;

    assert(g_edidMonitorModeCount == COUNT(g_expectedMonitorModes));
    for (uint32_t i = 0; i < g_edidMonitorModeCount; i++) {
        const struct EdidMonitorMode*     row = &g_edidMonitorModes[i];
        const struct ExpectedMonitorMode* expected = &g_expectedMonitorModes[i];

        assert(row->Id == expected->Id && row->Id != EDID_MONITOR_MODE_NONE);
        assert(i == 0 || row->Id > g_edidMonitorModes[i - 1].Id);
        assert(EdidFindMonitorMode(row->Id) == row);
        assert(row->RefreshHz == expected->RefreshHz);
        assert(row->Blanking == (expected->Blanking == 'N' ? EdidBlankingNormal :
                                 expected->Blanking == 'R' ? EdidBlankingReduced : EdidBlankingReducedOnly));
        assert(EdidFindMonitorModeBySize(row->Timing.HActive, row->Timing.VActive, row->RefreshHz,
                                         row->Blanking) == row);

        EdidTimingFromMonitorMode(row, &timing);
        assert(timing.VideoCode == 0 && timing.PixelRepeat == 1);
        CheckTiming(&timing, &expected->Timing, expected->RefreshHz);

        // Every mode of the CVT formula with short pauses has the same pause.
        if (row->Blanking == EdidBlankingReduced) {
            assert(timing.HTotal - timing.HActive == 160 && timing.HFrontPorch == 48);
            assert(timing.HSyncWidth == 32 && timing.VFrontPorch == 3);
        }
    }
    assert(EdidFindMonitorMode(EDID_MONITOR_MODE_NONE) == NULL);
    assert(EdidFindMonitorMode(0x0F) == NULL); // 1024x768 interlaced
}

// Checks that a bit names the mode with this size, rate and blanking.
static void
CheckBit(uint8_t id, uint32_t width, uint32_t height, uint32_t refreshHz, enum EdidBlanking blanking)
{
    const struct EdidMonitorMode* row = EdidFindMonitorMode(id);

    assert(row != NULL);
    assert(row->Timing.HActive == width && row->Timing.VActive == height);
    assert(row->RefreshHz == refreshHz && row->Blanking == blanking);
}

static void
TestEstablished(void)
{
    static const uint16_t base[EDID_ESTABLISHED_COUNT][3] = {
        { 720, 400, 70 }, { 720, 400, 88 }, { 640, 480, 60 }, { 640, 480, 67 },
        { 640, 480, 72 }, { 640, 480, 75 }, { 800, 600, 56 }, { 800, 600, 60 },
        { 800, 600, 72 }, { 800, 600, 75 }, { 832, 624, 75 }, { 0, 0, 0 },
        { 1024, 768, 60 }, { 1024, 768, 70 }, { 1024, 768, 75 }, { 1280, 1024, 75 },
        { 1152, 864, 75 }
    };
    static const uint16_t three[EDID_ESTABLISHED_THREE_COUNT][4] = {
        { 640, 350, 85, 0 }, { 640, 400, 85, 0 }, { 720, 400, 85, 0 }, { 640, 480, 85, 0 },
        { 848, 480, 60, 0 }, { 800, 600, 85, 0 }, { 1024, 768, 85, 0 }, { 1152, 864, 75, 0 },
        { 1280, 768, 60, 1 }, { 1280, 768, 60, 0 }, { 1280, 768, 75, 0 }, { 1280, 768, 85, 0 },
        { 1280, 960, 60, 0 }, { 1280, 960, 85, 0 }, { 1280, 1024, 60, 0 }, { 1280, 1024, 85, 0 },
        { 1360, 768, 60, 0 }, { 1440, 900, 60, 1 }, { 1440, 900, 60, 0 }, { 1440, 900, 75, 0 },
        { 1440, 900, 85, 0 }, { 1400, 1050, 60, 1 }, { 1400, 1050, 60, 0 }, { 1400, 1050, 75, 0 },
        { 1400, 1050, 85, 0 }, { 1680, 1050, 60, 1 }, { 1680, 1050, 60, 0 }, { 1680, 1050, 75, 0 },
        { 1680, 1050, 85, 0 }, { 1600, 1200, 60, 0 }, { 1600, 1200, 65, 0 }, { 1600, 1200, 70, 0 },
        { 1600, 1200, 75, 0 }, { 1600, 1200, 85, 0 }, { 1792, 1344, 60, 0 }, { 1792, 1344, 75, 0 },
        { 1856, 1392, 60, 0 }, { 1856, 1392, 75, 0 }, { 1920, 1200, 60, 1 }, { 1920, 1200, 60, 0 },
        { 1920, 1200, 75, 0 }, { 1920, 1200, 85, 0 }, { 1920, 1440, 60, 0 }, { 1920, 1440, 75, 0 }
    };

    for (uint32_t i = 0; i < EDID_ESTABLISHED_COUNT; i++) {
        if (base[i][0] == 0) {
            assert(g_edidEstablished[i] == EDID_MONITOR_MODE_NONE);
            continue;
        }
        CheckBit(g_edidEstablished[i], base[i][0], base[i][1], base[i][2], EdidBlankingNormal);
    }
    for (uint32_t i = 0; i < EDID_ESTABLISHED_THREE_COUNT; i++) {
        CheckBit(g_edidEstablishedThree[i], three[i][0], three[i][1], three[i][2],
                 three[i][3] != 0 ? EdidBlankingReduced : EdidBlankingNormal);
    }
}

static void
TestFallback(void)
{
    static const uint32_t sizes[3][2] = { { 1024, 768 }, { 800, 600 }, { 640, 480 } };
    EdidMonitor_t*        monitor = malloc(sizeof(EdidMonitor_t));

    assert(monitor != NULL);
    memset(monitor, 0xA5, sizeof(EdidMonitor_t));
    assert(EdidGetFallback(NULL) == OS_EINVALPARAMS);
    assert(EdidGetFallback(monitor) == OS_EOK);
    assert(monitor->ModeCount == 3 && monitor->Signal == EdidSignalDvi);
    assert(monitor->MaxTmdsClockKhz == 0 && monitor->Name[0] == '\0');
    assert(monitor->SkippedMonitorModes == 0 && monitor->DroppedModes == 0);
    for (uint32_t i = 0; i < 3; i++) {
        const EdidMode_t* mode = &monitor->Modes[i];

        assert(mode->Timing.HActive == sizes[i][0] && mode->Timing.VActive == sizes[i][1]);
        assert((mode->Timing.RefreshMillihertz + 500) / 1000 == 60);
        assert(mode->Source == EdidModeFallback && !mode->Preferred);
        assert(mode->Timing.Shape == EdidShape4To3);
    }
    free(monitor);
}

int
main(void)
{
    TestVideoCodes();
    TestHdmiVideoCodes();
    TestMonitorModes();
    TestEstablished();
    TestFallback();
    printf("edid tables: passed\n");
    return 0;
}
