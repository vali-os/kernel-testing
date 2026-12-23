/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests of the output start in other modes than 1920x1080 at 60 Hz, for
 * the BCM2711 and the BCM2712: lane and PLL values of the PHY, timings, clock
 * requests, the HDMI packets, DVI mode and the times that follow the mode.
 *
 * The expected PHY values are those of Linux (rpi-6.12.y, vc4_hdmi_phy.c),
 * written out here or put together by this file. The expected timing words
 * were computed from the modes outside the driver.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bcm2711/registers.h"
#include "bcm2712/registers.h"
#include "reg_model.h"

#define __COUNT(array) (sizeof(array) / sizeof((array)[0]))

// The packet word with every slot off, and the two slots in use.
#define __ALL_OFF     0x00010000U
#define __VENDOR_SLOT 1U
#define __AVI_SLOT    2U

/**
 * The PLL values of one clock on both chips.
 * Div, RmOffset: The divider and the RM offset of each chip, BCM2711 first.
 * VcoSel, Gain, Icp: Only the BCM2711 has them.
 */
struct __Pll {
    uint32_t Div[2];
    uint32_t RmOffset[2];
    uint32_t VcoSel;
    uint32_t Gain;
    uint32_t Icp;
};

/**
 * One mode with the words it must give.
 * HsmHz, BvbHz: The clock requests.
 * Hdmi: HORZA, HORZB, VERTA, VERTB0 and VERTB1 of the HDMI block.
 * PvHorizontal: HORZA and HORZB of the pixel valve of each chip. That of the
 *               BCM2711 counts two pixels at a time.
 * PvVertical: VERTA and VERTB of the pixel valve.
 */
struct __Mode {
    const char*             Name;
    struct BcmDisplayTiming Timing;
    struct __Pll            Pll;
    uint64_t                HsmHz;
    uint64_t                BvbHz;
    uint32_t                Hdmi[5];
    uint32_t                PvHorizontal[2][2];
    uint32_t                PvVertical[2];
};

static const struct __Mode g_modes[] = {
    {
        "640x480 at 60 Hz",
        { 640, 16, 96, 48, 480, 10, 2, 33, 25175000, 59940, 1, 0, BcmDisplayShape4To3, false, false },
        { { 12, 39 }, { 0x06FE38E3, 0x16BA38E3 }, 0, 0xF, 0x1C },
        120000000, 75000000,
        { 0x00100280, 0x00300060, 0x020A01E0, 0x00000021, 0x01900021 },
        { { 0x00180030, 0x00080140 }, { 0x00300060, 0x00100280 } },
        { 0x00210002, 0x000A01E0 }
    },
    {
        "1280x720 at 60 Hz",
        { 1280, 110, 40, 220, 720, 5, 5, 20, 74250000, 60000, 4, 0, BcmDisplayShape16To9, true, true },
        { { 5, 13 }, { 0x08980000, 0x16580000 }, 0, 0x6, 0x18 },
        120000000, 75000000,
        { 0x006EC500, 0x00DC0028, 0x050502D0, 0x00000014, 0x03390014 },
        { { 0x006E0014, 0x00370280 }, { 0x00DC0028, 0x006E0500 } },
        { 0x00140005, 0x000502D0 }
    },
    {
        "1920x1080 at 60 Hz",
        { 1920, 88, 44, 148, 1080, 4, 5, 36, 148500000, 60000, 16, 0, BcmDisplayShape16To9, true, true },
        { { 3, 7 }, { 0x0A500000, 0x18100000 }, 0, 0x5, 0x18 },
        149985000, 75000000,
        { 0x0058C780, 0x0094002C, 0x05040438, 0x00000024, 0x044C0024 },
        { { 0x004A0016, 0x002C03C0 }, { 0x0094002C, 0x00580780 } },
        { 0x00240005, 0x00040438 }
    },
    {
        "1920x1200 at 60 Hz",
        { 1920, 48, 32, 80, 1200, 3, 6, 26, 154000000, 59950, 0, 0, BcmDisplayShapeNone, true, false },
        { { 2, 6 }, { 0x07212F68, 0x15638E38 }, 0, 0xF, 0x1C },
        155540000, 150000000,
        { 0x00304780, 0x00500020, 0x060304B0, 0x0000001A, 0x0410001A },
        { { 0x00280010, 0x001803C0 }, { 0x00500020, 0x00300780 } },
        { 0x001A0006, 0x000304B0 }
    },
    {
        "2560x1440 at 60 Hz",
        { 2560, 48, 32, 80, 1440, 3, 5, 33, 241500000, 59951, 0, 0, BcmDisplayShape16To9, true, false },
        { { 2, 4 }, { 0x0B2E38E3, 0x165C71C7 }, 1, 0x7, 0x18 },
        243915000, 150000000,
        { 0x00304A00, 0x00500020, 0x050305A0, 0x00000021, 0x05500021 },
        { { 0x00280010, 0x00180500 }, { 0x00500020, 0x00300A00 } },
        { 0x00210005, 0x000305A0 }
    },
    {
        "3840x2160 at 30 Hz",
        { 3840, 176, 88, 296, 2160, 8, 10, 72, 297000000, 30000, 95, 1, BcmDisplayShape16To9, true, true },
        { { 2, 3 }, { 0x0DC00000, 0x14A00000 }, 1, 0x2, 0x18 },
        299970000, 150000000,
        { 0x00B0CF00, 0x01280058, 0x0A080870, 0x00000048, 0x08980048 },
        { { 0x0094002C, 0x00580780 }, { 0x01280058, 0x00B00F00 } },
        { 0x0048000A, 0x00080870 }
    }
};

#define __MODE_640X480   (&g_modes[0])
#define __MODE_1920X1080 (&g_modes[2])
#define __MODE_3840X2160 (&g_modes[5])

