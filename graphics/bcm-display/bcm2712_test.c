/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests for the BCM2712 (Pi 5 / CM5) display hardware backend, covering
 * both HVS6 C0 and D0 steppings and the HD_VID_CTL_ENABLE hang guard.
 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "bcm2712/registers.h"
#include "reg_model.h"

static uint32_t
__Rd(const struct TestRegBank* bank, uint32_t offset)
{
    return bank->Words[offset / 4U];
}

static void
__TestProbeSteppings(void)
{
    struct TestRegModel           model;
    struct BcmDisplayHwConfig     cfg;
    struct BcmDisplayHw*          hw = NULL;
    enum BcmDisplayScalerStepping stepping = 0;

    TestRegModelInit(&model, BcmDisplaySoCBcm2712);
    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2712Create(&cfg, &hw) == OS_EOK);

    // Unknown version must fail cleanly.
    model.Scaler.Words[HVS6_VERSION / 4U] = 0x55U;
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_ENOTSUPPORTED);

    model.Scaler.Words[HVS6_VERSION / 4U] = HVS6_VERSION_C0;
    model.Scaler.Words[HVS6_CXM_SIZE / 4U] = 4096U;
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EOK);
    assert(stepping == BcmDisplaySteppingHvs6C0);
    assert(hw->ListWords == 4096U);

    model.Scaler.Words[HVS6_VERSION / 4U] = HVS6_VERSION_D0;
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EOK);
    assert(stepping == BcmDisplaySteppingHvs6D0);

    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

