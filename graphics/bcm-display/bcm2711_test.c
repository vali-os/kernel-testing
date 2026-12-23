/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests for the BCM2711 (Pi 4) display hardware backend.
 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "bcm2711/registers.h"
#include "reg_model.h"

static uint32_t
__Rd(const struct TestRegBank* bank, uint32_t offset)
{
    return bank->Words[offset / 4U];
}

static void
__TestProbeRejectsZeroAndShortWindow(void)
{
    struct TestRegModel           model;
    struct BcmDisplayHwConfig     cfg;
    struct BcmDisplayHw*          hw = NULL;
    enum BcmDisplayScalerStepping stepping = 0;

    TestRegModelInit(&model, BcmDisplaySoCBcm2711);
    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2711Create(&cfg, &hw) == OS_EOK);

    // Zero ctrl and id means absent hardware (e.g. QEMU raspi4b).
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_ENOENT);
    assert(model.Scaler.WriteCount == 0U);
    hw->Ops->Destroy(hw);

    // Short scaler window must be rejected before any register access.
    model.Scaler.ReadCount = 0U;
    cfg.Scaler.Length = 0x100U;
    assert(BcmDisplayBcm2711Create(&cfg, &hw) == OS_EOK);
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EINVALPARAMS);
    assert(model.Scaler.ReadCount == 0U);
    hw->Ops->Destroy(hw);

    TestRegModelDestroy(&model);
}

static void
__TestAviChecksumAndFields(void)
{
    uint8_t frame[BCM_DISPLAY_AVI_FRAME_BYTES];
    uint8_t sum = 0;

    BcmDisplayBuildAviInfoFrame(BcmDisplayFixedMode1080p60(), frame);
    assert(frame[0] == BCM_DISPLAY_AVI_INFOFRAME_TYPE);
    assert(frame[1] == 2U);
    assert(frame[2] == 13U);
    assert(frame[7] == 16U);
    for (size_t i = 0; i < sizeof(frame); i++) {
        sum = (uint8_t)(sum + frame[i]);
    }
    assert(sum == 0U);
}