/** What differs between the chips, as far as this file needs it. */
struct __Chip {
    const char*        Name;
    enum BcmDisplaySoC SoC;
    uint32_t           Index;
    uint32_t           PacketConfig;
    uint32_t           Scheduler;
    uint32_t           HdmiTimings[5];
};

static const struct __Chip g_chips[] = {
    { "bcm2711", BcmDisplaySoCBcm2711, 0, HDMI5_RAM_PACKET_CONFIG, HDMI5_SCHEDULER_CONTROL,
      { HDMI5_HORZA, HDMI5_HORZB, HDMI5_VERTA0, HDMI5_VERTB0, HDMI5_VERTB1 } },
    { "bcm2712", BcmDisplaySoCBcm2712, 1, HDMI6_RAM_PACKET_CONFIG, HDMI6_SCHEDULER_CONTROL,
      { HDMI6_HORZA, HDMI6_HORZB, HDMI6_VERTA0, HDMI6_VERTB0, HDMI6_VERTB1 } }
};

static uint32_t
__Rd(const struct TestRegBank* bank, uint32_t offset)
{
    return bank->Words[offset / 4U];
}

/////////////////////////////////////////////////////////////////////////////
// A backend that is ready for EnableOutput

struct __Output {
    const struct __Chip*      Chip;
    struct TestRegModel       Model;
    struct BcmDisplayHwConfig Config;
    struct BcmDisplayHw*      Hw;
};

// Probes the scaler, with the pixel valve running as the firmware leaves it.
static void
__Probe(struct __Output* output, const struct __Chip* chip)
{
    struct TestRegModel*          model = &output->Model;
    enum BcmDisplayScalerStepping stepping = 0;

    memset(output, 0, sizeof(*output));
    output->Chip = chip;
    TestRegModelInit(model, chip->SoC);
    model->Pv.Words[PV2_CONTROL / 4U] = PV2_CONTROL_EN;
    model->Pv.Words[PV2_VCONTROL / 4U] = PV2_VCONTROL_VIDEN;
    TestRegModelFillConfig(model, &output->Config);
    if (chip->SoC == BcmDisplaySoCBcm2711) {
        model->Scaler.Words[HVS5_DISPCTRL / 4U] = HVS5_DISPCTRL_ENABLE;
        model->Scaler.Words[HVS5_DISPID / 4U] = 0x00000050U;
        assert(BcmDisplayBcm2711Create(&output->Config, &output->Hw) == OS_EOK);
    } else {
        model->Scaler.Words[HVS6_VERSION / 4U] = HVS6_VERSION_D0;
        model->Scaler.Words[HVS6_CXM_SIZE / 4U] = 4096U;
        assert(BcmDisplayBcm2712Create(&output->Config, &output->Hw) == OS_EOK);
    }
    assert(output->Hw->Ops->ProbeScaler(output->Hw, &stepping) == OS_EOK);
}

static void
__Open(struct __Output* output, const struct __Chip* chip)
{
    __Probe(output, chip);
    assert(output->Hw->Ops->DisableBootPipeline(output->Hw) == OS_EOK);
    assert(output->Hw->Ops->InitScaler(output->Hw) == OS_EOK);
}

static void
__Close(struct __Output* output)
{
    assert(!TestRegModelAnyOutOfBounds(&output->Model));
    assert(!output->Model.PacketWrittenWhileSending);
    output->Hw->Ops->Destroy(output->Hw);
    TestRegModelDestroy(&output->Model);
}

static oserr_t
__Start(
    struct __Output*               output,
    const struct BcmDisplayTiming* timing,
    enum BcmDisplaySignal          signal,
    bool                           vendorPacket)
{
    struct BcmDisplayOutputMode mode = { *timing, signal, vendorPacket };
    struct BcmDisplayPlane      plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = timing->HActive,
        .Height = timing->VActive,
        .Stride = timing->HActive * 4U,
        .DeviceAddress = 0x10000000ULL
    };
    uint32_t slot = 0;

    output->Model.WriteCount = 0;
    output->Model.ClockCallCount = 0;
    return output->Hw->Ops->EnableOutput(output->Hw, &mode, &plane, &slot);
}

// True when the scaler channel, the pixel valve, the PHY and every packet are
// off.
static bool
__Stopped(const struct __Output* output)
{
    const struct TestRegModel* model = &output->Model;
    bool                       off;

    if (output->Chip->SoC == BcmDisplaySoCBcm2711) {
        off = (__Rd(&model->Scaler, HVS5_DISPCTRLX(0)) & HVS5_DISPCTRLX_ENABLE) == 0U &&
              __Rd(&model->Phy, HDMI5_PHY_RESET_CTL) == 0x0FU &&
              __Rd(&model->Phy, HDMI5_PHY_POWERDOWN_CTL) == HDMI5_PHY_PWRDN_RESET_VAL;
    } else {
        off = (__Rd(&model->Scaler, HVS6D_DISP0_CTRL0) & HVS6_DISP_CTRL0_ENB) == 0U &&
              __Rd(&model->Phy, HDMI6_PHY_RESET_CTL) == 0U &&
              __Rd(&model->Phy, HDMI6_PHY_POWERUP_CTL) == 0U;
    }

    // The control words of the two pixel valves sit at the same offsets.
    return off && output->Hw->OutputState == BcmDisplayOutputOff &&
           (__Rd(&model->Pv, PV2_CONTROL) & PV2_CONTROL_EN) == 0U &&
           (__Rd(&model->Pv, PV2_VCONTROL) & PV2_VCONTROL_VIDEN) == 0U &&
           __Rd(&model->Hdmi, output->Chip->PacketConfig) == __ALL_OFF;
}

/////////////////////////////////////////////////////////////////////////////
// PHY

/** The settings of one lane of the BCM2711. */
struct __Lane5 {
    uint32_t Preemphasis;
    uint32_t MainDriver;
    uint32_t ResSel;
    uint32_t TermResSel;
};

struct __Row5 {
    uint64_t       MaxHz;
    struct __Lane5 Data;
    struct __Lane5 Clock;
};