static void
__TestSteppingLifecycle(bool isD0)
{
    struct TestRegModel           model;
    struct BcmDisplayHwConfig     cfg;
    struct BcmDisplayHw*          hw = NULL;
    enum BcmDisplayScalerStepping stepping = 0;
    struct BcmDisplayPlane        plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U,
        .DeviceAddress = 0x1256789000ULL
    };
    uint32_t slot0 = 0;
    uint32_t slot1 = 0;
    uint32_t active = 0;
    uint32_t dlistBase;

    TestRegModelInit(&model, BcmDisplaySoCBcm2712);
    model.Scaler.Words[HVS6_VERSION / 4U] = isD0 ? HVS6_VERSION_D0 : HVS6_VERSION_C0;
    model.Scaler.Words[HVS6_CXM_SIZE / 4U] = 4096U;
    // Active boot pipeline with HD_VID_CTL_ENABLE set.
    model.Pv.Words[PV0_CONTROL / 4U] = PV0_CONTROL_EN;
    model.Pv.Words[PV0_VCONTROL / 4U] = PV0_VCONTROL_VIDEN;
    model.Hd.Words[HDMI6_HD_VID_CTL / 4U] = HDMI6_HD_VID_CTL_ENABLE;
    model.Scaler.Words[(isD0 ? HVS6D_DISP0_CTRL0 : HVS6C_DISP0_CTRL0) / 4U] = HVS6_DISP_CTRL0_ENB;

    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2712Create(&cfg, &hw) == OS_EOK);
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EOK);

    // DisableBootPipeline must NOT clear HD_VID_CTL_ENABLE on BCM2712.
    assert(hw->Ops->DisableBootPipeline(hw) == OS_EOK);
    assert(TestRegModelLogContains(&model, "bcm2712: disabling boot pipeline on HVS channel 0"));
    assert(!TestRegModelLogContains(&model, "boot pixel valve is off"));
    assert(!model.SawHdVidCtlEnableCleared);
    assert((__Rd(&model.Hd, HDMI6_HD_VID_CTL) & HDMI6_HD_VID_CTL_ENABLE) != 0U);
    assert((__Rd(&model.Hd, HDMI6_HD_VID_CTL) & HDMI6_HD_VID_CTL_CLRRGB) != 0U);
    assert((__Rd(&model.Hd, HDMI6_HD_VID_CTL) & HDMI6_HD_VID_CTL_BLANKPIX) != 0U);

    assert(hw->Ops->InitScaler(hw) == OS_EOK);
    assert(__Rd(&model.Scaler, isD0 ? HVS6D_PRI_MAP0 : HVS6C_PRI_MAP0) == 0xFFFFFFFFU);
    if (isD0) {
        assert(__Rd(&model.Scaler, HVS6D_CSC_CFG(0)) == 1U);
    } else {
        assert(__Rd(&model.Scaler, HVS6C_CSC_CTRL(0)) == HVS6C_CSC_ENABLE);
    }

    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot0) == OS_EOK);
    assert(slot0 == BCM_DISPLAY_DLIST_SLOT_0);
    assert(model.ResetCount == 1U);
    assert(model.ClockCallCount == 3U);

    // Verify 40-bit address split across word 5 (high byte) and word 6 (low 32).
    dlistBase = BCM_DISPLAY_SCALER_DLIST_OFFSET + slot0 * 4U;
    if (isD0) {
        assert((__Rd(&model.Scaler, dlistBase + 0U) & HVS6D_CTL0_ALPHA_MASK_FIXED) == HVS6D_CTL0_ALPHA_MASK_FIXED);
    } else {
        assert((__Rd(&model.Scaler, dlistBase + 8U) & HVS6_CTL2_ALPHA_MODE_FIXED) != 0U);
    }
    assert(__Rd(&model.Scaler, dlistBase + 12U) == ((1079U << 16) | 1919U));
    assert(__Rd(&model.Scaler, dlistBase + 20U) == 0x12U);
    assert(__Rd(&model.Scaler, dlistBase + 24U) == 0x56789000U);
    assert(__Rd(&model.Scaler, dlistBase + 32U) == BCM_DISPLAY_CTL0_END);

    // Verify VERTB0/VERTB1 split.
    assert(__Rd(&model.Hdmi, HDMI6_VERTB0) == 36U);
    assert(__Rd(&model.Hdmi, HDMI6_VERTB1) == ((1100U << 16) | 36U));

    // Verify PV0 uses 1 pixel per clock and ODD_TIMING + PIPE_INIT_CTRL.
    assert(__Rd(&model.Pv, PV0_HORZB) == ((88U << 16) | 1920U));
    assert((__Rd(&model.Pv, PV0_VCONTROL) & PV0_VCONTROL_ODD_TIMING) != 0U);
    assert((__Rd(&model.Pv, PV0_PIPE_INIT_CTRL) & PV0_PIPE_INIT_EN) != 0U);

    // Present second frame on alternate slot.
    plane.DeviceAddress = 0x1257000000ULL;
    assert(hw->Ops->Present(hw, &plane, &slot1) == OS_EOK);
    assert(slot1 == BCM_DISPLAY_DLIST_SLOT_1);
    TestRegModelLatchBcm2712(&model, isD0, 0U);
    assert(hw->Ops->ReadActiveList(hw, &active) == OS_EOK);
    assert(active == slot1);

    // DisableOutput must ALSO never clear HD_VID_CTL_ENABLE on BCM2712.
    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    assert(!model.SawHdVidCtlEnableCleared);
    assert((__Rd(&model.Hd, HDMI6_HD_VID_CTL) & HDMI6_HD_VID_CTL_ENABLE) != 0U);
    assert((__Rd(&model.Phy, HDMI6_PHY_POWERUP_CTL)) == 0U);
    assert(!TestRegModelAnyOutOfBounds(&model));

    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