static void
__TestFullLifecycle(void)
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
        .DeviceAddress = 0x3E400000ULL
    };
    uint32_t slot0 = 0;
    uint32_t slot1 = 0;
    uint32_t active = 0;
    uint32_t dlistBase;

    TestRegModelInit(&model, BcmDisplaySoCBcm2711);
    model.Scaler.Words[HVS5_DISPCTRL / 4U] = HVS5_DISPCTRL_ENABLE;
    model.Scaler.Words[HVS5_DISPID / 4U] = 0x00000050U;
    // Simulate active boot firmware pipeline on PV2 -> channel 0.
    model.Pv.Words[PV2_CONTROL / 4U] = PV2_CONTROL_EN;
    model.Pv.Words[PV2_VCONTROL / 4U] = PV2_VCONTROL_VIDEN;
    model.Hd.Words[HDMI5_HD_VID_CTL / 4U] = HDMI5_HD_VID_CTL_ENABLE;
    model.Scaler.Words[HVS5_DISPCTRLX(0) / 4U] = HVS5_DISPCTRLX_ENABLE;
    model.Scaler.Words[HVS5_DISPEOLN / 4U] = 0U;

    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2711Create(&cfg, &hw) == OS_EOK);

    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EOK);
    assert(stepping == BcmDisplaySteppingHvs5);

    assert(hw->Ops->DisableBootPipeline(hw) == OS_EOK);
    assert(TestRegModelLogContains(&model, "bcm2711: disabling boot pipeline on HVS channel 0"));
    assert(!TestRegModelLogContains(&model, "boot pixel valve is off"));
    assert((__Rd(&model.Pv, PV2_CONTROL) & PV2_CONTROL_EN) == 0U);
    assert((__Rd(&model.Scaler, HVS5_DISPCTRLX(0)) & HVS5_DISPCTRLX_ENABLE) == 0U);
    assert(model.SawHdVidCtlEnableCleared);

    assert(hw->Ops->InitScaler(hw) == OS_EOK);
    assert((__Rd(&model.Scaler, HVS5_DISPCTRL) & HVS5_DISPCTRL_ENABLE) != 0U);
    assert(__Rd(&model.Scaler, HVS5_DISPBASEX(0)) == ((44416U << 16) | 24608U));

    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot0) == OS_EOK);
    assert(slot0 == BCM_DISPLAY_DLIST_SLOT_0);
    assert(hw->OutputState == BcmDisplayOutputOn);
    // Linux never pulses the HDMI0 reset line on BCM2711 (Bcm2711HdmiReset).
    assert(model.ResetCount == 0U);
    assert(__Rd(&model.Hd, HDMI5_HD_DVP_CTL) == 0U);
    assert(model.ClockCallCount == 3U);
    assert(model.ClockCalls[0].Clock == BcmDisplayClockScalerCore);
    assert(model.ClockCalls[0].RequestedHz == BCM_DISPLAY_HVS_CORE_MIN_HZ);
    assert(model.ClockCalls[1].Clock == BcmDisplayClockHdmiHsm);
    assert(model.ClockCalls[2].Clock == BcmDisplayClockHdmiBvb);

    // Verify HVS5 display list words match the real Pi 4 format.
    dlistBase = BCM_DISPLAY_SCALER_DLIST_OFFSET + slot0 * 4U;
    assert(__Rd(&model.Scaler, dlistBase + 0U) == 0x4800D807U);
    assert(__Rd(&model.Scaler, dlistBase + 8U) == 0x4000FFF0U);
    assert(__Rd(&model.Scaler, dlistBase + 12U) == ((1080U << 16) | 1920U));
    assert(__Rd(&model.Scaler, dlistBase + 20U) == 0x3E400000U);
    assert(__Rd(&model.Scaler, dlistBase + 28U) == 1920U * 4U);
    assert(__Rd(&model.Scaler, dlistBase + 32U) == BCM_DISPLAY_CTL0_END);

    // Verify VERTB0/VERTB1 split (even has VSPO=0, odd has VSPO=htotal/2=1100).
    assert(__Rd(&model.Hdmi, HDMI5_VERTB0) == 36U);
    assert(__Rd(&model.Hdmi, HDMI5_VERTB1) == ((1100U << 16) | 36U));

    // Verify PV2 uses 2 pixels per clock and FIFO level 238.
    assert(__Rd(&model.Pv, PV2_HORZB) == ((44U << 16) | 960U));
    assert((__Rd(&model.Pv, PV2_INTEN) & PV2_INT_VFP_START) != 0U);
    assert((__Rd(&model.Pv, PV2_VCONTROL) & PV2_VCONTROL_VIDEN) != 0U);

    // Verify AVI InfoFrame was written into slot 2 (0x48) and enabled. The
    // slot was idle before the write and sends the packet after it, so
    // neither wait for the slot logs a line.
    assert((__Rd(&model.Packet, 0x48U) & 0xFFU) == BCM_DISPLAY_AVI_INFOFRAME_TYPE);
    assert((__Rd(&model.Hdmi, HDMI5_RAM_PACKET_CONFIG) & (1U << 2)) != 0U);
    assert(!TestRegModelLogContains(&model, "AVI packet"));

    // Present second frame on alternate slot with ARGB8888 and >32-bit rejected.
    plane.DeviceAddress = 0x100000000ULL;
    assert(hw->Ops->Present(hw, &plane, &slot1) == OS_EINVALPARAMS);

    plane.Format = DisplayFormatArgb8888;
    plane.DeviceAddress = 0x3EC00000ULL;
    assert(hw->Ops->Present(hw, &plane, &slot1) == OS_EOK);
    assert(slot1 == BCM_DISPLAY_DLIST_SLOT_1);
    dlistBase = BCM_DISPLAY_SCALER_DLIST_OFFSET + slot1 * 4U;
    assert((__Rd(&model.Scaler, dlistBase + 8U) & (1U << 30)) == 0U);
    assert((__Rd(&model.Scaler, dlistBase + 8U) & HVS5_CTL2_ALPHA_PREMULT) != 0U);

    TestRegModelLatchBcm2711(&model, 0U);
    assert(hw->Ops->ReadActiveList(hw, &active) == OS_EOK);
    assert(active == slot1);

    // AckFrameInterrupt clears W1C bit 7.
    model.Pv.Words[PV2_INTSTAT / 4U] = PV2_INT_VFP_START;
    hw->Ops->AckFrameInterrupt(hw);
    assert((__Rd(&model.Pv, PV2_INTSTAT) & PV2_INT_VFP_START) == 0U);

    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOff);
    assert(__Rd(&model.Pv, PV2_INTEN) == 0U);
    assert((__Rd(&model.Phy, HDMI5_PHY_POWERDOWN_CTL) & HDMI5_PHY_PWRDN_RESET_VAL) != 0U);
    assert(!TestRegModelAnyOutOfBounds(&model));

    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