// Linux, vc5_hdmi_phy_settings.
static const struct __Row5 g_rows5[] = {
    { 50000000, { 0x0, 0x0A, 0x12, 0x0 }, { 0x0, 0x0A, 0x18, 0x0 } },
    { 75000000, { 0x0, 0x09, 0x12, 0x0 }, { 0x0, 0x0C, 0x18, 0x3 } },
    { 165000000, { 0x0, 0x09, 0x12, 0x0 }, { 0x0, 0x0C, 0x18, 0x3 } },
    { 250000000, { 0x0, 0x0F, 0x12, 0x1 }, { 0x0, 0x0C, 0x18, 0x3 } },
    { 340000000, { 0x2, 0x0D, 0x12, 0x1 }, { 0x0, 0x0C, 0x18, 0xF } }
};

/** One field of a lane word of the BCM2712: its lowest bit and its value. */
struct __Field6 {
    uint32_t LowBit;
    uint32_t Value;
};

struct __Row6 {
    uint64_t        MaxHz;
    struct __Field6 Data[6];
    struct __Field6 Clock[6];
};

// Linux, vc6_hdmi_phy_settings, with the bits of VC6_HDMI_TX_PHY_HDMI_CTRL_CHX.
// A field that is not listed is 0.
static const struct __Row6 g_rows6[] = {
    {
        222000000,
        // ext_current_ctl, ldmos_bias_ctl, ext_current_src_en, int_current_ctl,
        // main_tap_current_select
        { { 28, 8 }, { 23, 1 }, { 17, 1 }, { 12, 8 }, { 8, 7 } },
        { { 28, 8 }, { 23, 1 }, { 17, 1 }, { 12, 8 }, { 8, 7 } }
    },
    {
        297000000,
        // ext_current_ctl, ldmos_bias_ctl, term_ctl, ext_current_src_en,
        // int_current_src_en, and int_current_src_hs_en for the clock
        { { 28, 12 }, { 23, 1 }, { 18, 1 }, { 17, 1 }, { 16, 1 } },
        { { 28, 12 }, { 23, 1 }, { 18, 1 }, { 17, 1 }, { 16, 1 }, { 11, 1 } }
    }
};

static uint32_t
__Word6(const struct __Field6 fields[6])
{
    uint32_t word = 0;

    for (uint32_t i = 0; i < 6; i++) {
        word += fields[i].Value << fields[i].LowBit;
    }
    return word;
}

static void
__CheckLanes5(const struct TestRegModel* model, uint64_t clockHz)
{
    const struct __Row5* row = g_rows5;
    uint32_t             data;
    uint32_t             clock;

    while (clockHz > row->MaxHz) {
        row++;
    }

    // CTL_0 has one byte for each lane: clock, lane 0, lane 1, lane 2.
    data = row->Data.Preemphasis * 32U + row->Data.MainDriver;
    clock = row->Clock.Preemphasis * 32U + row->Clock.MainDriver;
    assert(__Rd(&model->Phy, HDMI5_PHY_CTL_0) == data * 0x01010100U + clock);

    // CTL_1 has 5 bits for each lane, and the low 16 bits of CTL_2 have 4.
    assert(__Rd(&model->Phy, HDMI5_PHY_CTL_1) == row->Data.ResSel * (32U + 1024U + 32768U) + row->Clock.ResSel);
    assert((__Rd(&model->Phy, HDMI5_PHY_CTL_2) & 0xFFFFU) == row->Data.TermResSel * 0x1110U + row->Clock.TermResSel);
}

static void
__CheckLanes6(const struct TestRegModel* model, uint64_t clockHz)
{
    const struct __Row6* row = g_rows6;

    while (clockHz > row->MaxHz) {
        row++;
    }
    assert(__Rd(&model->Phy, HDMI6_PHY_CTL_0) == __Word6(row->Data));
    assert(__Rd(&model->Phy, HDMI6_PHY_CTL_1) == __Word6(row->Data));
    assert(__Rd(&model->Phy, HDMI6_PHY_CTL_2) == __Word6(row->Data));
    assert(__Rd(&model->Phy, HDMI6_PHY_CTL_CK) == __Word6(row->Clock));
}

// The last two writes to the PHY take its PLL through a reset, so the PLL
// starts with all the other values in place.
static void
__CheckPllResetIsLast(const struct TestRegModel* model, uint32_t offset, uint32_t bits)
{
    uint32_t values[2] = { 0 };
    uint32_t offsets[2] = { 0 };

    assert(model->WriteCount <= TEST_MAX_WRITES);
    for (uint32_t i = 0; i < model->WriteCount; i++) {
        if (model->Writes[i].Bank == &model->Phy) {
            offsets[0] = offsets[1];
            values[0] = values[1];
            offsets[1] = model->Writes[i].Offset;
            values[1] = model->Writes[i].Value;
        }
    }
    assert(offsets[0] == offset && (values[0] & bits) == 0);
    assert(offsets[1] == offset && (values[1] & bits) == bits);
}

static void
__CheckPhy5(const struct TestRegModel* model, const struct __Mode* mode)
{
    const struct __Pll* pll = &mode->Pll;

    __CheckLanes5(model, mode->Timing.PixelClockHz);
    assert(__Rd(&model->Phy, HDMI5_PHY_CLK_DIV) == pll->Div[0] << 8);
    assert(__Rd(&model->Phy, HDMI5_PHY_PLL_CTL_0) == (0x2060U | (pll->VcoSel << 9)));
    assert(__Rd(&model->Phy, HDMI5_PHY_CTL_2) >> 16 == pll->Gain);
    assert(__Rd(&model->Phy, HDMI5_PHY_CTL_3) == (0x000865C0U | pll->Icp));
    assert(__Rd(&model->Rm, HDMI5_RM_OFFSET) == (0x80000000U | pll->RmOffset[0]));

    // The words that are the same for every clock.
    assert(__Rd(&model->Phy, HDMI5_PHY_PLL_CTL_1) == 0x008A7800U);
    assert(__Rd(&model->Phy, HDMI5_PHY_PLL_CAL_CFG_4) == 0x0E14E147U);
    assert(__Rd(&model->Phy, HDMI5_PHY_TMDS_CLK_WORD_SEL) == 0U);
    assert(__Rd(&model->Phy, HDMI5_PHY_CHANNEL_SWAP) == 0x3210U);
    assert(__Rd(&model->Phy, HDMI5_PHY_POWERDOWN_CTL) == 0x10U);
    __CheckPllResetIsLast(model, HDMI5_PHY_RESET_CTL, 0x30U);
}