static void
__TestWaitsOnlyWarnAndClockRates(void)
{
    struct TestRegModel       model;
    struct BcmDisplayHwConfig cfg;
    struct BcmDisplayHw*      hw = NULL;
    struct BcmDisplayPlane    plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U,
        .DeviceAddress = 0x1256789000ULL
    };
    char     expected[TEST_LOG_LINE_BYTES];
    uint32_t slot = 0;

    TestRegModelInit(&model, BcmDisplaySoCBcm2712);
    model.AutoReady = false;
    model.ClockExtraHz = 4321U;
    model.Scaler.Words[HVS6_VERSION / 4U] = HVS6_VERSION_D0;
    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2712Create(&cfg, &hw) == OS_EOK);
    hw->Stepping = BcmDisplaySteppingHvs6D0;

    // A stopped PV0 makes DisableBootPipeline a no-op that says so.
    assert(hw->Ops->DisableBootPipeline(hw) == OS_EOK);
    assert(TestRegModelLogContains(&model, "bcm2712: boot pixel valve is off, nothing to stop"));
    assert(!TestRegModelLogContains(&model, "disabling boot pipeline"));

    // The BCM2712 start keeps the pulse of the HDMI0 reset line.
    assert(model.ResetCount == 0U);

    // No wait ever sees its bit. As in Linux each only warns.
    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOn);
    assert(model.ResetCount == 1U);
    assert((__Rd(&model.Hdmi, HDMI6_RAM_PACKET_CONFIG) & (1U << BCM_DISPLAY_AVI_PACKET_ID)) != 0U);
    assert(TestRegModelLogContains(&model, "bcm2712: HDMI0 scheduler did not report active"));
    assert(TestRegModelLogContains(&model, "bcm2712: HDMI0 did not send the AVI packet within 100 ms"));
    assert(!TestRegModelLogContains(&model, "still sends the old AVI packet"));
    assert(TestRegModelLogContains(&model, "bcm2712: HDMI0 FIFO recenter did not report done"));

    snprintf(expected, sizeof(expected),
             "bcm2712: HVS core clock asked for at least %llu Hz, firmware set %llu Hz",
             (unsigned long long)BCM_DISPLAY_HVS_CORE_MIN_HZ,
             (unsigned long long)(BCM_DISPLAY_HVS_CORE_MIN_HZ + 4321U));
    assert(TestRegModelLogContains(&model, expected));
    assert(TestRegModelLogContains(&model, "bcm2712: HDMI HSM clock asked for at least"));
    assert(TestRegModelLogContains(&model, "bcm2712: HDMI BVB clock asked for at least"));

    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

// Brings a D0 backend to the point where EnableOutput runs in the module: the
// scaler probed, the boot pipeline (PV0 on channel 0) stopped and the scaler
// set up.
static struct BcmDisplayHw*
__CreateReadyBackend(
    struct TestRegModel*       model,
    struct BcmDisplayHwConfig* cfg)
{
    struct BcmDisplayHw*          hw = NULL;
    enum BcmDisplayScalerStepping stepping = 0;

    TestRegModelInit(model, BcmDisplaySoCBcm2712);
    model->Scaler.Words[HVS6_VERSION / 4U] = HVS6_VERSION_D0;
    model->Scaler.Words[HVS6_CXM_SIZE / 4U] = 4096U;
    model->Pv.Words[PV0_CONTROL / 4U] = PV0_CONTROL_EN;
    model->Pv.Words[PV0_VCONTROL / 4U] = PV0_VCONTROL_VIDEN;
    model->Hd.Words[HDMI6_HD_VID_CTL / 4U] = HDMI6_HD_VID_CTL_ENABLE;
    model->Scaler.Words[HVS6D_DISP0_CTRL0 / 4U] = HVS6_DISP_CTRL0_ENB;
    TestRegModelFillConfig(model, cfg);
    assert(BcmDisplayBcm2712Create(cfg, &hw) == OS_EOK);
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EOK);
    assert(hw->Ops->DisableBootPipeline(hw) == OS_EOK);
    assert(hw->Ops->InitScaler(hw) == OS_EOK);
    return hw;
}

// True when nothing of output 0 runs: the scaler channel, the pixel valve,
// its frame interrupt and the HDMI PHY are all stopped. HD_VID_CTL_ENABLE must
// never have been cleared, as that hangs the BCM2712.
static bool
__OutputStopped(const struct TestRegModel* model)
{
    return (__Rd(&model->Scaler, HVS6D_DISP0_CTRL0) & HVS6_DISP_CTRL0_ENB) == 0U &&
           (__Rd(&model->Pv, PV0_CONTROL) & PV0_CONTROL_EN) == 0U &&
           (__Rd(&model->Pv, PV0_VCONTROL) & PV0_VCONTROL_VIDEN) == 0U &&
           __Rd(&model->Pv, PV0_INTEN) == 0U &&
           __Rd(&model->Phy, HDMI6_PHY_POWERUP_CTL) == 0U &&
           __Rd(&model->Phy, HDMI6_PHY_PLL_POST_KDIV) == HDMI6_PHY_POST_KDIV_BYPASS &&
           !model->SawHdVidCtlEnableCleared;
}