static void
__TestIdleBootPipelineAndWaitsOnlyWarn(void)
{
    struct TestRegModel           model;
    struct BcmDisplayHwConfig     cfg;
    struct BcmDisplayHw*          hw = NULL;
    struct BcmDisplayPlane        plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U,
        .DeviceAddress = 0x10000000ULL
    };
    uint32_t slot = 0;

    TestRegModelInit(&model, BcmDisplaySoCBcm2711);
    model.AutoReady = false;
    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2711Create(&cfg, &hw) == OS_EOK);

    // Stopped PV2 should make DisableBootPipeline a quick no-op that says so.
    assert(hw->Ops->DisableBootPipeline(hw) == OS_EOK);
    assert(model.ResetCount == 0U);
    assert(TestRegModelLogContains(&model, "bcm2711: boot pixel valve is off, nothing to stop"));
    assert(!TestRegModelLogContains(&model, "disabling boot pipeline"));

    // Present while off must return OS_EBUSY.
    assert(hw->Ops->Present(hw, &plane, &slot) == OS_EBUSY);

    // Without AutoReady the HDMI active bit, the status bit of the AVI
    // packet slot and the FIFO recenter done bit are never set. Linux only
    // warns about each and goes on, so the output must come up, with the AVI
    // InfoFrame written and one warning line for each wait.
    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOn);
    assert(model.Packet.WriteCount != 0U);
    assert((__Rd(&model.Hdmi, HDMI5_RAM_PACKET_CONFIG) & (1U << BCM_DISPLAY_AVI_PACKET_ID)) != 0U);
    assert(TestRegModelLogContains(&model, "bcm2711: HDMI0 scheduler did not report active"));
    assert(TestRegModelLogContains(&model, "bcm2711: HDMI0 did not send the AVI packet within 100 ms"));
    assert(!TestRegModelLogContains(&model, "still sends the old AVI packet"));
    assert(TestRegModelLogContains(&model, "bcm2711: HDMI0 FIFO recenter did not report done"));
    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOff);

    // A failing reset line changes nothing, as the backend never uses it.
    model.FailReset = true;
    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EOK);
    assert(model.ResetCount == 0U);
    assert(!TestRegModelLogContains(&model, "dvp reset line"));
    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    model.FailReset = false;

    // A clock failure ends the start, and the stop leaves the output off.
    model.FailClock = true;
    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EDEVFAULT);
    assert(hw->OutputState == BcmDisplayOutputOff);
    assert(TestRegModelLogContains(&model, "bcm2711: raising the HVS core clock"));

    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

// The video start writes HD_VID_CTL twice. The first write sets the video
// enable bit together with the colour clear bit (CLRRGB) and the frame
// counter reset. Both act once and read back as 0 on the BCM2711. The second
// write only clears the blank pixel bit. It must not carry CLRRGB or the
// frame counter reset again: on the Pi 4 a second CLRRGB with the video
// enable bit set stops the output for good (board runs of 2026-12-20).
static void
__TestVideoStartWritesPulseBitsOnce(void)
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
        .DeviceAddress = 0x3E400000ULL
    };
    const uint32_t pulseBits = HDMI5_HD_VID_CTL_CLRRGB | HDMI5_HD_VID_CTL_FRAME_RST;
    uint32_t       slot = 0;

    TestRegModelInit(&model, BcmDisplaySoCBcm2711);
    model.Scaler.Words[HVS5_DISPCTRL / 4U] = HVS5_DISPCTRL_ENABLE;
    model.Scaler.Words[HVS5_DISPID / 4U] = 0x00000050U;
    // The encoder is stopped and its blank pixel bit is set, as a stop
    // leaves it.
    model.Hd.Words[HDMI5_HD_VID_CTL / 4U] = HDMI5_HD_VID_CTL_BLANKPIX;
    model.HdVidCtlPulseBits = pulseBits;

    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2711Create(&cfg, &hw) == OS_EOK);
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EOK);
    assert(hw->Ops->DisableBootPipeline(hw) == OS_EOK);
    assert(hw->Ops->InitScaler(hw) == OS_EOK);
    assert(model.HdVidCtlWriteCount == 0U);

    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EOK);
    assert(model.HdVidCtlWriteCount == 2U);
    assert((model.HdVidCtlWrites[0] & HDMI5_HD_VID_CTL_ENABLE) != 0U);
    assert((model.HdVidCtlWrites[0] & pulseBits) == pulseBits);
    assert((model.HdVidCtlWrites[1] & HDMI5_HD_VID_CTL_ENABLE) != 0U);
    assert((model.HdVidCtlWrites[1] & pulseBits) == 0U);
    assert((model.HdVidCtlWrites[1] & HDMI5_HD_VID_CTL_BLANKPIX) == 0U);
    assert((__Rd(&model.Hd, HDMI5_HD_VID_CTL) & HDMI5_HD_VID_CTL_BLANKPIX) == 0U);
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
    struct TestRegModel           model;
    struct BcmDisplayHwConfig     cfg;
    struct BcmDisplayHw*          hw = NULL;
    enum BcmDisplayScalerStepping stepping = 0;
    struct BcmDisplayPlane        plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U,
        .DeviceAddress = 0x3E400000ULL
    };
    uint32_t slot = 0;

    TestRegModelInit(&model, BcmDisplaySoCBcm2711);
    model.Scaler.Words[HVS5_DISPCTRL / 4U] = HVS5_DISPCTRL_ENABLE;
    model.Scaler.Words[HVS5_DISPID / 4U] = 0x00000050U;
    model.PacketSlotsStuck = 0xFFFFU;

    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2711Create(&cfg, &hw) == OS_EOK);
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EOK);
    assert(hw->Ops->DisableBootPipeline(hw) == OS_EOK);
    assert(hw->Ops->InitScaler(hw) == OS_EOK);

    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOn);
    assert(TestRegModelLogContains(&model, "bcm2711: HDMI0 still sends the old AVI packet after 100 ms"));
    assert(model.Packet.WriteCount == 0U);
    assert(__Rd(&model.Hdmi, HDMI5_RAM_PACKET_CONFIG) == HDMI5_RAM_PACKET_ENABLE);
    assert(!TestRegModelAnyOutOfBounds(&model));

    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