static void
__CheckPhy6(const struct TestRegModel* model, const struct __Mode* mode)
{
    static const uint32_t misc[] = {
        0x810C6000U, 0x00B8C451U, 0x46402E31U, 0x00B8C005U, 0x42410261U,
        0xCC021001U, 0xC8301C80U, 0xB0804444U, 0xF80F8000U
    };

    __CheckLanes6(model, mode->Timing.PixelClockHz);
    assert(__Rd(&model->Phy, HDMI6_PHY_PLL_VCOCLK_DIV) == (0x400U | mode->Pll.Div[1]));
    assert(__Rd(&model->Rm, HDMI6_RM_OFFSET) == (0x80000000U | mode->Pll.RmOffset[1]));

    // The words that are the same for every clock.
    for (uint32_t i = 0; i < __COUNT(misc); i++) {
        assert(__Rd(&model->Phy, HDMI6_PHY_PLL_MISC_0 + i * 4U) == misc[i]);
    }
    assert(__Rd(&model->Phy, HDMI6_PHY_PLL_REFCLK) == 0x2036U);
    assert(__Rd(&model->Phy, HDMI6_PHY_PLL_POST_KDIV) == 9U);
    assert(__Rd(&model->Phy, HDMI6_PHY_TMDS_CLK_WORD_SEL) == 0U);
    assert(__Rd(&model->Phy, HDMI6_PHY_POWERUP_CTL) == 0x1CFU);
    __CheckPllResetIsLast(model, HDMI6_PHY_PLL_RESET_CTL, 1U);
}

/////////////////////////////////////////////////////////////////////////////
// Every mode

static void
__CheckMode(const struct __Output* output, const struct __Mode* mode)
{
    const struct TestRegModel* model = &output->Model;
    const struct __Chip*       chip = output->Chip;
    uint32_t                   videoControl;

    assert(output->Hw->OutputState == BcmDisplayOutputOn);
    if (chip->SoC == BcmDisplaySoCBcm2711) {
        __CheckPhy5(model, mode);
        assert(__Rd(&model->Scaler, HVS5_DISPCTRLX(0)) ==
               (0x80000000U | (mode->Timing.HActive << 16) | mode->Timing.VActive));
        videoControl = __Rd(&model->Hd, HDMI5_HD_VID_CTL);
        assert(((videoControl & HDMI5_HD_VID_CTL_HSYNC_LOW) == 0U) == mode->Timing.HSyncPositive);
        assert(((videoControl & HDMI5_HD_VID_CTL_VSYNC_LOW) == 0U) == mode->Timing.VSyncPositive);
    } else {
        __CheckPhy6(model, mode);
        assert(__Rd(&model->Scaler, HVS6D_DISP0_CTRL0) ==
               (0x80000000U | ((mode->Timing.HActive - 1U) << 16) | (mode->Timing.VActive - 1U)));
        videoControl = __Rd(&model->Hd, HDMI6_HD_VID_CTL);
        assert(((videoControl & HDMI6_HD_VID_CTL_HSYNC_LOW) == 0U) == mode->Timing.HSyncPositive);
        assert(((videoControl & HDMI6_HD_VID_CTL_VSYNC_LOW) == 0U) == mode->Timing.VSyncPositive);
    }

    for (uint32_t i = 0; i < __COUNT(mode->Hdmi); i++) {
        assert(__Rd(&model->Hdmi, chip->HdmiTimings[i]) == mode->Hdmi[i]);
    }
    assert(__Rd(&model->Pv, PV2_HORZA) == mode->PvHorizontal[chip->Index][0]);
    assert(__Rd(&model->Pv, PV2_HORZB) == mode->PvHorizontal[chip->Index][1]);
    assert(__Rd(&model->Pv, PV2_VERTA) == mode->PvVertical[0]);
    assert(__Rd(&model->Pv, PV2_VERTB) == mode->PvVertical[1]);

    assert(model->ClockCallCount == 3U);
    assert(model->ClockCalls[0].Clock == BcmDisplayClockScalerCore);
    assert(model->ClockCalls[0].RequestedHz == 500000000ULL);
    assert(model->ClockCalls[1].Clock == BcmDisplayClockHdmiHsm);
    assert(model->ClockCalls[1].RequestedHz == mode->HsmHz);
    assert(model->ClockCalls[2].Clock == BcmDisplayClockHdmiBvb);
    assert(model->ClockCalls[2].RequestedHz == mode->BvbHz);
}

// Starts and stops every mode on one backend, up through the list and down
// again, so a value that an earlier mode left behind is seen.
static void
__TestEveryMode(const struct __Chip* chip)
{
    struct __Output output;

    __Open(&output, chip);
    for (uint32_t i = 0; i < 2U * __COUNT(g_modes); i++) {
        const struct __Mode* mode = i < __COUNT(g_modes)
            ? &g_modes[i]
            : &g_modes[2U * __COUNT(g_modes) - 1U - i];

        assert(__Start(&output, &mode->Timing, BcmDisplaySignalHdmi, false) == OS_EOK);
        __CheckMode(&output, mode);
        assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);
        assert(__Stopped(&output));
    }
    __Close(&output);
}