// True when the HDMI encoder's video output is blanked as
// Bcm2712HdmiDisableVideo leaves it. Clearing HDMI6_HD_VID_CTL_ENABLE hangs
// the BCM2712, so that step keeps the enable bit and sets CLRRGB and BLANKPIX
// instead. __StopFailedStart runs it after every failed start, whatever step
// failed, so every case checks it. Before the start the test leaves only the
// enable bit set in HD_VID_CTL. CLRRGB then comes only from the stop, or from
// the start itself in the cases that fail after the HDMI video start.
static bool
__HdmiVideoBlanked(const struct TestRegModel* model)
{
    uint32_t vidctl = __Rd(&model->Hd, HDMI6_HD_VID_CTL);

    return (vidctl & HDMI6_HD_VID_CTL_ENABLE) != 0U &&
           (vidctl & HDMI6_HD_VID_CTL_CLRRGB) != 0U &&
           (vidctl & HDMI6_HD_VID_CTL_BLANKPIX) != 0U &&
           !model->SawHdVidCtlEnableCleared;
}

/**
 * One way to make a step of EnableOutput fail.
 * FailClock: Number of the clock request that fails (1 to 3), 0 for none.
 * Format: Image format, 0 for XRGB8888.
 * BankOffset: offsetof the model bank of a window fault, or SIZE_MAX for none.
 * Offset, Occurrence: The armed register of the window fault.
 * StepLine: Text of the log line the failed step must print.
 */
struct __FailCase {
    const char* Name;
    uint32_t    FailClock;
    bool        FailReset;
    uint32_t    Format;
    size_t      BankOffset;
    uint32_t    Offset;
    uint32_t    Occurrence;
    const char* StepLine;
};

#define __NO_FAULT SIZE_MAX
#define __BANK(name) offsetof(struct TestRegModel, name)
#define __DLIST_WORD(i) (BCM_DISPLAY_SCALER_DLIST_OFFSET + (BCM_DISPLAY_DLIST_SLOT_0 + (i)) * 4U)

static const struct __FailCase g_failCases[] = {
    { "HVS core clock", 1, false, 0, __NO_FAULT, 0, 0, "raising the HVS core clock" },
    { "HDMI HSM clock", 2, false, 0, __NO_FAULT, 0, 0, "raising the HDMI HSM clock" },
    { "HDMI BVB clock", 3, false, 0, __NO_FAULT, 0, 0, "raising the HDMI BVB clock" },
    { "HDMI reset line", 0, true, 0, __NO_FAULT, 0, 0, "HDMI0 reset (dvp reset line) failed" },
    { "HDMI reset registers", 0, false, 0, __BANK(Hd), HDMI6_HD_DVP_CTL, 1, "HDMI0 reset failed" },
    { "unknown image format", 0, false, 7U, __NO_FAULT, 0, 0, "HVS6 display list write failed" },
    { "display list write", 0, false, 0, __BANK(Scaler), __DLIST_WORD(0), 1, "HVS6 display list write failed" },
    { "display list install", 0, false, 0, __BANK(Scaler), __DLIST_WORD(8), 1, "HVS6 display list install failed" },
    { "channel start", 0, false, 0, __BANK(Scaler), HVS6D_DISP0_CTRL0, 1, "HVS6 channel start failed" },
    { "PHY setup", 0, false, 0, __BANK(Phy), HDMI6_PHY_PLL_MISC_0, 1, "HDMI0 PHY setup failed" },
    { "HDMI timings", 0, false, 0, __BANK(Hdmi), HDMI6_SCHEDULER_CONTROL, 1, "HDMI0 timing setup failed" },
    { "PV0 setup", 0, false, 0, __BANK(Pv), PV0_HORZA, 1, "PV0 setup failed" },
    { "PV0 enable", 0, false, 0, __BANK(Pv), PV0_CONTROL, 5, "PV0 enable failed" },
    { "CSC and FIFO", 0, false, 0, __BANK(Csc), HDMI6_CSC_12_11, 1, "HDMI0 CSC and FIFO setup failed" },
    { "PV0 video start", 0, false, 0, __BANK(Pv), PV0_VCONTROL, 2, "PV0 video start failed" },
    { "HDMI video start", 0, false, 0, __BANK(Hd), HDMI6_HD_VID_CTL, 1, "HDMI0 video start failed" },
    { "packet switch off", 0, false, 0, __BANK(Hdmi), HDMI6_SCHEDULER_CONTROL, 5,
      "HDMI0 packet switch off failed" },
    { "AVI InfoFrame", 0, false, 0, __BANK(Packet), BCM_DISPLAY_HDMI_PACKET_STRIDE * BCM_DISPLAY_AVI_PACKET_ID, 1,
      "HDMI0 AVI InfoFrame write failed" },
    { "FIFO recenter", 0, false, 0, __BANK(Hdmi), HDMI6_FIFO_CTL, 2, "HDMI0 FIFO recenter failed" },
};