static void
__TestGrantedClockRatesAreLogged(void)
{
    struct TestRegModel       model;
    struct BcmDisplayHwConfig cfg;
    struct BcmDisplayHw*      hw = NULL;
    struct BcmDisplayPlane    plane = {
        .Format = DisplayFormatXrgb8888,
        .Width = 1920U,
        .Height = 1080U,
        .Stride = 1920U * 4U,
        .DeviceAddress = 0x10000000ULL
    };
    char     expected[TEST_LOG_LINE_BYTES];
    uint32_t slot = 0;

    TestRegModelInit(&model, BcmDisplaySoCBcm2711);
    model.ClockExtraHz = 1234U;
    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2711Create(&cfg, &hw) == OS_EOK);
    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EOK);

    snprintf(expected, sizeof(expected),
             "bcm2711: HVS core clock asked for at least %llu Hz, firmware set %llu Hz",
             (unsigned long long)BCM_DISPLAY_HVS_CORE_MIN_HZ,
             (unsigned long long)(BCM_DISPLAY_HVS_CORE_MIN_HZ + 1234U));
    assert(TestRegModelLogContains(&model, expected));
    assert(TestRegModelLogContains(&model, "bcm2711: HDMI HSM clock asked for at least"));
    assert(TestRegModelLogContains(&model, "bcm2711: HDMI BVB clock asked for at least"));

    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

// Brings a backend to the point where EnableOutput runs in the module: the
// scaler probed, the boot pipeline (PV2 on channel 0) stopped and the scaler
// set up.
static struct BcmDisplayHw*
__CreateReadyBackend(
    struct TestRegModel*       model,
    struct BcmDisplayHwConfig* cfg)
{
    struct BcmDisplayHw*          hw = NULL;
    enum BcmDisplayScalerStepping stepping = 0;

    TestRegModelInit(model, BcmDisplaySoCBcm2711);
    model->Scaler.Words[HVS5_DISPCTRL / 4U] = HVS5_DISPCTRL_ENABLE;
    model->Scaler.Words[HVS5_DISPID / 4U] = 0x00000050U;
    model->Pv.Words[PV2_CONTROL / 4U] = PV2_CONTROL_EN;
    model->Pv.Words[PV2_VCONTROL / 4U] = PV2_VCONTROL_VIDEN;
    model->Scaler.Words[HVS5_DISPCTRLX(0) / 4U] = HVS5_DISPCTRLX_ENABLE;
    TestRegModelFillConfig(model, cfg);
    assert(BcmDisplayBcm2711Create(cfg, &hw) == OS_EOK);
    assert(hw->Ops->ProbeScaler(hw, &stepping) == OS_EOK);
    assert(hw->Ops->DisableBootPipeline(hw) == OS_EOK);
    assert(hw->Ops->InitScaler(hw) == OS_EOK);
    return hw;
}