// The clocks on both sides of every end of a lane row.
static void
__TestLaneRowEnds(const struct __Chip* chip)
{
    static const uint64_t ends[2][5] = {
        { 50000000, 75000000, 165000000, 250000000, 340000000 },
        { 222000000, 297000000 }
    };
    struct BcmDisplayTiming timing = __MODE_1920X1080->Timing;
    struct __Output         output;

    __Open(&output, chip);
    for (uint32_t i = 0; i < 5 && ends[chip->Index][i] != 0; i++) {
        uint64_t end = ends[chip->Index][i];
        bool     last = i == 4 || ends[chip->Index][i + 1] == 0;

        for (uint64_t clockHz = end; clockHz <= end + 1U; clockHz++) {
            timing.PixelClockHz = clockHz;
            if (last && clockHz > end) {
                // No row: the start fails and leaves nothing running.
                assert(__Start(&output, &timing, BcmDisplaySignalHdmi, false) == OS_ENOTSUPPORTED);
                assert(TestRegModelLogContains(&output.Model, "no lane settings for the clock"));
                assert(__Stopped(&output));
                continue;
            }
            assert(__Start(&output, &timing, BcmDisplaySignalHdmi, false) == OS_EOK);
            if (chip->SoC == BcmDisplaySoCBcm2711) {
                __CheckLanes5(&output.Model, clockHz);
            } else {
                __CheckLanes6(&output.Model, clockHz);
            }
            assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);
        }
    }
    __Close(&output);
}

// A clock rate the firmware does not grant ends the start with everything
// stopped, and a mode that needs less still starts.
static void
__TestRefusedClocks(const struct __Chip* chip)
{
    struct __Output output;

    __Open(&output, chip);
    output.Model.MaxClockHz[BcmDisplayClockHdmiBvb] = 149999999U;
    assert(__Start(&output, &__MODE_3840X2160->Timing, BcmDisplaySignalHdmi, true) == OS_EDEVFAULT);
    assert(TestRegModelLogContains(&output.Model, "raising the HDMI BVB clock to 150000000 Hz failed"));
    assert(__Stopped(&output));
    assert(__Start(&output, &__MODE_1920X1080->Timing, BcmDisplaySignalHdmi, false) == OS_EOK);
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);

    output.Model.MaxClockHz[BcmDisplayClockHdmiBvb] = 0;
    output.Model.MaxClockHz[BcmDisplayClockHdmiHsm] = 299969999U;
    assert(__Start(&output, &__MODE_3840X2160->Timing, BcmDisplaySignalHdmi, true) == OS_EDEVFAULT);
    assert(TestRegModelLogContains(&output.Model, "raising the HDMI HSM clock to 299970000 Hz failed"));
    assert(__Stopped(&output));
    __Close(&output);
}

/////////////////////////////////////////////////////////////////////////////
// Packets

// Checks that a slot holds the frame and zeros after it. Two words hold 7
// bytes: 3 in the first, whose highest byte is 0, and 4 in the second.
static void
__CheckSlot(const struct TestRegModel* model, uint32_t slot, const uint8_t* frame, uint32_t length)
{
    uint8_t  bytes[32] = { 0 };
    uint32_t count = 0;
    uint32_t sum = 0;

    for (uint32_t word = 0; word < 9U; word++) {
        uint32_t value = __Rd(&model->Packet, slot * 0x24U + word * 4U);
        uint32_t held = word % 2U == 0 ? 3U : 4U;

        assert(held == 4U || value >> 24 == 0U);
        for (uint32_t i = 0; i < held; i++) {
            bytes[count++] = (uint8_t)(value >> (8U * i));
        }
    }
    assert(memcmp(bytes, frame, length) == 0);
    for (uint32_t i = 0; i < count; i++) {
        assert(i < length || bytes[i] == 0U);
        sum += bytes[i];
    }
    assert(sum % 256U == 0U);
}

// Fills the packet memory with the bytes an earlier user may have left.
static void
__DirtyPacketMemory(struct TestRegModel* model)
{
    memset(model->Packet.Words, 0xEE, model->Packet.SizeBytes);
}

// Checks the slots the driver never uses.
static void
__CheckOtherSlots(const struct TestRegModel* model)
{
    for (uint32_t offset = 0; offset < model->Packet.SizeBytes; offset += 4U) {
        if (offset < 0x24U || offset >= 0x6CU) {
            assert(__Rd(&model->Packet, offset) == 0xEEEEEEEEU);
        }
    }
}

struct __AviCase {
    enum BcmDisplayShape Shape;
    uint8_t              Vic;
    uint8_t              HdmiVideoCode;
    uint8_t              Frame[17];
};

static void
__TestAviPacket(const struct __Chip* chip)
{
    static const struct __AviCase cases[] = {
        { BcmDisplayShape16To9, 16, 0, { 0x82, 0x02, 0x0D, 0x1D, 0x12, 0x28, 0x08, 0x10 } },
        { BcmDisplayShape4To3, 1, 0, { 0x82, 0x02, 0x0D, 0x3C, 0x12, 0x18, 0x08, 0x01 } },
        { BcmDisplayShapeNone, 0, 0, { 0x82, 0x02, 0x0D, 0x4D, 0x12, 0x08, 0x08, 0x00 } },
        // An HDMI video code takes the place of the video code.
        { BcmDisplayShape16To9, 95, 1, { 0x82, 0x02, 0x0D, 0x2D, 0x12, 0x28, 0x08, 0x00 } },
        { BcmDisplayShape16To9, 95, 0, { 0x82, 0x02, 0x0D, 0xCE, 0x12, 0x28, 0x08, 0x5F } }
    };
    struct BcmDisplayTiming timing = __MODE_1920X1080->Timing;
    struct __Output         output;

    __Open(&output, chip);
    for (uint32_t i = 0; i < __COUNT(cases); i++) {
        timing.Shape = cases[i].Shape;
        timing.Vic = cases[i].Vic;
        timing.HdmiVideoCode = cases[i].HdmiVideoCode;
        __DirtyPacketMemory(&output.Model);
        assert(__Start(&output, &timing, BcmDisplaySignalHdmi, false) == OS_EOK);
        __CheckSlot(&output.Model, __AVI_SLOT, cases[i].Frame, sizeof(cases[i].Frame));
        __CheckOtherSlots(&output.Model);

        // The monitor does not take the vendor packet, so its slot stays off
        // and is not written.
        assert(__Rd(&output.Model.Hdmi, chip->PacketConfig) == (__ALL_OFF | (1U << __AVI_SLOT)));
        assert(__Rd(&output.Model.Packet, 0x24U) == 0xEEEEEEEEU);
        assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);
        assert(__Stopped(&output));
    }
    __Close(&output);
}

