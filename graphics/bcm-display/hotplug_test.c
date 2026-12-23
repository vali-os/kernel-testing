/**
 * Copyright 2026, Philip Meulengracht
 *
 * Host tests of the hot plug read of both backends (ReadHotplug): the state and
 * the raw word, the one clock request that must come before the register access,
 * the failures, and that no register is written.
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "reg_model.h"

/** What differs between the two chips. The offset is that of Linux. */
struct __Chip {
    enum BcmDisplaySoC SoC;
    uint32_t           Offset;
    const char*        Name;
};

static const struct __Chip g_chips[] = {
    { BcmDisplaySoCBcm2711, 0x1A8U, "bcm2711" },
    { BcmDisplaySoCBcm2712, 0x1C8U, "bcm2712" }
};

static struct BcmDisplayHw*
__Create(const struct __Chip* chip, struct TestRegModel* model)
{
    struct BcmDisplayHwConfig config;
    struct BcmDisplayHw*      hw = NULL;
    oserr_t                   status;

    TestRegModelInit(model, chip->SoC);
    TestRegModelFillConfig(model, &config);
    status = chip->SoC == BcmDisplaySoCBcm2711
        ? BcmDisplayBcm2711Create(&config, &hw)
        : BcmDisplayBcm2712Create(&config, &hw);
    assert(status == OS_EOK);
    return hw;
}

static void
__Destroy(struct BcmDisplayHw* hw, struct TestRegModel* model)
{
    hw->Ops->Destroy(hw);
    TestRegModelDestroy(model);
}

static uint32_t
__Writes(const struct TestRegModel* model)
{
    return model->Scaler.WriteCount + model->Pv.WriteCount + model->Hdmi.WriteCount + model->Dvp.WriteCount +
           model->Phy.WriteCount + model->Rm.WriteCount + model->Packet.WriteCount + model->Csc.WriteCount +
           model->Hd.WriteCount;
}

static void
__TestStates(const struct __Chip* chip)
{
    struct TestRegModel      model;
    struct BcmDisplayHw*     hw = __Create(chip, &model);
    struct BcmDisplayHotplug hotplug = { 0 };

    // Every other word of the block says the opposite, so a read of another
    // register is seen.
    memset(model.Hdmi.Words, 0, model.Hdmi.SizeBytes);
    model.Hdmi.Words[chip->Offset / 4U] = 0xA0000101U;
    assert(hw->Ops->ReadHotplug(hw, &hotplug) == OS_EOK);
    assert(hotplug.State == BcmDisplayMonitorConnected && hotplug.RawValue == 0xA0000101U);

    memset(model.Hdmi.Words, 0xFF, model.Hdmi.SizeBytes);
    model.Hdmi.Words[chip->Offset / 4U] = 0xFFFFFFFEU;
    assert(hw->Ops->ReadHotplug(hw, &hotplug) == OS_EOK);
    assert(hotplug.State == BcmDisplayMonitorAbsent && hotplug.RawValue == 0xFFFFFFFEU);

    // One read each, no write, and the word is as it was.
    assert(model.Hdmi.ReadCount == 2U && __Writes(&model) == 0U && model.ResetCount == 0U);
    assert(model.Hdmi.Words[chip->Offset / 4U] == 0xFFFFFFFEU);

    // The HSM clock was asked for its lowest rate, once for both reads, and no other
    // clock.
    assert(model.ClockCallCount == 1U && hw->HsmRequest == BcmDisplayHsmAsked);
    assert(model.ClockCalls[0].Clock == BcmDisplayClockHdmiHsm);
    assert(model.ClockCalls[0].RequestedHz == 120000000U);
    assert(hw->OutputState == BcmDisplayOutputOff && !TestRegModelAnyOutOfBounds(&model));
    __Destroy(hw, &model);
}

static void
__TestNoReadWithoutClock(const struct __Chip* chip)
{
    struct TestRegModel      model;
    struct BcmDisplayHw*     hw = __Create(chip, &model);
    struct BcmDisplayHotplug hotplug = { .State = BcmDisplayMonitorUnknown, .RawValue = 0x55U };

    // A register access without the clock stops the CPU of the board.
    model.Hdmi.Words[chip->Offset / 4U] = 1U;
    model.FailClockNumber = 1U;
    assert(hw->Ops->ReadHotplug(hw, &hotplug) == OS_ETIMEOUT);
    assert(model.Hdmi.ReadCount == 0U && __Writes(&model) == 0U);
    assert(hotplug.State == BcmDisplayMonitorUnknown && hotplug.RawValue == 0x55U);
    assert(model.ClockCallCount == 1U && hw->HsmRequest == BcmDisplayHsmNotAsked);
    assert(TestRegModelLogContains(&model, "raising the HDMI HSM clock to 120000000 Hz failed"));

    hw->Config.Platform.SetMinClockRate = NULL;
    assert(hw->Ops->ReadHotplug(hw, &hotplug) == OS_ENOTSUPPORTED);
    assert(model.Hdmi.ReadCount == 0U && hotplug.RawValue == 0x55U);
    assert(TestRegModelLogContains(&model, "hot plug is not read"));
    __Destroy(hw, &model);
}

// A failed request is made again by the next read, and a request that succeeded is
// the last one.
static void
__TestClockIsAskedAgainAfterFailure(const struct __Chip* chip)
{
    struct TestRegModel      model;
    struct BcmDisplayHw*     hw = __Create(chip, &model);
    struct BcmDisplayHotplug hotplug = { 0 };

    model.Hdmi.Words[chip->Offset / 4U] = 1U;
    model.FailClockNumber = 1U;
    assert(hw->Ops->ReadHotplug(hw, &hotplug) == OS_ETIMEOUT);
    for (uint32_t i = 0; i < 3U; i++) {
        assert(hw->Ops->ReadHotplug(hw, &hotplug) == OS_EOK);
        assert(model.ClockCallCount == 2U && model.Hdmi.ReadCount == i + 1U);
    }
    assert(hotplug.State == BcmDisplayMonitorConnected && __Writes(&model) == 0U);
    __Destroy(hw, &model);
}

static void
__TestShortWindow(const struct __Chip* chip)
{
    struct TestRegModel      model;
    struct BcmDisplayHw*     hw = __Create(chip, &model);
    struct BcmDisplayHotplug hotplug = { .State = BcmDisplayMonitorUnknown, .RawValue = 0x55U };
    char                     line[64];

    // The smallest window that platform.c maps ends before the register.
    hw->Config.Hdmi.Hdmi.Length = chip->Offset;
    assert(hw->Ops->ReadHotplug(hw, &hotplug) == OS_EDEVFAULT);
    assert(model.Hdmi.ReadCount == 0U && hotplug.RawValue == 0x55U);
    snprintf(line, sizeof(line), "%s: HDMI0 hot plug read failed", chip->Name);
    assert(TestRegModelLogContains(&model, line));

    // One word more and it can be read.
    hw->Config.Hdmi.Hdmi.Length = chip->Offset + 4U;
    assert(hw->Ops->ReadHotplug(hw, &hotplug) == OS_EOK);
    __Destroy(hw, &model);
}

int
main(void)
{
    for (size_t i = 0; i < sizeof(g_chips) / sizeof(g_chips[0]); i++) {
        __TestStates(&g_chips[i]);
        __TestNoReadWithoutClock(&g_chips[i]);
        __TestClockIsAskedAgainAfterFailure(&g_chips[i]);
        __TestShortWindow(&g_chips[i]);
    }
    printf("hotplug_test: PASSED\n");
    return 0;
}