// True when nothing of output 0 runs: the scaler channel, the pixel valve,
// its frame interrupt and the HDMI PHY are all stopped.
static bool
__OutputStopped(const struct TestRegModel* model)
{
    return (__Rd(&model->Scaler, HVS5_DISPCTRLX(0)) & HVS5_DISPCTRLX_ENABLE) == 0U &&
           (__Rd(&model->Pv, PV2_CONTROL) & PV2_CONTROL_EN) == 0U &&
           (__Rd(&model->Pv, PV2_VCONTROL) & PV2_VCONTROL_VIDEN) == 0U &&
           __Rd(&model->Pv, PV2_INTEN) == 0U &&
           __Rd(&model->Phy, HDMI5_PHY_RESET_CTL) == 0x0FU &&
           __Rd(&model->Phy, HDMI5_PHY_POWERDOWN_CTL) == HDMI5_PHY_PWRDN_RESET_VAL;
}

// True when the HDMI encoder's video output is off as Bcm2711HdmiDisableVideo
// leaves it: the video enable bit in the HD block is clear and the colour
// clear bit (CLRRGB) is set. __StopFailedStart runs that step after every
// failed start, whatever step failed, so every case checks it. Before the
// start the test clears HD_VID_CTL, so CLRRGB can only come from the stop or,
// in the cases that fail after the HDMI video start, from the start itself.
// Those late cases (AVI InfoFrame, FIFO recenter) have the enable bit set
// before the stop, and only the stop clears it again.
static bool
__HdmiVideoStopped(const struct TestRegModel* model)
{
    uint32_t vidctl = __Rd(&model->Hd, HDMI5_HD_VID_CTL);

    return (vidctl & HDMI5_HD_VID_CTL_ENABLE) == 0U && (vidctl & HDMI5_HD_VID_CTL_CLRRGB) != 0U;
}

/**
 * One way to make a step of EnableOutput fail.
 * FailClock: Number of the clock request that fails (1 to 3), 0 for none.
 * BankOffset: offsetof the model bank of a window fault, or SIZE_MAX for none.
 * Offset, Occurrence: The armed register of the window fault.
 * StepLine: Text of the log line the failed step must print.
 */
struct __FailCase {
    const char* Name;
    uint32_t    FailClock;
    uint64_t    Address;
    size_t      BankOffset;
    uint32_t    Offset;
    uint32_t    Occurrence;
    const char* StepLine;
};

#define __NO_FAULT SIZE_MAX
#define __BANK(name) offsetof(struct TestRegModel, name)
#define __DLIST_WORD(i) (BCM_DISPLAY_SCALER_DLIST_OFFSET + (BCM_DISPLAY_DLIST_SLOT_0 + (i)) * 4U)