static void
__TestVendorPacket(const struct __Chip* chip)
{
    static const uint8_t withCode1[] = { 0x81, 0x01, 0x05, 0x49, 0x03, 0x0C, 0x00, 0x20, 0x01 };
    static const uint8_t withCode4[] = { 0x81, 0x01, 0x05, 0x46, 0x03, 0x0C, 0x00, 0x20, 0x04 };
    static const uint8_t withoutCode[] = { 0x81, 0x01, 0x04, 0x6B, 0x03, 0x0C, 0x00, 0x00 };
    static const uint8_t avi4k[17] = { 0x82, 0x02, 0x0D, 0x2D, 0x12, 0x28, 0x08, 0x00 };
    static const uint8_t avi1080[17] = { 0x82, 0x02, 0x0D, 0x1D, 0x12, 0x28, 0x08, 0x10 };
    const uint32_t          bothOn = __ALL_OFF | (1U << __AVI_SLOT) | (1U << __VENDOR_SLOT);
    struct BcmDisplayTiming timing = __MODE_3840X2160->Timing;
    struct __Output         output;

    __Open(&output, chip);
    __DirtyPacketMemory(&output.Model);
    assert(__Start(&output, &timing, BcmDisplaySignalHdmi, true) == OS_EOK);
    __CheckSlot(&output.Model, __VENDOR_SLOT, withCode1, sizeof(withCode1));
    __CheckSlot(&output.Model, __AVI_SLOT, avi4k, sizeof(avi4k));
    __CheckOtherSlots(&output.Model);
    assert(__Rd(&output.Model.Hdmi, chip->PacketConfig) == bothOn);
    assert(!TestRegModelLogContains(&output.Model, "packet"));
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);
    assert(__Stopped(&output));

    timing.HdmiVideoCode = 4;
    assert(__Start(&output, &timing, BcmDisplaySignalHdmi, true) == OS_EOK);
    __CheckSlot(&output.Model, __VENDOR_SLOT, withCode4, sizeof(withCode4));
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);

    // A mode without a number after one with a number: the packet is sent as
    // well, one byte shorter.
    assert(__Start(&output, &__MODE_1920X1080->Timing, BcmDisplaySignalHdmi, true) == OS_EOK);
    __CheckSlot(&output.Model, __VENDOR_SLOT, withoutCode, sizeof(withoutCode));
    __CheckSlot(&output.Model, __AVI_SLOT, avi1080, sizeof(avi1080));
    assert(__Rd(&output.Model.Hdmi, chip->PacketConfig) == bothOn);
    __Close(&output);
}

// Checks the writes of one packet, from *next on: the bit of its slot off, the
// nine words of the slot in order, the bit on. others are the slots that stay
// on all the time.
static void
__CheckPacketWrites(
    const struct TestRegModel* model,
    const struct TestWrite*    writes,
    uint32_t*                  next,
    uint32_t                   slot,
    uint32_t                   others)
{
    assert(writes[*next].Bank == &model->Hdmi && writes[*next].Value == (__ALL_OFF | others));
    (*next)++;
    for (uint32_t word = 0; word < 9U; word++) {
        assert(writes[*next].Bank == &model->Packet && writes[*next].Offset == slot * 0x24U + word * 4U);
        (*next)++;
    }
    assert(writes[*next].Bank == &model->Hdmi && writes[*next].Value == (__ALL_OFF | others | (1U << slot)));
    (*next)++;
}

// The order of a start with both packets, on a block that still sends packets
// of the firmware and needs a while to stop them. The model notes a write to
// the memory of a slot that is still sent, and __Close checks for it.
static void
__TestPacketOrder(const struct __Chip* chip)
{
    struct TestWrite writes[TEST_MAX_WRITES];
    struct __Output  output;
    uint32_t         count = 0;
    uint32_t         next = 0;

    __Open(&output, chip);
    output.Model.Hdmi.Words[chip->PacketConfig / 4U] = __ALL_OFF | 0x1EU;
    output.Model.PacketIdleReads = 5U;
    assert(__Start(&output, &__MODE_3840X2160->Timing, BcmDisplaySignalHdmi, true) == OS_EOK);
    assert(!TestRegModelLogContains(&output.Model, "packet"));

    // Keep the writes to the packet word and to the packet memory.
    assert(output.Model.WriteCount <= TEST_MAX_WRITES);
    for (uint32_t i = 0; i < output.Model.WriteCount; i++) {
        const struct TestWrite* write = &output.Model.Writes[i];

        if (write->Bank == &output.Model.Packet ||
            (write->Bank == &output.Model.Hdmi && write->Offset == chip->PacketConfig)) {
            writes[count++] = *write;
        }
    }
    assert(count == 1U + 2U * 11U);
    assert(writes[next].Bank == &output.Model.Hdmi && writes[next].Value == __ALL_OFF);
    next++;
    __CheckPacketWrites(&output.Model, writes, &next, __AVI_SLOT, 0U);
    __CheckPacketWrites(&output.Model, writes, &next, __VENDOR_SLOT, 1U << __AVI_SLOT);
    assert(next == count);
    __Close(&output);
}