static void
__TestFailedEnableStopsOutput(void)
{
    for (size_t i = 0; i < sizeof(g_failCases) / sizeof(g_failCases[0]); i++) {
        const struct __FailCase*  failCase = &g_failCases[i];
        struct TestRegModel       model;
        struct BcmDisplayHwConfig cfg;
        struct BcmDisplayHw*      hw;
        struct BcmDisplayPlane    plane = {
            .Format = failCase->Format != 0 ? (enum DisplayFormat)failCase->Format : DisplayFormatXrgb8888,
            .Width = 1920U,
            .Height = 1080U,
            .Stride = 1920U * 4U,
            .DeviceAddress = 0x1256789000ULL
        };
        uint32_t slot = 0;
        bool     passed;

        hw = __CreateReadyBackend(&model, &cfg);
        model.Hd.Words[HDMI6_HD_VID_CTL / 4U] = HDMI6_HD_VID_CTL_ENABLE;
        model.FailClockNumber = failCase->FailClock;
        model.FailReset = failCase->FailReset;
        if (failCase->BankOffset != __NO_FAULT) {
            TestRegModelArmFault(&model, hw, (struct TestRegBank*)((char*)&model + failCase->BankOffset),
                                 failCase->Offset, failCase->Occurrence);
        }

        passed = hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) != OS_EOK &&
                 (failCase->BankOffset == __NO_FAULT || model.Fault.State == TestFaultDone) &&
                 TestRegModelLogContains(&model, failCase->StepLine) &&
                 TestRegModelLogContains(&model, "bcm2712: output stopped after the failed start") &&
                 hw->OutputState == BcmDisplayOutputOff &&
                 __OutputStopped(&model) &&
                 __HdmiVideoBlanked(&model) &&
                 !TestRegModelAnyOutOfBounds(&model);
        if (!passed) {
            printf("bcm2712_test: failed start \"%s\" did not stop the output\n", failCase->Name);
            TestRegModelPrintLog(&model);
        }
        assert(passed);

        assert(hw->Ops->DisableOutput(hw) == OS_EOK);
        hw->Ops->Destroy(hw);
        TestRegModelDestroy(&model);
    }
}

// The video start writes HD_VID_CTL twice, as on the BCM2711. The second
// write only clears the blank pixel bit and must not carry the colour clear
// bit (CLRRGB) or the frame counter reset of the first write again. The
// model reads both bits back as 0, as the BCM2711 does. The boot pipeline
// stop writes the word once before the start.
static void
__TestVideoStartWritesPulseBitsOnce(void)
{
    struct TestRegModel       model;
    struct BcmDisplayHwConfig cfg;
    struct BcmDisplayHw*      hw;
    struct BcmDisplayPlane    plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U,
        .DeviceAddress = 0x1256789000ULL
    };
    const uint32_t pulseBits = HDMI6_HD_VID_CTL_CLRRGB | HDMI6_HD_VID_CTL_FRAME_RST;
    uint32_t       writesBefore;
    uint32_t       slot = 0;

    hw = __CreateReadyBackend(&model, &cfg);
    model.HdVidCtlPulseBits = pulseBits;
    writesBefore = model.HdVidCtlWriteCount;
    assert(writesBefore + 2U <= TEST_MAX_VID_CTL_WRITES);

    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EOK);
    assert(model.HdVidCtlWriteCount == writesBefore + 2U);
    assert((model.HdVidCtlWrites[writesBefore] & pulseBits) == pulseBits);
    assert((model.HdVidCtlWrites[writesBefore + 1U] & HDMI6_HD_VID_CTL_ENABLE) != 0U);
    assert((model.HdVidCtlWrites[writesBefore + 1U] & pulseBits) == 0U);
    assert((model.HdVidCtlWrites[writesBefore + 1U] & HDMI6_HD_VID_CTL_BLANKPIX) == 0U);
    assert(!TestRegModelAnyOutOfBounds(&model));

    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