static const struct __FailCase g_failCases[] = {
    { "HVS core clock", 1, 0, __NO_FAULT, 0, 0, "raising the HVS core clock" },
    { "HDMI HSM clock", 2, 0, __NO_FAULT, 0, 0, "raising the HDMI HSM clock" },
    { "HDMI BVB clock", 3, 0, __NO_FAULT, 0, 0, "raising the HDMI BVB clock" },
    { "HDMI reset registers", 0, 0, __BANK(Hd), HDMI5_HD_DVP_CTL, 1, "HDMI0 reset failed" },
    { "PV2 channel mux", 0, 0, __BANK(Scaler), HVS5_DISPEOLN, 1, "HVS5 setting the PV2 channel failed" },
    { "image above 4 GiB", 0, 0x100000000ULL, __NO_FAULT, 0, 0, "HVS5 display list write failed" },
    { "display list write", 0, 0, __BANK(Scaler), __DLIST_WORD(0), 1, "HVS5 display list write failed" },
    { "display list install", 0, 0, __BANK(Scaler), __DLIST_WORD(8), 1, "HVS5 display list install failed" },
    { "channel start", 0, 0, __BANK(Scaler), HVS5_DISPCTRLX(0), 1, "HVS5 channel start failed" },
    { "PHY setup", 0, 0, __BANK(Phy), HDMI5_PHY_POWERDOWN_CTL, 2, "HDMI0 PHY setup failed" },
    { "HDMI timings", 0, 0, __BANK(Hdmi), HDMI5_SCHEDULER_CONTROL, 1, "HDMI0 timing setup failed" },
    { "PV2 setup", 0, 0, __BANK(Pv), PV2_HORZA, 1, "PV2 setup failed" },
    { "PV2 enable", 0, 0, __BANK(Pv), PV2_CONTROL, 5, "PV2 enable failed" },
    { "CSC and FIFO", 0, 0, __BANK(Csc), HDMI5_CSC_12_11, 1, "HDMI0 CSC and FIFO setup failed" },
    { "PV2 video start", 0, 0, __BANK(Pv), PV2_VCONTROL, 2, "PV2 video start failed" },
    { "HDMI video start", 0, 0, __BANK(Hd), HDMI5_HD_VID_CTL, 1, "HDMI0 video start failed" },
    { "packet switch off", 0, 0, __BANK(Hdmi), HDMI5_SCHEDULER_CONTROL, 5, "HDMI0 packet switch off failed" },
    { "AVI InfoFrame", 0, 0, __BANK(Packet), BCM_DISPLAY_HDMI_PACKET_STRIDE * BCM_DISPLAY_AVI_PACKET_ID, 1,
      "HDMI0 AVI InfoFrame write failed" },
    { "FIFO recenter", 0, 0, __BANK(Hdmi), HDMI5_FIFO_CTL, 2, "HDMI0 FIFO recenter failed" },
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
            .Format = DisplayFormatXrgb8888,
            .Width = 1920U,
            .Height = 1080U,
            .Stride = 1920U * 4U,
            .DeviceAddress = failCase->Address != 0 ? failCase->Address : 0x10000000ULL
        };
        uint32_t slot = 0;
        bool     passed;

        hw = __CreateReadyBackend(&model, &cfg);
        model.Hd.Words[HDMI5_HD_VID_CTL / 4U] = 0U;
        model.FailClockNumber = failCase->FailClock;
        if (failCase->BankOffset != __NO_FAULT) {
            TestRegModelArmFault(&model, hw, (struct TestRegBank*)((char*)&model + failCase->BankOffset),
                                 failCase->Offset, failCase->Occurrence);
        }

        passed = hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) != OS_EOK &&
                 (failCase->BankOffset == __NO_FAULT || model.Fault.State == TestFaultDone) &&
                 TestRegModelLogContains(&model, failCase->StepLine) &&
                 TestRegModelLogContains(&model, "bcm2711: output stopped after the failed start") &&
                 hw->OutputState == BcmDisplayOutputOff &&
                 __OutputStopped(&model) &&
                 __HdmiVideoStopped(&model) &&
                 !TestRegModelAnyOutOfBounds(&model);
        if (!passed) {
            printf("bcm2711_test: failed start \"%s\" did not stop the output\n", failCase->Name);
            TestRegModelPrintLog(&model);
        }
        assert(passed);

        // Nothing is left to stop.
        assert(hw->Ops->DisableOutput(hw) == OS_EOK);
        hw->Ops->Destroy(hw);
        TestRegModelDestroy(&model);
    }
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
        .DeviceAddress = 0x10000000ULL
    };
    uint32_t slot = 0;

    // The HDMI video start fails after PV2 runs, and the pixel valve does not
    // stop. The stop must go on with the other steps: the scaler channel and
    // the PHY stop, PV2 is reset, and the output stays Starting.
    hw = __CreateReadyBackend(&model, &cfg);
    model.PvVideoStuck = true;
    TestRegModelArmFault(&model, hw, &model.Hd, HDMI5_HD_VID_CTL, 1);
    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EDEVFAULT);
    assert(hw->OutputState == BcmDisplayOutputStarting);
    assert(TestRegModelLogContains(&model, "PV2 video stop (video enable bit did not clear) failed"));
    assert(TestRegModelLogContains(&model, "the scaler may still read the image"));
    assert((__Rd(&model.Scaler, HVS5_DISPCTRLX(0)) & HVS5_DISPCTRLX_ENABLE) == 0U);
    assert((__Rd(&model.Pv, PV2_CONTROL) & PV2_CONTROL_EN) == 0U);
    assert(__Rd(&model.Phy, HDMI5_PHY_POWERDOWN_CTL) == HDMI5_PHY_PWRDN_RESET_VAL);

    // DisableOutput tries the stop again, and it now succeeds.
    model.PvVideoStuck = false;
    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOff);
    assert(__OutputStopped(&model));
    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);

    // Without a PHY window the PHY can neither start nor stop. The rest
    // stops and the output stays Starting.
    hw = __CreateReadyBackend(&model, &cfg);
    hw->Config.Hdmi.Phy.Length = 0;
    assert(hw->Ops->EnableOutput(hw, TestFixedMode(), &plane, &slot) == OS_EDEVFAULT);
    assert(hw->OutputState == BcmDisplayOutputStarting);
    assert(TestRegModelLogContains(&model, "bcm2711: HDMI0 PHY power down failed"));
    assert((__Rd(&model.Scaler, HVS5_DISPCTRLX(0)) & HVS5_DISPCTRLX_ENABLE) == 0U);
    assert((__Rd(&model.Pv, PV2_CONTROL) & PV2_CONTROL_EN) == 0U);
    hw->Config.Hdmi.Phy.Length = model.Phy.SizeBytes;
    assert(hw->Ops->DisableOutput(hw) == OS_EOK);
    assert(hw->OutputState == BcmDisplayOutputOff);
    assert(__OutputStopped(&model));
    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