// A slot that never goes idle gets no packet. The other packet is sent, and
// the output comes up.
static void
__TestBusySlot(const struct __Chip* chip)
{
    struct __Output output;

    __Open(&output, chip);
    output.Model.PacketSlotsStuck = 1U << __VENDOR_SLOT;
    __DirtyPacketMemory(&output.Model);
    assert(__Start(&output, &__MODE_3840X2160->Timing, BcmDisplaySignalHdmi, true) == OS_EOK);
    assert(output.Hw->OutputState == BcmDisplayOutputOn);
    assert(TestRegModelLogContains(&output.Model, "HDMI0 still sends the old vendor packet after 100 ms"));
    assert(!TestRegModelLogContains(&output.Model, "AVI packet"));
    assert(__Rd(&output.Model.Packet, 0x24U) == 0xEEEEEEEEU);
    assert(__Rd(&output.Model.Hdmi, chip->PacketConfig) == (__ALL_OFF | (1U << __AVI_SLOT)));
    __Close(&output);

    __Open(&output, chip);
    output.Model.PacketSlotsStuck = 1U << __AVI_SLOT;
    __DirtyPacketMemory(&output.Model);
    assert(__Start(&output, &__MODE_3840X2160->Timing, BcmDisplaySignalHdmi, true) == OS_EOK);
    assert(TestRegModelLogContains(&output.Model, "HDMI0 still sends the old AVI packet after 100 ms"));
    assert(__Rd(&output.Model.Packet, 0x48U) == 0xEEEEEEEEU);
    assert(__Rd(&output.Model.Hdmi, chip->PacketConfig) == (__ALL_OFF | (1U << __VENDOR_SLOT)));
    __Close(&output);

    // A block that never reports a packet as sent only gives a line for each.
    __Open(&output, chip);
    output.Model.AutoReady = false;
    assert(__Start(&output, &__MODE_3840X2160->Timing, BcmDisplaySignalHdmi, true) == OS_EOK);
    assert(TestRegModelLogContains(&output.Model, "HDMI0 did not send the AVI packet within 100 ms"));
    assert(TestRegModelLogContains(&output.Model, "HDMI0 did not send the vendor packet within 100 ms"));
    __Close(&output);
}

// A register that cannot be reached in the vendor packet fails the start and
// stops everything.
static void
__TestVendorPacketFails(const struct __Chip* chip)
{
    struct __Output output;

    __Open(&output, chip);
    TestRegModelArmFault(&output.Model, output.Hw, &output.Model.Packet, 0x24U, 1U);
    assert(__Start(&output, &__MODE_3840X2160->Timing, BcmDisplaySignalHdmi, true) == OS_EDEVFAULT);
    assert(output.Model.Fault.State == TestFaultDone);
    assert(TestRegModelLogContains(&output.Model, "HDMI0 vendor InfoFrame write failed"));
    assert(__Stopped(&output));
    __Close(&output);
}

/////////////////////////////////////////////////////////////////////////////
// DVI

static void
__TestDvi(const struct __Chip* chip)
{
    struct __Output output;
    uint32_t        packetWrites;
    uint64_t        delay;

    // The firmware left the HDMI mode bit and some packets on.
    __Open(&output, chip);
    output.Model.Hdmi.Words[chip->Scheduler / 4U] |= 1U;
    output.Model.Hdmi.Words[chip->PacketConfig / 4U] = __ALL_OFF | 0x1EU;
    assert(__Start(&output, &__MODE_640X480->Timing, BcmDisplaySignalDvi, true) == OS_EOK);
    __CheckMode(&output, __MODE_640X480);
    assert((__Rd(&output.Model.Hdmi, chip->Scheduler) & 1U) == 0U);
    assert(output.Model.Packet.WriteCount == 0U);
    assert(__Rd(&output.Model.Hdmi, chip->PacketConfig) == __ALL_OFF);
    assert(!TestRegModelLogContains(&output.Model, "did not report"));
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);

    // An HDMI monitor and then a DVI monitor again.
    assert(__Start(&output, &__MODE_1920X1080->Timing, BcmDisplaySignalHdmi, true) == OS_EOK);
    assert((__Rd(&output.Model.Hdmi, chip->Scheduler) & 1U) == 1U);
    packetWrites = output.Model.Packet.WriteCount;
    assert(packetWrites == 18U);
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);
    assert(__Start(&output, &__MODE_1920X1080->Timing, BcmDisplaySignalDvi, true) == OS_EOK);
    assert((__Rd(&output.Model.Hdmi, chip->Scheduler) & 1U) == 0U);
    assert(output.Model.Packet.WriteCount == packetWrites);
    assert(__Rd(&output.Model.Hdmi, chip->PacketConfig) == __ALL_OFF);
    __Close(&output);

    // A block that goes on reporting HDMI as active gives a line after a
    // second, and the output comes up.
    __Open(&output, chip);
    output.Model.AutoReady = false;
    output.Model.Hdmi.Words[chip->Scheduler / 4U] |= 3U;
    delay = output.Model.TotalDelayUs;
    assert(__Start(&output, &__MODE_640X480->Timing, BcmDisplaySignalDvi, false) == OS_EOK);
    assert(output.Hw->OutputState == BcmDisplayOutputOn);
    assert(TestRegModelLogContains(&output.Model, "HDMI0 scheduler did not report HDMI as off within 1000 ms"));
    assert(output.Model.TotalDelayUs - delay >= 1000000U && output.Model.TotalDelayUs - delay < 1010000U);
    __Close(&output);
}

/////////////////////////////////////////////////////////////////////////////
// Times

// How long the HDMI block waits after its picture was cleared.
#define __HDMI_STOP_US 1000U

struct __StopTime {
    uint32_t RefreshMillihertz;
    uint32_t TimeoutUs;
};