// The HDMI block keeps sending the old packet of the AVI slot after the slot
// was switched off. The packet memory must not change under it, so the
// InfoFrame is not written and the slot stays off. As in Linux
// (vc4_hdmi_write_infoframe) the start goes on and the output comes up.
static void
__TestBusyPacketSlotGetsNoInfoFrame(void)
{
    struct TestRegModel       model;
    struct BcmDisplayHwConfig cfg;
    struct BcmDisplayHw*      hw;
    struct BcmDisplayPlane    plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U,
        .DeviceAddress = 0x1256789000ULL
    };
    uint32_t packetWritesBefore;
    uint32_t slot = 0;

    hw = __CreateReadyBackend(&model, &cfg);
    model.PacketSlotsStuck = 0xFFFFU;
    packetWritesBefore = model.Packet.WriteCount;

    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOn);
    assert(TestRegModelLogContains(&model, "bcm2712: HDMI0 still sends the old AVI packet after 100 ms"));
    assert(model.Packet.WriteCount == packetWritesBefore);
    assert(__Rd(&model.Hdmi, HDMI6_RAM_PACKET_CONFIG) == HDMI6_RAM_PACKET_ENABLE);
    assert(!TestRegModelAnyOutOfBounds(&model));

    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

static void
__TestFailedStopKeepsStarting(void)
{
    struct TestRegModel       model;
    struct BcmDisplayHwConfig cfg;
    struct BcmDisplayHw*      hw;
    struct BcmDisplayPlane    plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U,
        .DeviceAddress = 0x1256789000ULL
    };
    uint32_t slot = 0;

    // The HDMI video start fails after PV0 runs, and the pixel valve does not
    // stop. The other stop steps still run and the output stays Starting.
    hw = __CreateReadyBackend(&model, &cfg);
    model.PvVideoStuck = true;
    TestRegModelArmFault(&model, hw, &model.Hd, HDMI6_HD_VID_CTL, 1);
    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EDEVFAULT);
    assert(hw->OutputState == BcmDisplayOutputStarting);
    assert(TestRegModelLogContains(&model, "PV0 video stop (video enable bit did not clear) failed"));
    assert(TestRegModelLogContains(&model, "the scaler may still read the image"));
    assert((__Rd(&model.Scaler, HVS6D_DISP0_CTRL0) & HVS6_DISP_CTRL0_ENB) == 0U);
    assert((__Rd(&model.Pv, PV0_CONTROL) & PV0_CONTROL_EN) == 0U);
    assert(__Rd(&model.Phy, HDMI6_PHY_POWERUP_CTL) == 0U);

    model.PvVideoStuck = false;
    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOff);
    assert(__OutputStopped(&model));
    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