static void
__TestDumpStateOnlyReads(void)
{
    struct TestRegModel       model;
    struct BcmDisplayHwConfig cfg;
    struct BcmDisplayHw*      hw = NULL;
    struct BcmDisplayHwState  state;
    uint32_t                  writes;

    TestRegModelInit(&model, BcmDisplaySoCBcm2711);
    model.AutoReady = false;
    model.Scaler.Words[HVS5_DISPCTRLX(0) / 4U] = 0x87800438U;
    model.Scaler.Words[HVS5_DISPSTATX(0) / 4U] = 0x20000000U;
    model.Scaler.Words[HVS5_DISPLIST(0) / 4U] = BCM_DISPLAY_DLIST_SLOT_1;
    model.Scaler.Words[HVS5_DISPLACT(0) / 4U] = BCM_DISPLAY_DLIST_SLOT_0;
    model.Pv.Words[PV2_CONTROL / 4U] = 0x07174001U;
    model.Pv.Words[PV2_VCONTROL / 4U] = 3U;
    model.Pv.Words[PV2_INTSTAT / 4U] = PV2_INT_VFP_START;
    model.Hdmi.Words[HDMI5_SCHEDULER_CONTROL / 4U] = 0x00008021U;
    model.Hdmi.Words[HDMI5_FIFO_CTL / 4U] = 0x00000041U;

    // The registers of the text parts. The status words of the board run of
    // 2026-12-19: channel 0 in mode RUN at line 11 with its output full.
    model.Scaler.Words[HVS5_DISPSTATX(0) / 4U] = 0xA012000BU;
    model.Scaler.Words[HVS5_DISPSTAT1 / 4U] = (5U << HVS5_DISPSTAT1_FRCNT0_SHIFT) |
                                              (6U << HVS5_DISPSTAT1_FRCNT1_SHIFT) | 0x3FFFU;
    model.Scaler.Words[HVS5_DISPSTAT2 / 4U] = 7U << HVS5_DISPSTAT2_FRCNT2_SHIFT;
    model.Scaler.Words[HVS5_DISPCTRL / 4U] = 0x8A00000EU;
    model.Scaler.Words[HVS5_DISPSTAT / 4U] = 0x00000101U;
    model.Scaler.Words[HVS5_DISPEOLN / 4U] = 0x00001234U;
    model.Scaler.Words[HVS5_DISPBKGNDX(0) / 4U] = HVS5_DISPBKGND_FILL;
    model.Pv.Words[PV2_INTEN / 4U] = PV2_INT_VFP_START;
    model.Pv.Words[PV2_STAT / 4U] = 0x00000300U;
    model.Hd.Words[HDMI5_HD_VID_CTL / 4U] = 0x80810000U;
    model.Dvp.Words[HDMI5_DVP_CLOCK_STOP / 4U] = 0x00000000U;
    model.Phy.Words[HDMI5_PHY_RESET_CTL / 4U] = 0x00000030U;
    model.Phy.Words[HDMI5_PHY_POWERDOWN_CTL / 4U] = HDMI5_PHY_PWRDN_RNDGEN;
    model.Rm.Words[HDMI5_RM_CONTROL / 4U] = 0x000A0010U;
    model.Hdmi.Words[HDMI5_HOTPLUG / 4U] = 0x00000002U;
    TestRegModelFillConfig(&model, &cfg);
    assert(BcmDisplayBcm2711Create(&cfg, &hw) == OS_EOK);

    writes = model.Scaler.WriteCount + model.Pv.WriteCount + model.Hdmi.WriteCount + model.Hd.WriteCount +
             model.Phy.WriteCount + model.Dvp.WriteCount + model.Rm.WriteCount;
    assert(hw->Ops->DumpState(hw, &state) == OS_EOK);
    assert(state.ScalerChannelControl == 0x87800438U);
    assert(state.ScalerChannelStatus == 0xA012000BU);
    assert(state.ScalerListHead == BCM_DISPLAY_DLIST_SLOT_1);
    assert(state.ScalerActiveList == BCM_DISPLAY_DLIST_SLOT_0);
    assert(state.PvControl == 0x07174001U);
    assert(state.PvVControl == 3U);
    assert(state.PvIntStatus == PV2_INT_VFP_START);
    assert(state.HdmiScheduler == 0x00008021U);
    assert(state.HdmiFifo == 0x00000041U);
    assert(strcmp(state.Moving, "HVS stat 0xa012000b line 11 frames ch0 5 ch1 6 ch2 7, PV stat 0x00000300") == 0);
    assert(strcmp(state.Feed, "HVS dispctrl 0x8a00000e dispstat 0x00000101 eoln 0x00001234 (PV2 from channel 0) "
                              "bkgnd 0x01000000, PV inten 0x00000080 intstat 0x00000080") == 0);
    assert(strcmp(state.Encoder, "vid 0x80810000 clock stop 0x00000000, PHY reset 0x00000030 powerdown 0x00000010, "
                                 "RM control 0x000a0010, hotplug 0x00000002 (not connected)") == 0);
    assert(model.Scaler.WriteCount + model.Pv.WriteCount + model.Hdmi.WriteCount + model.Hd.WriteCount +
           model.Phy.WriteCount + model.Dvp.WriteCount + model.Rm.WriteCount == writes);
    assert(__Rd(&model.Pv, PV2_INTSTAT) == PV2_INT_VFP_START);
    assert(hw->OutputState == BcmDisplayOutputOff);

    // A second dump starts its texts again. A disconnected mux and a screen
    // on the hot plug pin are named.
    model.Scaler.Words[HVS5_DISPEOLN / 4U] = 3U << HVS5_DISPEOLN_DSP4_MUX_SHIFT;
    model.Hdmi.Words[HDMI5_HOTPLUG / 4U] = HDMI5_HOTPLUG_CONNECTED;
    model.Scaler.Words[HVS5_DISPSTATX(0) / 4U] = 0xA0120010U;
    assert(hw->Ops->DumpState(hw, &state) == OS_EOK);
    assert(strncmp(state.Moving, "HVS stat 0xa0120010 line 16 frames", 34) == 0);
    assert(strstr(state.Feed, "eoln 0xc0000000 (PV2 not connected) bkgnd") != NULL);
    assert(strstr(state.Encoder, "hotplug 0x00000001 (connected)") != NULL);

    // A mux that feeds the pixel valve from channel 1 or 2 is named by its
    // channel. The firmware uses channel 1 for HDMI0 on the Pi 4.
    model.Scaler.Words[HVS5_DISPEOLN / 4U] = 1U << HVS5_DISPEOLN_DSP4_MUX_SHIFT;
    assert(hw->Ops->DumpState(hw, &state) == OS_EOK);
    assert(strstr(state.Feed, "eoln 0x40000000 (PV2 from channel 1) bkgnd") != NULL);
    model.Scaler.Words[HVS5_DISPEOLN / 4U] = 2U << HVS5_DISPEOLN_DSP4_MUX_SHIFT;
    assert(hw->Ops->DumpState(hw, &state) == OS_EOK);
    assert(strstr(state.Feed, "eoln 0x80000000 (PV2 from channel 2) bkgnd") != NULL);

    // A dump that cannot read logs which block failed.
    hw->Config.Hdmi.Hdmi.Length = 0;
    assert(hw->Ops->DumpState(hw, &state) == OS_EDEVFAULT);
    assert(TestRegModelLogContains(&model, "bcm2711: HDMI0 state dump failed"));

    hw->Ops->Destroy(hw);
    TestRegModelDestroy(&model);
}

static void
__TestStateTextIsCutOff(void)
{
    char text[12] = "abc";

    // Text that does not fit is cut off and the buffer stays terminated.
    BcmDisplayStateAppend(text, sizeof(text), " %s", "0123456789");
    assert(strcmp(text, "abc 0123456") == 0);
    BcmDisplayStateAppend(text, sizeof(text), "more");
    assert(strcmp(text, "abc 0123456") == 0);
}

int
main(void)
{
    __TestProbeRejectsZeroAndShortWindow();
    __TestAviChecksumAndFields();
    __TestFullLifecycle();
    __TestIdleBootPipelineAndWaitsOnlyWarn();
    __TestVideoStartWritesPulseBitsOnce();
    __TestBusyPacketSlotGetsNoInfoFrame();
    __TestGrantedClockRatesAreLogged();
    __TestFailedEnableStopsOutput();
    __TestFailedStopKeepsStarting();
    __TestDumpStateOnlyReads();
    __TestStateTextIsCutOff();
    printf("bcm2711_test: PASSED\n");
    return 0;
}