// How long a stop waits for a pixel valve that does not stop.
static void
__TestStopTimes(const struct __Chip* chip)
{
    static const struct __StopTime times[] = {
        { 24000, 125000 }, { 30000, 100000 }, { 60000, 50000 }, { 75000, 50000 }
    };
    struct BcmDisplayTiming timing = __MODE_1920X1080->Timing;
    struct __Output         output;
    uint64_t                delay;

    for (uint32_t i = 0; i < __COUNT(times); i++) {
        __Open(&output, chip);
        timing.RefreshMillihertz = times[i].RefreshMillihertz;
        assert(__Start(&output, &timing, BcmDisplaySignalHdmi, false) == OS_EOK);
        output.Model.PvVideoStuck = true;
        delay = output.Model.TotalDelayUs;
        assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_ETIMEOUT);

        // The other steps run as well. Only the HDMI block waits in one.
        assert(output.Model.TotalDelayUs - delay == times[i].TimeoutUs + __HDMI_STOP_US);
        __Close(&output);
    }

    // The mode of the firmware is not known, so its stop gets the shortest
    // time.
    __Probe(&output, chip);
    output.Model.PvVideoStuck = true;
    assert(output.Hw->Ops->DisableBootPipeline(output.Hw) == OS_ETIMEOUT);
    assert(output.Model.TotalDelayUs == 50000U);
    __Close(&output);
}

/////////////////////////////////////////////////////////////////////////////
// From one mode to another

// Every pair of modes, as the module switches: a stop and a start. The second
// mode must leave nothing of the first behind.
static void
__TestSwitchModes(const struct __Chip* chip)
{
    for (uint32_t from = 0; from < __COUNT(g_modes); from++) {
        for (uint32_t to = 0; to < __COUNT(g_modes); to++) {
            struct __Output output;

            __Open(&output, chip);
            assert(__Start(&output, &g_modes[from].Timing, BcmDisplaySignalHdmi, true) == OS_EOK);
            assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);
            assert(__Stopped(&output));
            assert(__Start(&output, &g_modes[to].Timing, BcmDisplaySignalHdmi, true) == OS_EOK);
            __CheckMode(&output, &g_modes[to]);
            __Close(&output);
        }
    }
}

// A stop in which the pixel valve and the PHY fail. The steps between them
// run, the first error is returned, and a start over the failed stop brings the
// output up in the other mode.
static void
__TestStartAfterFailedStop(const struct __Chip* chip)
{
    struct __Output output;
    uint32_t        phyLength;

    __Open(&output, chip);
    assert(__Start(&output, &__MODE_1920X1080->Timing, BcmDisplaySignalHdmi, false) == OS_EOK);
    output.Model.PvVideoStuck = true;
    phyLength = output.Hw->Config.Hdmi.Phy.Length;
    output.Hw->Config.Hdmi.Phy.Length = 0;
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_ETIMEOUT);
    assert(output.Hw->OutputState == BcmDisplayOutputStopFailed);
    assert(TestRegModelLogContains(&output.Model, "PHY power down failed"));
    assert(TestRegModelLogContains(&output.Model, "a step of the output stop failed"));
    if (chip->SoC == BcmDisplaySoCBcm2711) {
        assert((__Rd(&output.Model.Scaler, HVS5_DISPCTRLX(0)) & HVS5_DISPCTRLX_ENABLE) == 0U);
    } else {
        assert((__Rd(&output.Model.Scaler, HVS6D_DISP0_CTRL0) & HVS6_DISP_CTRL0_ENB) == 0U);
    }
    assert((__Rd(&output.Model.Pv, PV2_CONTROL) & PV2_CONTROL_EN) == 0U);
    assert(__Rd(&output.Model.Hdmi, chip->PacketConfig) == __ALL_OFF);

    output.Model.PvVideoStuck = false;
    output.Hw->Config.Hdmi.Phy.Length = phyLength;
    assert(__Start(&output, &__MODE_640X480->Timing, BcmDisplaySignalHdmi, false) == OS_EOK);
    __CheckMode(&output, __MODE_640X480);
    assert(output.Hw->OutputState == BcmDisplayOutputOn);
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);
    assert(__Stopped(&output));
    __Close(&output);

    // A stop that failed is tried again as a whole.
    __Open(&output, chip);
    assert(__Start(&output, &__MODE_1920X1080->Timing, BcmDisplaySignalHdmi, false) == OS_EOK);
    output.Model.PvVideoStuck = true;
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_ETIMEOUT);
    output.Model.PvVideoStuck = false;
    assert(output.Hw->Ops->DisableOutput(output.Hw) == OS_EOK);
    assert(__Stopped(&output));
    __Close(&output);
}

static void
__TestFrameTimes(void)
{
    assert(BcmDisplayFramesToUs(60000U, 1U) == 16666U);
    assert(BcmDisplayFramesToUs(60000U, 12U) == 200000U);
    assert(BcmDisplayFramesToUs(24000U, 1U) == 41666U);
    assert(BcmDisplayFramesToUs(24000U, 12U) == 500000U);
    assert(BcmDisplayFramesToUs(0U, 12U) == 200000U);
}

int
main(void)
{
    __TestFrameTimes();
    for (uint32_t i = 0; i < __COUNT(g_chips); i++) {
        __TestEveryMode(&g_chips[i]);
        __TestLaneRowEnds(&g_chips[i]);
        __TestRefusedClocks(&g_chips[i]);
        __TestAviPacket(&g_chips[i]);
        __TestVendorPacket(&g_chips[i]);
        __TestPacketOrder(&g_chips[i]);
        __TestBusySlot(&g_chips[i]);
        __TestVendorPacketFails(&g_chips[i]);
        __TestDvi(&g_chips[i]);
        __TestStopTimes(&g_chips[i]);
        __TestSwitchModes(&g_chips[i]);
        __TestStartAfterFailedStop(&g_chips[i]);
        printf("modes_test: %s passed\n", g_chips[i].Name);
    }
    printf("modes_test: PASSED\n");
    return 0;
}