static void
__TestDumpStateOnlyReads(bool isD0)
{
    struct TestRegModel       model;
    struct BcmDisplayHwConfig cfg;
    struct BcmDisplayHw*      hw = NULL;
    struct BcmDisplayHwState  state;
    uint32_t                  ctrl0 = isD0 ? HVS6D_DISP0_CTRL0 : HVS6C_DISP0_CTRL0;
    uint32_t                  status = isD0 ? HVS6D_DISP0_STATUS : HVS6C_DISP0_STATUS;
    uint32_t                  lptrs = isD0 ? HVS6D_DISP0_LPTRS : HVS6C_DISP0_LPTRS;
    uint32_t                  dl = isD0 ? HVS6D_DISP0_DL : HVS6C_DISP0_DL;
    uint32_t                  writes;

    TestRegModelInit(&model, BcmDisplaySoCBcm2712);
    model.AutoReady = false;
    model.Scaler.Words[ctrl0 / 4U] = 0x877F0437U;
    // Mode RUN, the EMPTY bit (22) above the frame counter, frame 9, line 291.
    model.Scaler.Words[status / 4U] = (1U << 22) | (2U << HVS6_DISP_STATUS_MODE_SHIFT) |
                                      (9U << HVS6_DISP_STATUS_FRCNT_SHIFT) | 0x0123U;
    model.Scaler.Words[HVS6_CONTROL / 4U] = HVS6_CONTROL_HVS_EN | 0x10U;
    model.Pv.Words[PV0_INTEN / 4U] = PV0_INT_VFP_START;
    model.Pv.Words[PV0_STAT / 4U] = 0x00000200U;
    model.Hd.Words[HDMI6_HD_VID_CTL / 4U] = 0x80800000U;
    model.Dvp.Words[HDMI6_DVP_CLOCK_STOP / 4U] = 0x00000002U;
    model.Phy.Words[HDMI6_PHY_RESET_CTL / 4U] = 0x0000000FU;
    model.Phy.Words[HDMI6_PHY_POWERUP_CTL / 4U] = 0x00000003U;
    model.Rm.Words[HDMI6_RM_CONTROL / 4U] = 0x00000011U;
    model.Scaler.Words[lptrs / 4U] = BCM_DISPLAY_DLIST_SLOT_1;
    model.Scaler.Words[dl / 4U] = 0xABC00000U | BCM_DISPLAY_DLIST_SLOT_0;
    model.Pv.Words[PV0_CONTROL / 4U] = 0x07174001U;
    model.Pv.Words[PV0_VCONTROL / 4U] = 3U;
    model.Pv.Words[PV0_INTSTAT / 4U] = PV0_INT_VFP_START;
    model.Hdmi.Words[HDMI6_SCHEDULER_CONTROL / 4U] = 0x00008021U;
    model.Hdmi.Words[HDMI6_FIFO_CTL / 4U] = 0x00000041U;
    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2712Create(&cfg, &hw) == OS_EOK);
    hw->Stepping = isD0 ? BcmDisplaySteppingHvs6D0 : BcmDisplaySteppingHvs6C0;

    writes = model.Scaler.WriteCount + model.Pv.WriteCount + model.Hdmi.WriteCount + model.Hd.WriteCount +
             model.Phy.WriteCount + model.Dvp.WriteCount + model.Rm.WriteCount;
    assert(hw->Ops->DumpState(hw, &state) == OS_EOK);
    assert(state.ScalerChannelControl == 0x877F0437U);
    assert(state.ScalerChannelStatus == 0x00494123U);
    assert(state.ScalerListHead == BCM_DISPLAY_DLIST_SLOT_1);
    assert(state.ScalerActiveList == BCM_DISPLAY_DLIST_SLOT_0);
    assert(state.PvControl == 0x07174001U);
    assert(state.PvVControl == 3U);
    assert(state.PvIntStatus == PV0_INT_VFP_START);
    assert(state.HdmiScheduler == 0x00008021U);
    assert(state.HdmiFifo == 0x00000041U);
    assert(strcmp(state.Moving, "HVS stat 0x00494123 line 291 frames 9, PV stat 0x00000200") == 0);
    assert(strcmp(state.Feed, "HVS control 0x80000010, PV inten 0x00000080 intstat 0x00000080") == 0);
    assert(strcmp(state.Encoder, "vid 0x80800000 clock stop 0x00000002, PHY reset 0x0000000f powerup 0x00000003, "
                                 "RM control 0x00000011") == 0);
    assert(model.Scaler.WriteCount + model.Pv.WriteCount + model.Hdmi.WriteCount + model.Hd.WriteCount +
           model.Phy.WriteCount + model.Dvp.WriteCount + model.Rm.WriteCount == writes);
    assert(__Rd(&model.Pv, PV0_INTSTAT) == PV0_INT_VFP_START);
    assert(hw->OutputState == BcmDisplayOutputOff);

    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

int
main(void)
{
    __TestProbeSteppings();
    __TestSteppingLifecycle(false);
    __TestSteppingLifecycle(true);
    __TestWaitsOnlyWarnAndClockRates();
    __TestFailedEnableStopsOutput();
    __TestVideoStartWritesPulseBitsOnce();
    __TestBusyPacketSlotGetsNoInfoFrame();
    __TestFailedStopKeepsStarting();
    __TestDumpStateOnlyReads(false);
    __TestDumpStateOnlyReads(true);
    printf("bcm2712_test: PASSED\n");
    return 0;
}
